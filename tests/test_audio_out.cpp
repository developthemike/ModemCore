// AudioPlayer without a device: it paces itself on the clock, so its transport logic (play,
// pause, seek, end of buffer) can be tested anywhere. Tolerances are loose because CI machines
// stall; the checks are about behaviour, not precise timing.
#include <chrono>
#include <thread>
#include <vector>

#include "audio_out.hpp"
#include "check.hpp"

namespace {

constexpr int kRate = 8000;

void sleepMs(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// Polls until `done()` or the timeout passes.
template <class Fn>
bool waitFor(Fn done, int timeoutMs) {
    for (int waited = 0; waited < timeoutMs; waited += 5) {
        if (done()) return true;
        sleepMs(5);
    }
    return done();
}

}  // namespace

TEST(player_without_a_device_runs_on_the_clock) {
    const std::vector<float> samples(kRate * 60, 0.0f);
    AudioPlayer p(samples, kRate);
    p.start(false);
    CHECK(p.backendName() == "off");
    CHECK(!p.paused() && !p.finished());
    sleepMs(400);
    const double a = p.position();
    CHECK(a > 0.15 && a < 1.5);
    sleepMs(300);
    const double b = p.position();
    CHECK(b > a + 0.1);
    p.stop();
}

TEST(player_pause_holds_position_and_resume_continues) {
    const std::vector<float> samples(kRate * 60, 0.0f);
    AudioPlayer p(samples, kRate);
    p.start(false);
    sleepMs(150);
    p.setPaused(true);
    sleepMs(150);  // let the chunk in flight drain
    const double held = p.position();
    sleepMs(250);
    CHECK_NEAR(p.position(), held, 1e-9);
    p.setPaused(false);
    CHECK(waitFor([&] { return p.position() > held + 0.1; }, 3000));
    p.stop();
}

TEST(player_seek_moves_the_playhead_and_clamps) {
    const std::vector<float> samples(kRate * 60, 0.0f);
    AudioPlayer p(samples, kRate);
    p.setPaused(true);
    p.start(false);
    p.seek(30.0);
    CHECK(waitFor([&] { return std::abs(p.position() - 30.0) < 1e-9; }, 3000));
    p.seek(-5.0);
    CHECK(waitFor([&] { return p.position() == 0.0; }, 3000));
    p.seek(1e9);  // past the end: clamps
    CHECK(waitFor([&] { return std::abs(p.position() - 60.0) < 1e-9; }, 3000));
    CHECK(!p.finished());  // still paused: it only counts as finished once it plays into the end
    p.setPaused(false);
    CHECK(waitFor([&] { return p.finished(); }, 3000));
    CHECK(p.paused());
    p.stop();
}

TEST(player_finishes_pauses_and_can_be_restarted) {
    const std::vector<float> samples(kRate / 4, 0.0f);  // 250 ms
    AudioPlayer p(samples, kRate);
    p.start(false);
    CHECK(waitFor([&] { return p.finished(); }, 5000));
    CHECK(p.paused());
    CHECK(waitFor([&] { return std::abs(p.position() - 0.25) < 1e-9; }, 3000));
    p.seek(0);
    CHECK(!p.finished());
    p.setPaused(false);
    CHECK(waitFor([&] { return p.finished(); }, 5000));
    p.stop();
}

TEST(player_stop_is_idempotent_and_mute_is_remembered) {
    const std::vector<float> samples(kRate, 0.25f);
    AudioPlayer p(samples, kRate);
    p.setMuted(true);
    CHECK(p.muted());
    p.start(false);
    p.start(false);  // a second start is a no-op
    p.stop();
    p.stop();
    CHECK(p.muted());
}

TEST(player_volume_is_clamped) {
    const std::vector<float> samples(kRate, 0.25f);
    AudioPlayer p(samples, kRate);
    CHECK_NEAR(p.volume(), 1.0, 0);
    p.setVolume(0.3f);
    CHECK_NEAR(p.volume(), 0.3, 1e-6);
    p.setVolume(-1.0f);
    CHECK_NEAR(p.volume(), 0.0, 0);
    p.setVolume(7.0f);
    CHECK_NEAR(p.volume(), 1.0, 0);
}

TEST(player_loops_instead_of_finishing) {
    const std::vector<float> samples(kRate / 5, 0.0f);  // 200 ms
    AudioPlayer p(samples, kRate);
    p.setLooping(true);
    CHECK(p.looping());
    p.start(false);
    sleepMs(700);  // several times round
    CHECK(!p.finished() && !p.paused());
    CHECK(p.position() >= 0.0 && p.position() <= 0.2);
    p.setLooping(false);
    CHECK(waitFor([&] { return p.finished(); }, 5000));
    p.stop();
}
