// Audio playback on a background thread.
//
// macOS uses CoreAudio (the default output AudioUnit) and Windows uses waveOut. On Linux,
// PulseAudio (libpulse-simple) or
// ALSA (libasound) is loaded at run time with dlopen, so no audio development headers are needed
// to build. If no backend is available, playback runs silently on the system clock so the
// visualisation still works.
#pragma once

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

class AudioBackend;

class AudioPlayer {
public:
    AudioPlayer(const std::vector<float>& samples, int rate);
    ~AudioPlayer();
    AudioPlayer(const AudioPlayer&) = delete;
    AudioPlayer& operator=(const AudioPlayer&) = delete;

    // Opens an audio device (unless useDevice is false) and starts the playback thread.
    void start(bool useDevice);
    void stop();

    void setPaused(bool p) { paused_ = p; }
    bool paused() const { return paused_; }
    void setMuted(bool m) { muted_ = m; }
    bool muted() const { return muted_; }
    // Linear gain, clamped to 0..1.
    void setVolume(float v) { volume_ = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }
    float volume() const { return volume_; }
    // When looping, playback wraps to the start instead of finishing.
    void setLooping(bool l) { looping_ = l; }
    bool looping() const { return looping_; }
    void seek(double seconds);

    // Position (seconds) of the sample coming out of the speaker right now.
    double position() const;
    // True once playback has run to the end of the buffer.
    bool finished() const { return finished_; }
    std::string backendName() const;

private:
    void run();

    const std::vector<float>& samples_;
    const int rate_;
    std::unique_ptr<AudioBackend> dev_;
    std::thread thread_;
    std::atomic<bool> running_{false}, paused_{false}, muted_{false}, finished_{false}, looping_{false};
    std::atomic<float> volume_{1.0f};
    std::atomic<int64_t> seekTo_{-1};

    mutable std::mutex mu_;
    std::string backendName_ = "none";
    int64_t heard_ = 0;         // content sample being heard at heardTime_
    bool heardPlaying_ = false;  // whether it is advancing
    double heardTime_ = 0;       // steady-clock seconds
};
