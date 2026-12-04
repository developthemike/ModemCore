#include "audio_out.hpp"

#include <dlfcn.h>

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

template <class Fn>
bool loadSym(void* lib, const char* name, Fn& fn) {
    fn = reinterpret_cast<Fn>(dlsym(lib, name));
    return fn != nullptr;
}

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

// PulseAudio first, then ALSA. MODEM56K_AUDIO=pulse or =alsa restricts the choice.
std::unique_ptr<AudioBackend> openAudio(int rate) {
    const char* env = std::getenv("MODEM56K_AUDIO");
    const std::string want = env ? env : "";
    if (want.empty() || want == "pulse") {
        auto p = std::make_unique<PulseBackend>();
        if (p->open(rate)) return p;
    }
    if (want.empty() || want == "alsa") {
        auto a = std::make_unique<AlsaBackend>();
        if (a->open(rate)) return a;
    }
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
            finished_ = true;
            paused_ = true;
        }

        const bool play = !paused_ && pos < total;
        const int64_t start = pos;
        const float g = muted_ ? 0.0f : 1.0f;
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
                finished_ = true;
                paused_ = true;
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
