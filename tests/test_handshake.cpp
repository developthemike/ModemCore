// End-to-end checks on the synthesised call: the annotations are consistent, and the audio
// really contains the signals the annotations claim (measured with a single-bin DFT).
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "check.hpp"
#include "dsp.hpp"
#include "handshake.hpp"

namespace {

const Handshake& defaultCall() {
    static const Handshake hs = synthesizeHandshake("5550199");
    return hs;
}

// Amplitude of the `hz` component of x over [t0, t1) seconds.
double toneAmp(const std::vector<float>& x, int fs, double t0, double t1, double hz) {
    const long i0 = std::max(0L, std::lround(t0 * fs)), i1 = std::min(long(x.size()), std::lround(t1 * fs));
    double re = 0, im = 0;
    for (long i = i0; i < i1; ++i) {
        const double ph = dsp::kTwoPi * hz * double(i) / fs;
        re += x[size_t(i)] * std::cos(ph);
        im -= x[size_t(i)] * std::sin(ph);
    }
    return i1 > i0 ? 2.0 * std::hypot(re, im) / double(i1 - i0) : 0.0;
}

const Segment* findSegment(const Handshake& hs, Party who, const std::string& name, int nth = 0) {
    for (const Segment& s : hs.segments)
        if (s.who == who && s.name == name && nth-- == 0) return &s;
    return nullptr;
}

const Phase* findPhase(const Handshake& hs, const std::string& name) {
    for (const Phase& p : hs.phases)
        if (p.name == name) return &p;
    return nullptr;
}

// Non-coherent binary FSK demodulator: bit k occupies [t0 + k/baud, t0 + (k+1)/baud).
std::vector<int> demodFsk(const Handshake& hs, double t0, int nBits, double fMark, double fSpace, double baud) {
    std::vector<int> bits;
    const double guard = 0.15 / baud;  // stay clear of the bit edges
    const double delay = 0.001;        // group delay of the telephone-line filters
    for (int k = 0; k < nBits; ++k) {
        const double a = t0 + delay + k / baud + guard, b = t0 + delay + (k + 1) / baud - guard;
        bits.push_back(toneAmp(hs.line, hs.sampleRate, a, b, fMark) > toneAmp(hs.line, hs.sampleRate, a, b, fSpace));
    }
    return bits;
}

// V.8 framing: ten ones, then each octet as start bit 0, eight data bits LSB first, stop bit 1.
std::vector<int> v8Frame(const std::vector<uint8_t>& octets) {
    std::vector<int> bits(10, 1);
    for (uint8_t o : octets) {
        bits.push_back(0);
        for (int i = 0; i < 8; ++i) bits.push_back((o >> i) & 1);
        bits.push_back(1);
    }
    return bits;
}

std::string bitString(const std::vector<int>& bits) {
    std::string s;
    for (int b : bits) s += char('0' + b);
    return s;
}

}  // namespace

TEST(handshake_is_deterministic) {
    const Handshake a = synthesizeHandshake("5550199"), b = synthesizeHandshake("5550199");
    CHECK(a.line == b.line);
    CHECK(a.speaker == b.speaker);
    CHECK(a.segments.size() == b.segments.size());
    CHECK(a.log.size() == b.log.size());
}

TEST(handshake_audio_is_sane) {
    const Handshake& hs = defaultCall();
    CHECK(hs.sampleRate == 8000);
    CHECK(hs.line.size() == hs.speaker.size());
    CHECK(hs.duration() > 10.0 && hs.duration() < 30.0);
    float peak = 0;
    bool finite = true;
    for (float v : hs.line) {
        finite = finite && std::isfinite(v);
        peak = std::max(peak, std::abs(v));
    }
    CHECK(finite);
    CHECK_NEAR(peak, 0.89, 1e-3);  // normalised just below full scale, so nothing clips
}

TEST(speaker_mutes_at_connect) {
    const Handshake& hs = defaultCall();
    CHECK(hs.connectTime > 0 && hs.connectTime < hs.duration());
    const size_t connect = size_t(hs.connectTime * hs.sampleRate);
    for (size_t i = 0; i < connect; ++i)
        if (hs.speaker[i] != hs.line[i]) {
            CHECK(hs.speaker[i] == hs.line[i]);
            break;
        }
    double lineEnergy = 0, speakerPeak = 0;
    for (size_t i = connect + size_t(0.05 * hs.sampleRate); i < hs.line.size(); ++i) {
        lineEnergy += hs.line[i] * hs.line[i];
        speakerPeak = std::max(speakerPeak, double(std::abs(hs.speaker[i])));
    }
    CHECK(lineEnergy > 1.0);      // the line keeps carrying data...
    CHECK(speakerPeak == 0.0);    // ...but the speaker is off (ATM1)
}

TEST(speaker_always_on_plays_the_line_unmuted) {
    CallOptions atm2;
    atm2.speakerAlwaysOn = true;
    const Handshake on = synthesizeHandshake("5550199", atm2);
    const Handshake& off = defaultCall();
    CHECK(on.line == off.line);  // the setting changes what is heard, not what is on the wire
    CHECK(on.speaker == on.line);
    CHECK(on.log.front().text == "ATM2DT5550199");
    CHECK(on.segments.size() == off.segments.size() && on.log.size() == off.log.size());
}

TEST(phases_tile_the_whole_call) {
    const Handshake& hs = defaultCall();
    CHECK(hs.phases.size() == 9);
    if (hs.phases.empty()) return;
    CHECK_NEAR(hs.phases.front().t0, 0.0, 0);
    CHECK_NEAR(hs.phases.back().t1, hs.duration(), 1.0 / hs.sampleRate);
    for (size_t i = 0; i < hs.phases.size(); ++i) {
        CHECK(hs.phases[i].t1 > hs.phases[i].t0);
        CHECK(!hs.phases[i].name.empty() && !hs.phases[i].blurb.empty());
        if (i) CHECK_NEAR(hs.phases[i].t0, hs.phases[i - 1].t1, 0);
    }
    CHECK_NEAR(hs.phases.back().t0, hs.connectTime, 0);
}

TEST(segments_and_log_are_ordered_and_in_range) {
    const Handshake& hs = defaultCall();
    CHECK(!hs.segments.empty() && !hs.log.empty());
    const double slack = 0.01;  // pulse tails may run a few samples past the nominal end
    for (size_t i = 0; i < hs.segments.size(); ++i) {
        const Segment& s = hs.segments[i];
        CHECK(s.t1 > s.t0);
        CHECK(s.t0 >= 0 && s.t1 <= hs.duration() + slack);
        CHECK(!s.name.empty() && !s.info.empty());
        CHECK(s.labelHz >= 0 && s.labelHz <= 4000);
        if (i) CHECK(s.t0 >= hs.segments[i - 1].t0);
    }
    for (size_t i = 0; i < hs.log.size(); ++i) {
        CHECK(hs.log[i].t >= 0 && hs.log[i].t <= hs.duration());
        CHECK(!hs.log[i].text.empty());
        if (i) CHECK(hs.log[i].t >= hs.log[i - 1].t);
    }
    CHECK(hs.log.front().text == "ATDT5550199");
}

TEST(a_party_never_sends_two_signals_at_once) {
    const Handshake& hs = defaultCall();
    for (Party p : {Party::Network, Party::Caller, Party::Answer}) {
        const Segment* prev = nullptr;
        for (const Segment& s : hs.segments) {
            if (s.who != p) continue;
            if (prev && s.t0 < prev->t1 - 1e-9) {
                std::printf("    %s overlaps %s\n", prev->name.c_str(), s.name.c_str());
                CHECK(s.t0 >= prev->t1 - 1e-9);
            }
            prev = &s;
        }
    }
}

TEST(dial_tone_and_ringback_use_the_north_american_frequencies) {
    const Handshake& hs = defaultCall();
    const Segment* dial = findSegment(hs, Party::Network, "Dial tone");
    const Segment* ring = findSegment(hs, Party::Network, "Ringback");
    CHECK(dial && ring);
    if (!dial || !ring) return;
    auto amp = [&](const Segment* s, double hz) { return toneAmp(hs.line, hs.sampleRate, s->t0 + 0.05, s->t1 - 0.05, hz); };
    CHECK(amp(dial, 350) > 0.05 && amp(dial, 440) > 0.05);
    CHECK(amp(dial, 480) < 0.1 * amp(dial, 440));
    CHECK(amp(ring, 440) > 0.05 && amp(ring, 480) > 0.05);
    CHECK(amp(ring, 350) < 0.1 * amp(ring, 440));
}

TEST(every_dtmf_key_sends_its_row_and_column_tone) {
    static const char kKeys[] = "123A456B789C*0#D";
    static const double kRow[4] = {697, 770, 852, 941}, kCol[4] = {1209, 1336, 1477, 1633};
    const Handshake hs = synthesizeHandshake(kKeys);
    for (int k = 0; k < 16; ++k) {
        const Segment* s = findSegment(hs, Party::Caller, std::string(1, kKeys[k]));
        CHECK(s != nullptr);
        if (!s) continue;
        CHECK_NEAR(s->t1 - s->t0, 0.090, 1e-9);
        for (int i = 0; i < 4; ++i) {
            const double row = toneAmp(hs.line, hs.sampleRate, s->t0 + 0.01, s->t1 - 0.01, kRow[i]);
            const double col = toneAmp(hs.line, hs.sampleRate, s->t0 + 0.01, s->t1 - 0.01, kCol[i]);
            if (i == k / 4) CHECK(row > 0.08); else CHECK(row < 0.03);
            if (i == k % 4) CHECK(col > 0.08); else CHECK(col < 0.03);
        }
    }
}

TEST(number_punctuation_is_ignored_and_commas_pause) {
    const Handshake plain = synthesizeHandshake("5550199");
    const Handshake dashed = synthesizeHandshake("555-0199 ");
    CHECK(plain.line == dashed.line);
    const Handshake lower = synthesizeHandshake("5550199abcd"), upper = synthesizeHandshake("5550199ABCD");
    CHECK(lower.line == upper.line);
    const Handshake paused = synthesizeHandshake("555,0199");
    CHECK_NEAR(paused.duration() - plain.duration(), 2.0, 1e-3);

    CHECK(dialString("(555) 555-0199") == "5555550199");
    CHECK(dialString("9,1*#abcd") == "9,1*#ABCD");
    CHECK(dialString("hello!").empty());
    CHECK(dashed.log.front().text == "ATDT5550199");  // the log shows what was dialed, not the raw text
}

TEST(answer_tone_is_2100_hz_with_reversals_every_450_ms) {
    const Handshake& hs = defaultCall();
    const Segment* ans = findSegment(hs, Party::Answer, "ANSam");
    const Segment* cm = findSegment(hs, Party::Caller, "CM");
    const Segment* jm = findSegment(hs, Party::Answer, "JM");
    CHECK(ans && cm && jm);
    if (!ans || !cm || !jm) return;
    CHECK(toneAmp(hs.line, hs.sampleRate, ans->t0 + 0.05, ans->t0 + 0.40, 2100) > 0.1);
    // Measured over spans that straddle a 180-degree reversal the carrier cancels itself...
    const double across = toneAmp(hs.line, hs.sampleRate, ans->t0 + 0.25, ans->t0 + 0.65, 2100);
    // ...but not over a span between two reversals.
    const double between = toneAmp(hs.line, hs.sampleRate, ans->t0 + 0.50, ans->t0 + 0.85, 2100);
    CHECK(across < 0.25 * between);
    // V.8: at least 1 s of ANSam before CM, and 75 ms of silence between ANSam and JM.
    CHECK(cm->t0 - ans->t0 >= 1.0);
    CHECK_NEAR(jm->t0 - ans->t1, 0.075, 1e-9);
    CHECK(toneAmp(hs.line, hs.sampleRate, ans->t1 + 0.015, jm->t0 - 0.005, 2100) < 0.01);
}

TEST(v8_menus_decode_from_the_audio) {
    const Handshake& hs = defaultCall();
    const Segment* cm = findSegment(hs, Party::Caller, "CM");
    const Segment* cj = findSegment(hs, Party::Caller, "CJ");
    const Segment* jm = findSegment(hs, Party::Answer, "JM");
    CHECK(cm && cj && jm);
    if (!cm || !cj || !jm) return;

    // The octets shown in the modem log, demodulated back out of the line signal (V.21, 300 bit/s).
    const auto cmWant = v8Frame({0xE0, 0xC1, 0x45, 0x13, 0x90, 0x2A, 0x27});
    const auto jmWant = v8Frame({0xE0, 0xC1, 0x45, 0x13, 0x90, 0x2A, 0x8D, 0x47});
    CHECK(bitString(demodFsk(hs, cm->t0, int(cmWant.size()), 980, 1180, 300)) == bitString(cmWant));
    CHECK(bitString(demodFsk(hs, cm->t0 + cmWant.size() / 300.0, int(cmWant.size()), 980, 1180, 300)) ==
          bitString(cmWant));  // CM repeats
    CHECK(bitString(demodFsk(hs, jm->t0, int(jmWant.size()), 1650, 1850, 300)) == bitString(jmWant));

    // CJ: three all-zero octets, and it starts on an octet boundary of the CM stream.
    CHECK(bitString(demodFsk(hs, cj->t0, 30, 980, 1180, 300)) == "000000000100000000010000000001");
    CHECK_NEAR(cj->t1 - cj->t0, 30 / 300.0, 1e-9);
    const double octets = (cj->t0 - cm->t0) * 300.0 / 10.0;
    CHECK_NEAR(octets, std::round(octets), 1e-6);
}

TEST(line_probe_is_a_150_hz_comb_with_four_tones_missing) {
    const Handshake& hs = defaultCall();
    // The ISP's L2 is sent while the caller is silent, so the comb can be measured cleanly.
    const Segment* l1 = findSegment(hs, Party::Answer, "L1");
    const Segment* l2 = findSegment(hs, Party::Answer, "L2");
    CHECK(l1 && l2);
    if (!l1 || !l2) return;
    CHECK_NEAR(l1->t1 - l1->t0, 0.160, 1e-9);
    CHECK(l2->t1 - l2->t0 >= 0.550);
    const double a = l2->t0 + 0.02, b = a + 0.5;  // a whole number of 150 Hz cycles
    int present = 0;
    for (int k = 2; k <= 22; ++k) {  // 300..3300 Hz: inside the telephone passband
        const double hz = 150.0 * k, amp = toneAmp(hs.line, hs.sampleRate, a, b, hz);
        const bool omitted = hz == 900 || hz == 1200 || hz == 1800 || hz == 2400;
        if (omitted) {
            CHECK(amp < 0.004);
        } else {
            CHECK(amp > 0.02);
            ++present;
        }
    }
    CHECK(present == 17);
    // L1 is 6 dB above L2.
    const double hot = toneAmp(hs.line, hs.sampleRate, l1->t0 + 0.02, l1->t0 + 0.14, 1500);
    const double normal = toneAmp(hs.line, hs.sampleRate, a, b, 1500);
    CHECK_NEAR(hot / normal, 2.0, 0.1);
}

TEST(phase2_tones_sit_on_1200_and_2400_hz) {
    const Handshake& hs = defaultCall();
    const Segment* toneA = findSegment(hs, Party::Answer, "Tone A");
    const Segment* toneB = findSegment(hs, Party::Caller, "Tone B");
    CHECK(toneA && toneB);
    if (!toneA || !toneB) return;
    CHECK(toneAmp(hs.line, hs.sampleRate, toneA->t0 + 0.02, toneA->t0 + 0.2, 2400) > 0.05);
    CHECK(toneAmp(hs.line, hs.sampleRate, toneB->t0 + 0.02, toneB->t0 + 0.2, 1200) > 0.05);
}

TEST(phase3_sd_is_a_1333_hz_pcm_pattern) {
    const Handshake& hs = defaultCall();
    const Segment* sd = findSegment(hs, Party::Answer, "Sd");
    CHECK(sd != nullptr);
    if (!sd) return;
    // +U+U+U-U-U-U at 8 kHz is a square wave at 8000 / 6 Hz.
    const double f = 8000.0 / 6.0;
    const double amp = toneAmp(hs.line, hs.sampleRate, sd->t0 + 0.02, sd->t1 - 0.02, f);
    CHECK(amp > 0.1);
    CHECK(toneAmp(hs.line, hs.sampleRate, sd->t0 + 0.02, sd->t1 - 0.02, 1000) < 0.05 * amp);
}

TEST(connect_is_logged_once_the_final_phase_starts) {
    const Handshake& hs = defaultCall();
    const Phase* connected = findPhase(hs, "CONNECTED");
    CHECK(connected != nullptr);
    int connects = 0;
    for (const LogLine& l : hs.log)
        if (l.text.rfind("CONNECT ", 0) == 0) {
            ++connects;
            CHECK_NEAR(l.t, hs.connectTime, 0);
        }
    CHECK(connects == 1);
}

namespace {

Handshake callWith(Scenario scenario) {
    CallOptions o;
    o.scenario = scenario;
    return synthesizeHandshake("5550199", o);
}

// Checks every failed call shares: no ISP signals, a result code, a hang-up, tiled phases.
void checkFailedCall(const Handshake& hs, const std::string& result) {
    CHECK(!hs.connected());
    CHECK(hs.result == result);
    CHECK(hs.hangupTime > 0 && hs.hangupTime < hs.duration());
    CHECK_NEAR(hs.resultTime, hs.hangupTime, 0);
    CHECK(hs.speaker == hs.line);  // nothing to mute: the modem never reaches data mode
    for (const Segment& s : hs.segments) CHECK(s.who != Party::Answer);
    bool logged = false;
    for (const LogLine& l : hs.log) logged = logged || (l.text == result && l.t == hs.resultTime);
    CHECK(logged);
    CHECK(!hs.phases.empty());
    if (hs.phases.empty()) return;
    CHECK(hs.phases.back().name == "HUNG UP");
    CHECK_NEAR(hs.phases.front().t0, 0.0, 0);
    CHECK_NEAR(hs.phases.back().t1, hs.duration(), 1.0 / hs.sampleRate);
    for (size_t i = 1; i < hs.phases.size(); ++i) CHECK_NEAR(hs.phases[i].t0, hs.phases[i - 1].t1, 0);
    // After the on-hook click the line is dead.
    CHECK(toneAmp(hs.line, hs.sampleRate, hs.hangupTime + 0.2, hs.duration(), 440) < 0.002);
}

}  // namespace

TEST(connected_call_reports_its_result) {
    const Handshake& hs = defaultCall();
    CHECK(hs.connected());
    CHECK(hs.result.rfind("CONNECT ", 0) == 0);
    CHECK_NEAR(hs.resultTime, hs.connectTime, 0);
    CHECK(hs.hangupTime < 0);
}

TEST(busy_scenario_plays_busy_tone_then_hangs_up) {
    const Handshake hs = callWith(Scenario::Busy);
    checkFailedCall(hs, "BUSY");
    CHECK(hs.duration() < defaultCall().duration());
    int bursts = 0;
    const Segment* prev = nullptr;
    for (const Segment& s : hs.segments) {
        if (s.name != "Busy") continue;
        ++bursts;
        CHECK_NEAR(s.t1 - s.t0, 0.5, 1e-9);
        if (prev) CHECK_NEAR(s.t0 - prev->t0, 1.0, 1e-9);  // 0.5 s on, 0.5 s off
        prev = &s;
        CHECK(toneAmp(hs.line, hs.sampleRate, s.t0 + 0.05, s.t1 - 0.05, 480) > 0.05);
        CHECK(toneAmp(hs.line, hs.sampleRate, s.t0 + 0.05, s.t1 - 0.05, 620) > 0.05);
        CHECK(toneAmp(hs.line, hs.sampleRate, s.t0 + 0.05, s.t1 - 0.05, 440) < 0.01);
        CHECK(toneAmp(hs.line, hs.sampleRate, s.t1 + 0.05, s.t1 + 0.45, 480) < 0.005);  // the gap is silent
    }
    CHECK(bursts == 4);
    CHECK(findPhase(hs, "BUSY SIGNAL") != nullptr);
}

TEST(no_answer_scenario_rings_until_the_s7_timer_expires) {
    const Handshake hs = callWith(Scenario::NoAnswer);
    checkFailedCall(hs, "NO ANSWER");
    CHECK(hs.log.front().text == "ATS7=20DT5550199");
    const Segment* lastDigit = findSegment(hs, Party::Caller, "9", 1);
    CHECK(lastDigit != nullptr);
    if (lastDigit) CHECK_NEAR(hs.hangupTime - lastDigit->t1, 20.0, 1e-9);
    int rings = 0;
    const Segment* prev = nullptr;
    for (const Segment& s : hs.segments) {
        if (s.name != "Ringback") continue;
        ++rings;
        CHECK(s.t1 - s.t0 <= 2.0 + 1e-9 && s.t1 <= hs.hangupTime + 1e-9);
        if (prev) {
            CHECK_NEAR(prev->t1 - prev->t0, 2.0, 1e-9);  // 2 s on...
            CHECK_NEAR(s.t0 - prev->t0, 6.0, 1e-9);      // ...4 s off
            CHECK(toneAmp(hs.line, hs.sampleRate, prev->t1 + 0.1, s.t0 - 0.1, 440) < 0.005);
        }
        prev = &s;
        CHECK(toneAmp(hs.line, hs.sampleRate, s.t0 + 0.05, s.t1 - 0.05, 440) > 0.05);
        CHECK(toneAmp(hs.line, hs.sampleRate, s.t0 + 0.05, s.t1 - 0.05, 480) > 0.05);
    }
    CHECK(rings == 4);
}

TEST(dial_tone_is_equally_loud_in_every_scenario) {
    auto level = [](const Handshake& hs) { return toneAmp(hs.line, hs.sampleRate, 0.3, 1.3, 440); };
    const double connect = level(defaultCall());
    CHECK_NEAR(level(callWith(Scenario::Busy)) / connect, 1.0, 0.1);
    CHECK_NEAR(level(callWith(Scenario::NoAnswer)) / connect, 1.0, 0.1);
}

TEST(wav_writer_produces_a_valid_16_bit_mono_file) {
    const std::vector<float> samples = {0.0f, 0.5f, -0.5f, 1.0f, -1.0f, 2.0f, -2.0f};
    const std::string path = "modemcore_test_output.wav";
    CHECK(writeWav(path, samples, 8000));
    std::ifstream f(path, std::ios::binary);
    const std::vector<uint8_t> d((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    f.close();
    std::remove(path.c_str());
    CHECK(d.size() == 44 + samples.size() * 2);
    if (d.size() != 44 + samples.size() * 2) return;
    auto u16 = [&](size_t o) { return unsigned(d[o] | (d[o + 1] << 8)); };
    auto u32 = [&](size_t o) { return u16(o) | (u16(o + 2) << 16); };
    auto s16 = [&](size_t o) { return int(int16_t(u16(o))); };
    CHECK(std::string(d.begin(), d.begin() + 4) == "RIFF" && std::string(d.begin() + 8, d.begin() + 16) == "WAVEfmt ");
    CHECK(u32(4) == d.size() - 8);
    CHECK(u16(20) == 1 && u16(22) == 1);  // PCM, mono
    CHECK(u32(24) == 8000 && u32(28) == 16000 && u16(32) == 2 && u16(34) == 16);
    CHECK(std::string(d.begin() + 36, d.begin() + 40) == "data" && u32(40) == samples.size() * 2);
    CHECK(s16(44) == 0 && s16(46) == 16384 && s16(48) == -16384);
    CHECK(s16(50) == 32767 && s16(52) == -32767);
    CHECK(s16(54) == 32767 && s16(56) == -32767);  // out-of-range input is clamped
    CHECK(!writeWav("no_such_directory/x.wav", samples, 8000));
}
