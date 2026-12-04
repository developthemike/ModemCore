#include "audio_out.hpp"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <mmsystem.h>
#else
#include <dlfcn.h>
#endif

#ifdef __APPLE__
#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <deque>

namespace {

double nowSeconds() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
}

#ifndef _WIN32
template <class Fn>
bool loadSym(void* lib, const char* name, Fn& fn) {
    fn = reinterpret_cast<Fn>(dlsym(lib, name));
    return fn != nullptr;
}
#endif

}  // namespace

class AudioBackend {
public:
    virtual ~AudioBackend() = default;
    virtual bool write(const int16_t* data, size_t frames) = 0;
    virtual long delayFrames() = 0;  // frames written but not yet audible
    virtual void flush() = 0;
    virtual const char* name() const = 0;
};

namespace {

#ifndef _WIN32
// ---- PulseAudio "simple" API (declared by hand: stable C ABI) ------------------------------------
struct PaSampleSpec {
    int format;  // PA_SAMPLE_S16LE = 3
    uint32_t rate;
    uint8_t channels;
};
struct PaBufferAttr {
    uint32_t maxlength, tlength, prebuf, minreq, fragsize;
};

class PulseBackend : public AudioBackend {
public:
    ~PulseBackend() override {
        if (s_) free_(s_);
        if (lib_) dlclose(lib_);
    }

    bool open(int rate) {
        rate_ = rate;
        lib_ = dlopen("libpulse-simple.so.0", RTLD_NOW | RTLD_LOCAL);
        if (!lib_) return false;
        if (!loadSym(lib_, "pa_simple_new", new_) || !loadSym(lib_, "pa_simple_write", write_) ||
            !loadSym(lib_, "pa_simple_get_latency", latency_) || !loadSym(lib_, "pa_simple_flush", flush_) ||
            !loadSym(lib_, "pa_simple_free", free_))
            return false;
        const PaSampleSpec ss{3, uint32_t(rate), 1};
        const uint32_t target = uint32_t(rate * 2 * 60 / 1000);  // ~60 ms of 16-bit mono
        const PaBufferAttr attr{UINT32_MAX, target, UINT32_MAX, UINT32_MAX, UINT32_MAX};
        int err = 0;
        s_ = new_(nullptr, "56K Modem Handshake", 1 /* PA_STREAM_PLAYBACK */, nullptr, "dial-up handshake", &ss,
                  nullptr, &attr, &err);
        return s_ != nullptr;
    }

    bool write(const int16_t* data, size_t frames) override {
        int err = 0;
        return write_(s_, data, frames * 2, &err) == 0;
    }
    long delayFrames() override {
        int err = 0;
        const uint64_t us = latency_(s_, &err);
        return err ? 0 : long(double(us) * rate_ / 1e6);
    }
    void flush() override {
        int err = 0;
        flush_(s_, &err);
    }
    const char* name() const override { return "PulseAudio"; }

private:
    using NewFn = void* (*)(const char*, const char*, int, const char*, const char*, const PaSampleSpec*,
                            const void*, const PaBufferAttr*, int*);
    using WriteFn = int (*)(void*, const void*, size_t, int*);
    using LatencyFn = uint64_t (*)(void*, int*);
    using FlushFn = int (*)(void*, int*);
    using FreeFn = void (*)(void*);

    void* lib_ = nullptr;
    void* s_ = nullptr;
    int rate_ = 8000;
    NewFn new_ = nullptr;
    WriteFn write_ = nullptr;
    LatencyFn latency_ = nullptr;
    FlushFn flush_ = nullptr;
    FreeFn free_ = nullptr;
};

// ---- ALSA (also declared by hand) -----------------------------------------------------------------
class AlsaBackend : public AudioBackend {
public:
    ~AlsaBackend() override {
        if (pcm_) close_(pcm_);
        if (lib_) dlclose(lib_);
    }

    bool open(int rate) {
        lib_ = dlopen("libasound.so.2", RTLD_NOW | RTLD_LOCAL);
        if (!lib_) return false;
        if (!loadSym(lib_, "snd_pcm_open", open_) || !loadSym(lib_, "snd_pcm_set_params", setParams_) ||
            !loadSym(lib_, "snd_pcm_writei", writei_) || !loadSym(lib_, "snd_pcm_recover", recover_) ||
            !loadSym(lib_, "snd_pcm_delay", delay_) || !loadSym(lib_, "snd_pcm_drop", drop_) ||
            !loadSym(lib_, "snd_pcm_prepare", prepare_) || !loadSym(lib_, "snd_pcm_close", close_))
            return false;
        if (open_(&pcm_, "default", 0 /* SND_PCM_STREAM_PLAYBACK */, 0) < 0) {
            pcm_ = nullptr;
            return false;
        }
        // SND_PCM_FORMAT_S16_LE = 2, SND_PCM_ACCESS_RW_INTERLEAVED = 3, soft resample on, 80 ms latency.
        return setParams_(pcm_, 2, 3, 1, unsigned(rate), 1, 80000) >= 0;
    }

    bool write(const int16_t* data, size_t frames) override {
        while (frames > 0) {
            long r = writei_(pcm_, data, frames);
            if (r < 0) {
                if (recover_(pcm_, int(r), 1) < 0) return false;
                continue;
            }
            data += r;
            frames -= size_t(r);
        }
        return true;
    }
    long delayFrames() override {
        long d = 0;
        return delay_(pcm_, &d) < 0 ? 0 : std::max(0L, d);
    }
    void flush() override {
        drop_(pcm_);
        prepare_(pcm_);
    }
    const char* name() const override { return "ALSA"; }

private:
    void* lib_ = nullptr;
    void* pcm_ = nullptr;
    int (*open_)(void**, const char*, int, int) = nullptr;
    int (*setParams_)(void*, int, int, unsigned, unsigned, int, unsigned) = nullptr;
    long (*writei_)(void*, const void*, unsigned long) = nullptr;
    int (*recover_)(void*, int, int) = nullptr;
    int (*delay_)(void*, long*) = nullptr;
    int (*drop_)(void*) = nullptr;
    int (*prepare_)(void*) = nullptr;
    int (*close_)(void*) = nullptr;
};
#endif  // !_WIN32

#ifdef _WIN32
// ---- Windows: waveOut (WinMM) -------------------------------------------------------------------------
// A handful of small blocks are queued in rotation. write() waits for the oldest block to finish
// playing before reusing it, which paces the playback thread; waveOutGetPosition gives the
// number of frames actually played, so the delay is exact.
class WinMmBackend : public AudioBackend {
public:
    ~WinMmBackend() override {
        if (!out_) return;
        waveOutReset(out_);
        for (Block& b : blocks_)
            if (b.hdr.dwFlags & WHDR_PREPARED) waveOutUnprepareHeader(out_, &b.hdr, sizeof b.hdr);
        waveOutClose(out_);
    }

    bool open(int rate) {
        WAVEFORMATEX fmt{};
        fmt.wFormatTag = WAVE_FORMAT_PCM;
        fmt.nChannels = 1;
        fmt.nSamplesPerSec = DWORD(rate);
        fmt.wBitsPerSample = 16;
        fmt.nBlockAlign = 2;
        fmt.nAvgBytesPerSec = DWORD(rate) * 2;
        if (waveOutOpen(&out_, WAVE_MAPPER, &fmt, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) {
            out_ = nullptr;
            return false;
        }
        return true;
    }

    bool write(const int16_t* data, size_t frames) override {
        while (frames > 0) {
            Block& b = blocks_[next_];
            for (int waited = 0; b.hdr.dwFlags & WHDR_INQUEUE; ++waited) {
                if (waited > 1000) return false;  // the device has not played anything for a second
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if (b.hdr.dwFlags & WHDR_PREPARED) waveOutUnprepareHeader(out_, &b.hdr, sizeof b.hdr);
            const size_t n = std::min(frames, size_t(kBlockFrames));
            std::copy(data, data + n, b.data);
            b.hdr = WAVEHDR{};
            b.hdr.lpData = reinterpret_cast<LPSTR>(b.data);
            b.hdr.dwBufferLength = DWORD(n * sizeof(int16_t));
            if (waveOutPrepareHeader(out_, &b.hdr, sizeof b.hdr) != MMSYSERR_NOERROR ||
                waveOutWrite(out_, &b.hdr, sizeof b.hdr) != MMSYSERR_NOERROR)
                return false;
            next_ = (next_ + 1) % kBlocks;
            written_ += n;
            data += n;
            frames -= n;
        }
        return true;
    }
    long delayFrames() override {
        MMTIME mt{};
        mt.wType = TIME_SAMPLES;
        if (waveOutGetPosition(out_, &mt, sizeof mt) != MMSYSERR_NOERROR) return 0;
        // A driver may answer in bytes instead; anything else is not usable.
        const uint64_t played = mt.wType == TIME_SAMPLES ? mt.u.sample : mt.wType == TIME_BYTES ? mt.u.cb / 2 : written_;
        return played < written_ ? long(written_ - played) : 0;
    }
    void flush() override {
        waveOutReset(out_);  // drops the queued blocks and restarts the position count
        written_ = 0;
    }
    const char* name() const override { return "WinMM"; }

private:
    static constexpr int kBlocks = 4, kBlockFrames = 128;  // at most 64 ms queued at 8 kHz
    struct Block {
        WAVEHDR hdr{};
        int16_t data[kBlockFrames] = {};
    };

    HWAVEOUT out_ = nullptr;
    Block blocks_[kBlocks];
    int next_ = 0;
    uint64_t written_ = 0;  // frames written since the last flush
};
#endif  // _WIN32

#ifdef __APPLE__
// ---- macOS: default output AudioUnit ---------------------------------------------------------------
// The unit pulls audio from a render callback on its own thread. write() feeds a small
// single-producer / single-consumer ring and blocks while it is full, which paces the playback
// thread just like a blocking device write. The unit resamples 8 kHz to the device rate and
// follows the system's default output device.
class CoreAudioBackend : public AudioBackend {
public:
    ~CoreAudioBackend() override {
        if (!unit_) return;
        if (started_) AudioOutputUnitStop(unit_);
        AudioUnitUninitialize(unit_);
        AudioComponentInstanceDispose(unit_);
    }

    bool open(int rate) {
        rate_ = rate;
        AudioComponentDescription desc{};
        desc.componentType = kAudioUnitType_Output;
        desc.componentSubType = kAudioUnitSubType_DefaultOutput;
        desc.componentManufacturer = kAudioUnitManufacturer_Apple;
        AudioComponent comp = AudioComponentFindNext(nullptr, &desc);
        if (!comp || AudioComponentInstanceNew(comp, &unit_) != noErr) {
            unit_ = nullptr;
            return false;
        }
        // 16-bit stereo (the mono signal on both channels) at the content rate.
        AudioStreamBasicDescription fmt{};
        fmt.mSampleRate = double(rate);
        fmt.mFormatID = kAudioFormatLinearPCM;
        fmt.mFormatFlags = kAudioFormatFlagIsSignedInteger | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked;
        fmt.mChannelsPerFrame = 2;
        fmt.mBitsPerChannel = 16;
        fmt.mBytesPerFrame = 4;
        fmt.mFramesPerPacket = 1;
        fmt.mBytesPerPacket = 4;
        if (AudioUnitSetProperty(unit_, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &fmt, sizeof fmt) !=
            noErr)
            return false;
        AURenderCallbackStruct cb{};
        cb.inputProc = &CoreAudioBackend::render;
        cb.inputProcRefCon = this;
        if (AudioUnitSetProperty(unit_, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &cb,
                                 sizeof cb) != noErr)
            return false;
        if (AudioUnitInitialize(unit_) != noErr) return false;
        latency_ = queryLatency();
        if (AudioOutputUnitStart(unit_) != noErr) return false;
        started_ = true;
        return true;
    }

    bool write(const int16_t* data, size_t frames) override {
        int waited = 0;
        for (size_t i = 0; i < frames;) {
            const uint64_t w = wr_.load(std::memory_order_relaxed), r = rd_.load(std::memory_order_acquire);
            const uint64_t fill = w - r;
            if (fill >= kTarget) {
                if (++waited > 250) return false;  // the device has not pulled anything for a second
                std::this_thread::sleep_for(std::chrono::milliseconds(4));
                continue;
            }
            waited = 0;
            const size_t n = std::min<size_t>(frames - i, size_t(kTarget - fill));
            for (size_t k = 0; k < n; ++k) ring_[size_t((w + k) & (kCap - 1))] = data[i + k];
            wr_.store(w + n, std::memory_order_release);
            i += n;
        }
        return true;
    }
    long delayFrames() override {
        if (++calls_ % 64 == 0) latency_ = queryLatency();  // about once a second: the device may change
        return long(wr_.load(std::memory_order_relaxed) - rd_.load(std::memory_order_relaxed)) + latency_;
    }
    void flush() override {
        // The render thread owns the read position, so ask it to drop what is queued.
        flush_ = true;
        for (int i = 0; i < 100 && flush_; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const char* name() const override { return "CoreAudio"; }

private:
    static constexpr uint64_t kCap = 2048;    // ring size in frames (power of two)
    static constexpr uint64_t kTarget = 512;  // keep at most 64 ms queued

    static OSStatus render(void* ctx, AudioUnitRenderActionFlags*, const AudioTimeStamp*, UInt32, UInt32 nFrames,
                           AudioBufferList* io) {
        auto* self = static_cast<CoreAudioBackend*>(ctx);
        auto* out = static_cast<int16_t*>(io->mBuffers[0].mData);
        const uint64_t w = self->wr_.load(std::memory_order_acquire);
        uint64_t r = self->rd_.load(std::memory_order_relaxed);
        if (self->flush_.exchange(false)) r = w;
        for (UInt32 i = 0; i < nFrames; ++i) {
            const int16_t v = r != w ? self->ring_[size_t(r++ & (kCap - 1))] : int16_t(0);
            out[2 * i] = out[2 * i + 1] = v;
        }
        self->rd_.store(r, std::memory_order_release);
        return noErr;
    }

    // Output latency of the current device, in content frames.
    long queryLatency() const {
        const long fallback = long(rate_ * 0.03);
        AudioDeviceID dev = 0;
        UInt32 size = sizeof dev;
        if (AudioUnitGetProperty(unit_, kAudioOutputUnitProperty_CurrentDevice, kAudioUnitScope_Global, 0, &dev,
                                 &size) != noErr ||
            dev == 0)
            return fallback;
        auto get32 = [dev](AudioObjectPropertySelector sel, AudioObjectPropertyScope scope) {
            const AudioObjectPropertyAddress a{sel, scope, 0 /* main element */};
            UInt32 v = 0, sz = sizeof v;
            return AudioObjectGetPropertyData(dev, &a, 0, nullptr, &sz, &v) == noErr ? v : UInt32(0);
        };
        const AudioObjectPropertyAddress ra{kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, 0};
        Float64 devRate = 0;
        UInt32 sz = sizeof devRate;
        if (AudioObjectGetPropertyData(dev, &ra, 0, nullptr, &sz, &devRate) != noErr || devRate < 1000) return fallback;
        const double frames = double(get32(kAudioDevicePropertyLatency, kAudioObjectPropertyScopeOutput)) +
                              double(get32(kAudioDevicePropertySafetyOffset, kAudioObjectPropertyScopeOutput)) +
                              double(get32(kAudioDevicePropertyBufferFrameSize, kAudioObjectPropertyScopeGlobal));
        return long(frames / devRate * rate_);
    }

    AudioUnit unit_ = nullptr;
    bool started_ = false;
    int rate_ = 8000;
    long latency_ = 0;
    unsigned calls_ = 0;
    int16_t ring_[kCap] = {};
    std::atomic<uint64_t> wr_{0}, rd_{0};
    std::atomic<bool> flush_{false};
};
#endif  // __APPLE__

// CoreAudio on macOS, WinMM on Windows; otherwise PulseAudio, then ALSA. MODEM56K_AUDIO=coreaudio,
// =winmm, =pulse or =alsa restricts the choice.
std::unique_ptr<AudioBackend> openAudio(int rate) {
    const char* env = std::getenv("MODEM56K_AUDIO");
    const std::string want = env ? env : "";
#ifdef __APPLE__
    if (want.empty() || want == "coreaudio") {
        auto c = std::make_unique<CoreAudioBackend>();
        if (c->open(rate)) return c;
    }
#endif
#ifdef _WIN32
    if (want.empty() || want == "winmm") {
        auto w = std::make_unique<WinMmBackend>();
        if (w->open(rate)) return w;
    }
#else
    if (want.empty() || want == "pulse") {
        auto p = std::make_unique<PulseBackend>();
        if (p->open(rate)) return p;
    }
    if (want.empty() || want == "alsa") {
        auto a = std::make_unique<AlsaBackend>();
        if (a->open(rate)) return a;
    }
#endif
    return nullptr;
}

}  // namespace

// ---------------------------------------------------------------------------------------------------

AudioPlayer::AudioPlayer(const std::vector<float>& samples, int rate) : samples_(samples), rate_(rate) {}

AudioPlayer::~AudioPlayer() { stop(); }

void AudioPlayer::start(bool useDevice) {
    if (running_) return;
    if (useDevice) dev_ = openAudio(rate_);
    {
        std::lock_guard<std::mutex> lk(mu_);
        backendName_ = dev_ ? dev_->name() : (useDevice ? "none (no audio device)" : "off");
        heardTime_ = nowSeconds();
    }
    running_ = true;
    thread_ = std::thread([this] { run(); });
}

void AudioPlayer::stop() {
    running_ = false;
    if (thread_.joinable()) thread_.join();
    dev_.reset();
}

void AudioPlayer::seek(double seconds) {
    const int64_t total = int64_t(samples_.size());
    seekTo_ = std::clamp<int64_t>(int64_t(std::llround(seconds * rate_)), 0, total);
    finished_ = false;
}

double AudioPlayer::position() const {
    std::lock_guard<std::mutex> lk(mu_);
    double pos = double(heard_);
    if (heardPlaying_) pos += std::min(0.05, nowSeconds() - heardTime_) * rate_;  // smooth between updates
    return std::min(pos, double(samples_.size())) / rate_;
}

std::string AudioPlayer::backendName() const {
    std::lock_guard<std::mutex> lk(mu_);
    return backendName_;
}

void AudioPlayer::run() {
    constexpr int kChunk = 128;  // 16 ms at 8 kHz
    const int64_t total = int64_t(samples_.size());
    std::vector<int16_t> buf(kChunk);

    // Maps device frames to content positions, so the reported position accounts for output
    // latency, pauses (silence chunks) and seeks.
    struct Rec {
        int64_t dev, content;
        bool playing;
    };
    std::deque<Rec> recs;
    int64_t devWritten = 0, pos = 0;
    const double clock0 = nowSeconds();

    while (running_) {
        const int64_t sk = seekTo_.exchange(-1);
        if (sk >= 0) {
            pos = sk;
            if (dev_) dev_->flush();
        }
        if (pos >= total && !paused_) {  // e.g. a seek to the very end
            if (looping_ && total > 0) {
                pos = 0;
            } else {
                finished_ = true;
                paused_ = true;
            }
        }

        const bool play = !paused_ && pos < total;
        const int64_t start = pos;
        const float g = muted_ ? 0.0f : volume_.load();
        for (int i = 0; i < kChunk; ++i) {
            const int64_t j = start + i;
            const float v = (play && j < total) ? samples_[size_t(j)] * g : 0.0f;
            buf[size_t(i)] = int16_t(std::lround(std::clamp(v, -1.0f, 1.0f) * 32767.0f));
        }

        if (dev_ && !dev_->write(buf.data(), kChunk)) {
            dev_.reset();
            std::lock_guard<std::mutex> lk(mu_);
            backendName_ = "none (device error)";
        }
        if (!dev_) {
            // No device: pace ourselves on the clock.
            const double due = clock0 + double(devWritten + kChunk) / rate_;
            const double wait = due - nowSeconds();
            if (wait > 0) std::this_thread::sleep_for(std::chrono::duration<double>(wait));
        }

        recs.push_back({devWritten, start, play});
        devWritten += kChunk;
        while (recs.size() > 1024) recs.pop_front();
        if (play) {
            pos = std::min(total, start + kChunk);
            if (pos >= total) {
                if (looping_) {
                    pos = 0;
                } else {
                    finished_ = true;
                    paused_ = true;
                }
            }
        }

        const long delay = dev_ ? dev_->delayFrames() : kChunk;
        const int64_t heardDev = devWritten - delay;
        int64_t heard = start;
        bool heardPlaying = play;
        for (auto it = recs.rbegin(); it != recs.rend(); ++it) {
            if (it->dev <= heardDev) {
                heard = it->playing ? it->content + std::min<int64_t>(kChunk, heardDev - it->dev) : it->content;
                heardPlaying = it->playing;
                break;
            }
        }
        std::lock_guard<std::mutex> lk(mu_);
        heard_ = std::min(heard, total);
        heardPlaying_ = heardPlaying && heard_ < total;
        heardTime_ = nowSeconds();
    }
}
