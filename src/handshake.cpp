// Builds the audio of a V.90 dial-up call, signal by signal.
//
// Each modem's transmitter writes into its own track; the tracks are then mixed through a
// simple telephone-line model (mu-law codec on the digital side, 300-3400 Hz band limit,
// background hiss). Timing and signal structure follow ITU-T V.8, V.34 Phase 2 and
// V.90 Phases 3/4. Bit content (CRCs, menus, INFO fields) is representative rather than a
// byte-exact capture of any particular modem.

#include "handshake.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <complex>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <fstream>

#include "dsp.hpp"

namespace {

using cd = std::complex<double>;
using dsp::kPi;
using dsp::kTwoPi;

constexpr int kFs = 8000;

// Party colours for the phase table. (UI colours for parties live in main.cpp.)
constexpr uint32_t kColDialTone = 0x8B949E;
constexpr uint32_t kColDialing = 0x58A6FF;
constexpr uint32_t kColRinging = 0xBC8CFF;
constexpr uint32_t kColAnswer = 0xFF9E64;
constexpr uint32_t kColV8 = 0xF778BA;
constexpr uint32_t kColPhase2 = 0xE3C341;
constexpr uint32_t kColPhase3 = 0x39C5CF;
constexpr uint32_t kColPhase4 = 0xFF6B6B;
constexpr uint32_t kColData = 0x3FB950;
constexpr uint32_t kColFailed = 0xF85149;

std::string format(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    return buf;
}

std::string hexBytes(const std::vector<uint8_t>& v) {
    std::string s;
    for (size_t i = 0; i < v.size(); ++i) s += format(i ? " %02X" : "%02X", v[i]);
    return s;
}

// ---------------------------------------------------------------------------------------------
// Bit-level helpers
// ---------------------------------------------------------------------------------------------

// V.21 asynchronous framing used by V.8: start bit 0, 8 data bits LSB first, stop bit 1.
void putOctet(std::vector<int>& bits, uint8_t v) {
    bits.push_back(0);
    for (int i = 0; i < 8; ++i) bits.push_back((v >> i) & 1);
    bits.push_back(1);
}

// V.8 CM / JM: a preamble of ten ones, then the sync octet (0xE0) and the category octets.
std::vector<int> v8Sequence(const std::vector<uint8_t>& octets) {
    std::vector<int> bits(10, 1);
    for (uint8_t o : octets) putOctet(bits, o);
    return bits;
}

// V.34 INFO frame: four fill ones, sync 01110010, information bits, CRC-16, four fill ones.
std::vector<int> infoFrame(const std::vector<int>& info) {
    std::vector<int> bits(4, 1);
    for (int b : {0, 1, 1, 1, 0, 0, 1, 0}) bits.push_back(b);
    unsigned crc = 0xFFFF;
    for (int b : info) {
        bits.push_back(b);
        const unsigned fb = ((crc >> 15) & 1u) ^ unsigned(b);
        crc = (crc << 1) & 0xFFFF;
        if (fb) crc ^= 0x1021;
    }
    for (int i = 15; i >= 0; --i) bits.push_back(int((crc >> i) & 1u));
    for (int i = 0; i < 4; ++i) bits.push_back(1);
    return bits;
}

std::vector<int> randomBits(dsp::Rng& rng, int n) {
    std::vector<int> v(n);
    for (int& b : v) b = rng.bit();
    return v;
}

// Self-synchronising scrambler 1 + x^-a + x^-b.
// V.34 uses GPC (a=18, b=23) in the call modem and GPA (a=5, b=23) in the answer modem.
struct Scrambler {
    uint32_t reg;
    int a, b;
    Scrambler(int tapA, int tapB, uint32_t seed) : reg(seed & 0x7FFFFF), a(tapA), b(tapB) {}
    int operator()(int in) {
        const int out = (in ^ int(reg >> (a - 1)) ^ int(reg >> (b - 1))) & 1;
        reg = ((reg << 1) | uint32_t(out)) & 0x7FFFFF;
        return out;
    }
};

bool dtmfFreqs(char c, double& lo, double& hi) {
    static const char kKeys[] = "123A456B789C*0#D";
    static const double kRow[4] = {697, 770, 852, 941};
    static const double kCol[4] = {1209, 1336, 1477, 1633};
    c = char(std::toupper(static_cast<unsigned char>(c)));
    const char* p = c ? std::strchr(kKeys, c) : nullptr;
    if (!p) return false;
    const int k = int(p - kKeys);
    lo = kRow[k / 4];
    hi = kCol[k % 4];
    return true;
}

// Raised-cosine (Nyquist) pulse, x in symbol periods.
double raisedCosine(double x, double beta) {
    if (std::abs(x) < 1e-9) return 1.0;
    const double d = 1.0 - 4.0 * beta * beta * x * x;
    if (std::abs(d) < 1e-6) {
        const double y = 1.0 / (2.0 * beta);
        return (kPi / 4.0) * std::sin(kPi * y) / (kPi * y);
    }
    return std::sin(kPi * x) / (kPi * x) * std::cos(kPi * beta * x) / d;
}

// ---------------------------------------------------------------------------------------------
// Symbol sequences for the analog modem's V.34 upstream (QAM) ...
// ---------------------------------------------------------------------------------------------

// S / S-bar: alternate between a point and the same point rotated by 90 degrees.
std::vector<cd> symS(int n, bool bar) {
    std::vector<cd> s(n);
    const cd p = bar ? cd(-1, -1) : cd(1, 1);
    for (int k = 0; k < n; ++k) s[k] = (k & 1) ? p * cd(0, 1) : p;
    return s;
}

// PP: six periods of a 48-symbol constant-amplitude (CAZAC) sequence.
std::vector<cd> symPP() {
    std::vector<cd> s;
    for (int rep = 0; rep < 6; ++rep)
        for (int k = 0; k < 48; ++k) s.push_back(std::polar(std::sqrt(2.0), kPi * k * k / 48.0));
    return s;
}

// Scrambled 4-point (QPSK) symbols. `source` returns the next unscrambled bit.
template <class Source>
std::vector<cd> symQpsk(int n, Scrambler& scr, Source source) {
    std::vector<cd> s(n);
    for (int k = 0; k < n; ++k) {
        const int b0 = scr(source()), b1 = scr(source());
        s[k] = cd(b0 ? 1 : -1, b1 ? 1 : -1);
    }
    return s;
}

std::vector<cd> symTrn(int n, Scrambler& scr) {
    return symQpsk(n, scr, [] { return 1; });
}

// A repeating 16-bit pattern (e.g. V.34's J = 0x0991), scrambled.
std::vector<cd> symPattern(int n, Scrambler& scr, uint16_t pattern) {
    int i = 0;
    return symQpsk(n, scr, [&] { return (pattern >> (15 - (i++ & 15))) & 1; });
}

// Scrambled random data on a 16-point constellation (normalised to the QPSK power).
std::vector<cd> symData(int n, Scrambler& scr, dsp::Rng& rng) {
    std::vector<cd> s(n);
    const double norm = 1.0 / std::sqrt(5.0);
    auto lvl = [](int b0, int b1) { return double((b0 ? 1 : -1) * (b1 ? 1 : 3)); };
    for (int k = 0; k < n; ++k) {
        const int b0 = scr(rng.bit()), b1 = scr(rng.bit()), b2 = scr(rng.bit()), b3 = scr(rng.bit());
        s[k] = cd(lvl(b0, b1), lvl(b2, b3)) * norm;
    }
    return s;
}

// ---------------------------------------------------------------------------------------------
// ... and PCM sequences for the digital modem's V.90 downstream (one value per 8 kHz sample).
// ---------------------------------------------------------------------------------------------

// A sign pattern repeated at a fixed Ucode level, e.g. {+,+,+,-,-,-} -> 1333 Hz.
std::vector<float> pcmPattern(int n, const std::vector<int>& pattern, double level) {
    std::vector<float> s(n);
    for (int i = 0; i < n; ++i) s[i] = float(level * pattern[i % pattern.size()]);
    return s;
}

// Scrambled ones mapped to +/-level.
std::vector<float> pcmTrn(int n, Scrambler& scr, double level) {
    std::vector<float> s(n);
    for (int i = 0; i < n; ++i) s[i] = float(scr(1) ? level : -level);
    return s;
}

// Random signs over a set of Ucode levels - the texture of PCM data.
std::vector<float> pcmMultiLevel(int n, Scrambler& scr, dsp::Rng& rng, const std::vector<int>& ucodes) {
    std::vector<float> s(n);
    for (int i = 0; i < n; ++i) {
        const double v = dsp::ucodeLevel(ucodes[size_t(rng.range(0, int(ucodes.size()) - 1))]);
        s[i] = float(scr(rng.bit()) ? v : -v);
    }
    return s;
}

// Bits sent as 6-sample blocks of the Sd pattern with differential polarity.
std::vector<float> pcmBlocks(const std::vector<int>& bits, int reps, double level) {
    static const int kBlock[6] = {1, 1, 1, -1, -1, -1};
    std::vector<float> s;
    int sign = 1;
    for (int r = 0; r < reps; ++r)
        for (int b : bits) {
            if (b) sign = -sign;
            for (int v : kBlock) s.push_back(float(level * v * sign));
        }
    return s;
}

// A contiguous transmission made of named parts (e.g. S, S-bar, PP, TRN).
template <class T>
struct Burst {
    struct Part {
        size_t start, count;
        std::string name, info;
        float hz;
    };
    std::vector<T> data;
    std::vector<Part> parts;

    void add(std::string name, std::string info, float hz, const std::vector<T>& d) {
        parts.push_back({data.size(), d.size(), std::move(name), std::move(info), hz});
        data.insert(data.end(), d.begin(), d.end());
    }
    double timeOf(const std::string& name, double t0, double rate) const {
        for (const Part& p : parts)
            if (p.name == name) return t0 + double(p.start) / rate;
        return t0;
    }
    double duration(double rate) const { return double(data.size()) / rate; }
};

// ---------------------------------------------------------------------------------------------
// The builder: one track per party plus the segment / phase / log annotations.
// ---------------------------------------------------------------------------------------------

class Builder {
public:
    Handshake hs;
    std::vector<float> net, caller, answer;
    dsp::Rng rng{0x56A11CE5D1A1ull};

    static long idx(double t) { return std::lround(t * kFs); }

    std::vector<float>& track(Party p) {
        switch (p) {
            case Party::Caller: return caller;
            case Party::Answer: return answer;
            default: return net;
        }
    }
    static void ensure(std::vector<float>& b, long n) {
        if (long(b.size()) < n) b.resize(size_t(n), 0.0f);
    }

    void segment(Party p, double t0, double t1, std::string name, std::string info, float hz = 0) {
        hs.segments.push_back({t0, t1, p, std::move(name), std::move(info), hz});
    }
    void log(double t, Party p, std::string text) { hs.log.push_back({t, p, std::move(text)}); }
    void phase(double t0, double t1, std::string name, std::string blurb, uint32_t rgb) {
        hs.phases.push_back({t0, t1, std::move(name), std::move(blurb), rgb});
    }

    // Sum of sine tones with raised-cosine edges.
    void tones(Party p, double t0, double dur, std::vector<std::pair<double, double>> freqAmp,
               double ramp = 0.004) {
        auto& b = track(p);
        const long i0 = idx(t0), n = idx(t0 + dur) - i0;
        ensure(b, i0 + n);
        for (long i = 0; i < n; ++i) {
            const double t = double(i) / kFs;
            const double env = std::min(dsp::smoothStep(t / ramp), dsp::smoothStep(double(n - i) / kFs / ramp));
            double s = 0;
            for (auto& [f, a] : freqAmp) s += a * std::sin(kTwoPi * f * t);
            b[size_t(i0 + i)] += float(env * s);
        }
    }

    // Mechanical click: hook switch / relay.
    void click(Party p, double t0, double amp) {
        auto& b = track(p);
        const long i0 = idx(t0), n = idx(0.04);
        ensure(b, i0 + n);
        for (long i = 0; i < n; ++i) {
            const double t = double(i) / kFs;
            const double s = std::exp(-t / 0.0015) * 0.8 * rng.gauss() + std::exp(-t / 0.006) * std::sin(kTwoPi * 420 * t);
            b[size_t(i0 + i)] += float(amp * s);
        }
    }

    // A carrier whose phase flips by 180 degrees at each time in `flips` (BPSK / DPSK / tone
    // reversals). Each flip is smoothed over `tw` seconds. Optional sinusoidal AM.
    void carrier(Party p, double t0, double t1, double fc, double amp, std::vector<double> flips,
                 double tw = 0.001, double amDepth = 0.0, double amHz = 0.0, double ramp = 0.003) {
        auto& b = track(p);
        const long i0 = idx(t0), i1 = idx(t1);
        ensure(b, i1);
        std::sort(flips.begin(), flips.end());
        size_t next = 0;
        double sign = 1.0;
        for (long i = i0; i < i1; ++i) {
            const double t = double(i) / kFs;
            while (next < flips.size() && t >= flips[next] + tw / 2) {
                sign = -sign;
                ++next;
            }
            double e = sign;
            if (next < flips.size() && t > flips[next] - tw / 2)
                e = sign * std::cos(kPi * dsp::smoothStep((t - (flips[next] - tw / 2)) / tw));
            const double edge = std::min(dsp::smoothStep((t - t0) / ramp), dsp::smoothStep((t1 - t) / ramp));
            const double am = 1.0 + amDepth * std::sin(kTwoPi * amHz * (t - t0));
            b[size_t(i)] += float(amp * edge * am * e * std::sin(kTwoPi * fc * (t - t0)));
        }
    }

    static std::vector<double> dpskFlips(double t0, const std::vector<int>& bits, double rate) {
        std::vector<double> f;
        for (size_t k = 0; k < bits.size(); ++k)
            if (bits[k]) f.push_back(t0 + double(k) / rate);
        return f;
    }

    // Continuous-phase binary FSK (V.21).
    double fsk(Party p, double t0, const std::vector<int>& bits, double fMark, double fSpace, double baud, double amp) {
        auto& b = track(p);
        const double dur = double(bits.size()) / baud;
        const long i0 = idx(t0), i1 = idx(t0 + dur);
        ensure(b, i1);
        double ph = 0;
        for (long i = i0; i < i1; ++i) {
            const double t = double(i) / kFs - t0;
            const size_t k = std::min(bits.size() - 1, size_t(std::max(0.0, t * baud)));
            ph += kTwoPi * (bits[k] ? fMark : fSpace) / kFs;
            const double edge = std::min(dsp::smoothStep(t / 0.003), dsp::smoothStep((dur - t) / 0.003));
            b[size_t(i)] += float(amp * edge * std::sin(ph));
        }
        return t0 + dur;
    }

    // V.34 line probing signal: tones every 150 Hz from 150 to 3750 Hz, except 900, 1200, 1800
    // and 2400 Hz, each at 0 or 180 degrees. L1 (until tSwitch) is 6 dB above L2.
    void probe(Party p, double t0, double tSwitch, double t1, double ampL1, double ampL2) {
        static const int kSign[25] = {1, -1, 1, 1, 1, 0, -1, 0, 1, 1, 1, 0, -1, -1, 1, 0, -1, 1, 1, -1, 1, -1, -1, -1, -1};
        auto& b = track(p);
        const long i0 = idx(t0), i1 = idx(t1);
        ensure(b, i1);
        for (long i = i0; i < i1; ++i) {
            const double ta = double(i) / kFs, t = ta - t0;
            double s = 0;
            for (int k = 0; k < 25; ++k)
                if (kSign[k]) s += kSign[k] * std::cos(kTwoPi * 150.0 * (k + 1) * t);
            const double mix = dsp::smoothStep((ta - tSwitch) / 0.002 + 0.5);
            const double a = ampL1 + (ampL2 - ampL1) * mix;
            const double edge = std::min(dsp::smoothStep(t / 0.003), dsp::smoothStep((t1 - ta) / 0.003));
            b[size_t(i)] += float(a * edge * s);
        }
    }

    // Passband QAM: raised-cosine pulses at `baud`, carrier `fc`. Symbol k is centred on t0 + k/baud.
    void qam(Party p, double t0, const std::vector<cd>& sy, double baud, double fc, double amp) {
        if (sy.empty()) return;
        constexpr int kSpan = 6;
        const double T = 1.0 / baud;
        auto& b = track(p);
        const long i0 = idx(std::max(0.0, t0 - kSpan * T)), i1 = idx(t0 + (double(sy.size()) - 1 + kSpan) * T);
        ensure(b, i1);
        const long n = long(sy.size());
        for (long i = i0; i < i1; ++i) {
            const double t = double(i) / kFs, x = (t - t0) / T;
            const long k0 = std::max(0L, long(std::ceil(x - kSpan))), k1 = std::min(n - 1, long(std::floor(x + kSpan)));
            cd bb = 0;
            for (long k = k0; k <= k1; ++k) bb += sy[size_t(k)] * raisedCosine(x - double(k), 0.25);
            const double ph = kTwoPi * fc * t;
            b[size_t(i)] += float(amp * (bb.real() * std::cos(ph) - bb.imag() * std::sin(ph)));
        }
    }

    double emitQam(Party p, double t0, const Burst<cd>& burst, double baud, double fc, double amp) {
        qam(p, t0, burst.data, baud, fc, amp);
        for (const auto& part : burst.parts)
            segment(p, t0 + double(part.start) / baud, t0 + double(part.start + part.count) / baud, part.name, part.info, part.hz);
        return t0 + burst.duration(baud);
    }

    double emitPcm(Party p, double t0, const Burst<float>& burst) {
        auto& b = track(p);
        const long i0 = idx(t0);
        ensure(b, i0 + long(burst.data.size()));
        for (size_t i = 0; i < burst.data.size(); ++i) b[size_t(i0) + i] += burst.data[i];
        for (const auto& part : burst.parts)
            segment(p, t0 + double(part.start) / kFs, t0 + double(part.start + part.count) / kFs, part.name, part.info, part.hz);
        return t0 + burst.duration(kFs);
    }
};

}  // namespace

// ---------------------------------------------------------------------------------------------

namespace {

// Mixes the three tracks through the telephone-line model and packs up the result.
// The speaker copy fades out at `muteAt` seconds (never, if negative).
Handshake finish(Builder& B, double endT, double muteAt, float maxGain) {
    const size_t total = size_t(Builder::idx(endT));
    B.net.resize(total, 0.0f);
    B.caller.resize(total, 0.0f);
    B.answer.resize(total, 0.0f);

    auto hp1 = dsp::Biquad::highpass(kFs, 280, 0.54), hp2 = dsp::Biquad::highpass(kFs, 280, 1.31);
    auto lp1 = dsp::Biquad::lowpass(kFs, 3450, 0.54), lp2 = dsp::Biquad::lowpass(kFs, 3450, 1.31);
    dsp::Rng hiss(0xC0FFEE);
    std::vector<float> line(total);
    float peak = 1e-6f;
    for (size_t i = 0; i < total; ++i) {
        // The ISP side is digital: its signal reaches the line through a mu-law codec.
        double x = B.net[i] + 0.72 * B.caller[i] + 0.85 * dsp::ulawRoundTrip(B.answer[i]) + 0.0005 * hiss.gauss();
        x = lp2.process(lp1.process(hp2.process(hp1.process(x))));
        line[i] = float(x);
        peak = std::max(peak, std::abs(line[i]));
    }
    // Normalise to just below full scale, but by no more than `maxGain`.
    const float gain = std::min(0.89f / peak, maxGain);
    for (float& v : line) v *= gain;

    std::vector<float> speaker(line);
    for (size_t i = 0; i < total && muteAt >= 0; ++i) {
        const double ts = double(i) / kFs;
        speaker[i] *= float(1.0 - dsp::smoothStep((ts - muteAt) / 0.040));
    }

    std::stable_sort(B.hs.log.begin(), B.hs.log.end(), [](const LogLine& a, const LogLine& b) { return a.t < b.t; });
    std::stable_sort(B.hs.segments.begin(), B.hs.segments.end(),
                     [](const Segment& a, const Segment& b) { return a.t0 < b.t0; });
    B.hs.sampleRate = kFs;
    B.hs.line = std::move(line);
    B.hs.speaker = std::move(speaker);
    return std::move(B.hs);
}

// The caller gives up: on-hook click, result code, a moment of dead line.
Handshake hangUp(Builder& B, double t, const std::string& result, const std::string& blurb) {
    B.click(Party::Network, t, 0.30);
    B.log(t, Party::Caller, result);
    B.log(t + 0.001, Party::Network, "On-hook: the line is released");
    const double endT = t + 0.80;
    B.phase(t, endT, "HUNG UP", blurb, kColDialTone);
    B.hs.result = result;
    B.hs.resultTime = t;
    B.hs.hangupTime = t;
    // A call that never reaches the loud training signals would be normalised far higher than a
    // complete one. Cap the gain at about what a complete call gets, so dial tone and ringback
    // sound the same in every scenario.
    return finish(B, endT, -1, 1.55f);
}

}  // namespace

std::string dialString(const std::string& number) {
    std::string out;
    for (char ch : number) {
        double lo, hi;
        if (ch == ',')
            out += ch;
        else if (dtmfFreqs(ch, lo, hi))
            out += char(std::toupper(static_cast<unsigned char>(ch)));
    }
    return out;
}

Handshake synthesizeHandshake(const std::string& rawNumber, const CallOptions& options) {
    const std::string number = dialString(rawNumber);
    Builder B;
    const Party N = Party::Network, C = Party::Caller, A = Party::Answer;
    const double oneWay = 0.012;  // one-way delay through the network + detector latency (s)

    // ---- Off-hook and dial tone ---------------------------------------------------------------
    // S7 is how long the modem waits for a carrier after dialing. The default is 50 s; the
    // no-answer scenario sets it lower so the wait stays watchable.
    constexpr int kS7 = 20;
    B.log(0.0, C,
          std::string("AT") + (options.speakerAlwaysOn ? "M2" : "") +
              (options.scenario == Scenario::NoAnswer ? format("S7=%d", kS7) : "") + "DT" + number);
    B.click(N, 0.02, 0.45);
    B.log(0.02, N, "Off-hook: loop current flows");
    const double dialToneT0 = 0.10, dialT0 = 1.50;
    B.tones(N, dialToneT0, dialT0 - dialToneT0, {{350, 0.11}, {440, 0.11}}, 0.01);
    B.segment(N, dialToneT0, dialT0, "Dial tone",
              "Central-office dial tone: 350 Hz + 440 Hz, continuous. The modem waits for it before dialing.", 440);
    B.log(dialToneT0, N, "Dial tone 350 + 440 Hz");
    B.phase(0.0, dialT0, "DIAL TONE",
            "The modem picks up the line. The telephone exchange answers with dial tone (350 + 440 Hz).", kColDialTone);

    // ---- DTMF dialing --------------------------------------------------------------------------
    constexpr double kDtmfOn = 0.090, kDtmfOff = 0.090;
    double t = dialT0, dialEnd = dialT0;
    for (char ch : number) {
        if (ch == ',') {
            t += 2.0;
            continue;
        }
        double lo, hi;
        if (!dtmfFreqs(ch, lo, hi)) continue;
        B.tones(C, t, kDtmfOn, {{lo, 0.15}, {hi, 0.19}}, 0.003);
        B.segment(C, t, t + kDtmfOn, std::string(1, ch),
                  format("DTMF digit '%c': %.0f Hz (row) + %.0f Hz (column), %.0f ms tone, %.0f ms gap.", ch, lo, hi,
                         kDtmfOn * 1000, kDtmfOff * 1000),
                  float(hi));
        B.log(t, C, format("DTMF %c  %.0f + %.0f Hz", ch, lo, hi));
        dialEnd = t + kDtmfOn;
        t += kDtmfOn + kDtmfOff;
    }
    B.phase(dialT0, dialEnd, "DIALING",
            "The number goes out as DTMF: each digit is one low-group tone (697-941 Hz) plus one high-group tone "
            "(1209-1633 Hz).",
            kColDialing);

    // ---- Call setup and ringback ---------------------------------------------------------------
    B.click(N, dialEnd + 0.50, 0.10);
    const double ringT0 = dialEnd + 0.90;

    if (options.scenario == Scenario::Busy) {
        // Busy tone: 480 + 620 Hz, half a second on and half a second off.
        constexpr int kBursts = 4;
        for (int k = 0; k < kBursts; ++k) {
            const double t0 = ringT0 + k;
            B.tones(N, t0, 0.5, {{480, 0.09}, {620, 0.09}}, 0.005);
            B.segment(N, t0, t0 + 0.5, "Busy",
                      "Busy tone, 480 Hz + 620 Hz, 0.5 s on and 0.5 s off: the ISP's line is engaged.", 620);
        }
        B.log(ringT0, N, "Busy tone 480 + 620 Hz");
        const double hangT = ringT0 + kBursts;
        B.phase(dialEnd, hangT, "BUSY SIGNAL",
                "The exchange cannot ring the ISP: every line is in use. It plays busy tone (480 + 620 Hz, "
                "0.5 s on, 0.5 s off). The modem recognises the cadence and gives up.",
                kColFailed);
        return hangUp(B, hangT, "BUSY", "The modem hangs up and reports BUSY. No modem ever answered, so there was no handshake.");
    }
    if (options.scenario == Scenario::NoAnswer) {
        // Ringback cadence: 2 s on, 4 s off, until the S7 timer runs out.
        const double hangT = dialEnd + kS7;
        for (int k = 0; ringT0 + 6.0 * k < hangT - 0.2; ++k) {
            const double t0 = ringT0 + 6.0 * k, t1 = std::min(t0 + 2.0, hangT);
            B.tones(N, t0, t1 - t0, {{440, 0.09}, {480, 0.09}}, 0.01);
            B.segment(N, t0, t1, "Ringback",
                      "Ringback tone, 440 Hz + 480 Hz, 2 s on and 4 s off: the ISP's line is ringing.", 480);
            B.log(t0, N, format("Ringback 440 + 480 Hz (ring %d)", k + 1));
        }
        B.log(hangT - 0.001, C, format("S7 timer expired: no carrier after %d s", kS7));
        B.phase(dialEnd, hangT, "RINGING",
                format("The exchange routes the call and plays ringback (440 + 480 Hz, 2 s on, 4 s off). Nobody "
                       "picks up. The modem waits S7 = %d s for a carrier (the default is 50 s).",
                       kS7),
                kColRinging);
        return hangUp(B, hangT, "NO ANSWER",
                      "The modem hangs up and reports NO ANSWER. No modem ever answered, so there was no handshake.");
    }

    const double answerT = ringT0 + 1.40;  // the ISP picks up during the first ring
    B.tones(N, ringT0, answerT - ringT0, {{440, 0.09}, {480, 0.09}}, 0.01);
    B.segment(N, ringT0, answerT, "Ringback", "Ringback tone, 440 Hz + 480 Hz: the ISP's line is ringing.", 480);
    B.log(ringT0, N, "Ringback 440 + 480 Hz");
    B.click(N, answerT, 0.30);
    B.log(answerT, A, "ISP modem answers (off-hook)");
    B.phase(dialEnd, answerT, "RINGING",
            "The exchange routes the call. Ringback (440 + 480 Hz) plays until the ISP's modem picks up.", kColRinging);

    // ---- V.8: ANSam, CM / JM / CJ --------------------------------------------------------------
    const double ansT0 = answerT + 0.35;
    const double v21 = 300.0, octet = 10.0 / v21;
    const std::vector<uint8_t> cmOct = {0xE0, 0xC1, 0x45, 0x13, 0x90, 0x2A, 0x27};
    const std::vector<uint8_t> jmOct = {0xE0, 0xC1, 0x45, 0x13, 0x90, 0x2A, 0x8D, 0x47};
    const std::vector<int> cmBits = v8Sequence(cmOct), jmBits = v8Sequence(jmOct);
    const double cmDur = double(cmBits.size()) / v21, jmDur = double(jmBits.size()) / v21;

    const double cmT0 = ansT0 + 1.60;                   // caller detected ANSam and waited
    const double jmT0 = cmT0 + 2 * cmDur + 0.03;        // ISP has received two identical CMs
    const double cjDecided = jmT0 + 2 * jmDur + 0.03;   // caller has received two identical JMs
    const double cjT0 = cmT0 + std::ceil((cjDecided - cmT0) / octet - 1e-9) * octet;  // finish current octet

    std::vector<int> callerBits;
    const long nCm = std::lround((cjT0 - cmT0) * v21);
    for (long k = 0; k < nCm; ++k) callerBits.push_back(cmBits[size_t(k) % cmBits.size()]);
    for (int i = 0; i < 3; ++i) putOctet(callerBits, 0x00);
    const double cjEnd = B.fsk(C, cmT0, callerBits, 980, 1180, v21, 0.20);

    const double cjSeen = cjEnd + oneWay;
    const double jmEnd = jmT0 + std::ceil((cjSeen - jmT0) / octet - 1e-9) * octet;
    std::vector<int> answerBits;
    const long nJm = std::lround((jmEnd - jmT0) * v21);
    for (long k = 0; k < nJm; ++k) answerBits.push_back(jmBits[size_t(k) % jmBits.size()]);
    B.fsk(A, jmT0, answerBits, 1650, 1850, v21, 0.20);

    // V.8: the answer modem stops ANSam and stays silent for 75 ms before it sends JM.
    const double ansEnd = jmT0 - 0.075;
    std::vector<double> ansFlips;
    for (double f = ansT0 + 0.45; f < ansEnd - 0.02; f += 0.45) ansFlips.push_back(f);
    B.carrier(A, ansT0, ansEnd, 2100, 0.25, ansFlips, 0.0015, 0.20, 15.0, 0.01);

    B.segment(A, ansT0, ansEnd, "ANSam",
              "Answer tone: 2100 Hz, amplitude-modulated at 15 Hz, with a 180-degree phase reversal every 450 ms. "
              "The reversals make the network's echo cancellers switch off.",
              2100);
    B.segment(C, cmT0, cjT0, "CM",
              "Call Menu, repeated, over V.21 FSK (300 bit/s, 980/1180 Hz). Offers V.90 (analog end), V.34, "
              "V.32bis, V.22bis, V.21 and LAPM error control.",
              1180);
    B.segment(A, jmT0, jmEnd, "JM",
              "Joint Menu over V.21 channel 2 (1650/1850 Hz): the modes both modems share. The ISP says it is a "
              "V.90 digital modem on a digital line.",
              1850);
    B.segment(C, cjT0, cjEnd, "CJ", "CM terminator: three all-zero octets. The caller has seen JM, so V.8 is done.", 1180);

    B.log(ansT0, A, "ANSam 2100 Hz, 15 Hz AM, reversal/450 ms");
    if (!ansFlips.empty()) B.log(ansFlips[0], N, "Phase reversal: echo cancellers off");
    B.log(cmT0, C, "CM  " + hexBytes(cmOct));
    B.log(cmT0 + 0.001, C, "    V.90-analog V.34 V.32bis V.22bis LAPM");
    B.log(jmT0, A, "JM  " + hexBytes(jmOct));
    B.log(jmT0 + 0.001, A, "    V.90-digital, digital line, LAPM");
    B.log(cjT0, C, "CJ  00 00 00 - V.8 complete");

    const double c0 = cjEnd + 0.075, a0 = jmEnd + 0.075;  // 75 ms silence, then Phase 2
    const double p2 = std::min(c0, a0);
    B.log(p2, N, "Mode selected: V.90 (V.34 Phase 2 next)");
    B.phase(answerT, cmT0, "ANSWER TONE",
            "The ISP's modem sends ANSam: 2100 Hz with 15 Hz AM and a phase flip every 450 ms. The flips tell "
            "echo cancellers in the network to switch off; a data modem must hear its own signal untouched.",
            kColAnswer);
    B.phase(cmT0, p2, "V.8 NEGOTIATION",
            "Capability exchange at 300 bit/s (V.21 FSK). Caller sends CM, the Call Menu (980/1180 Hz); ISP "
            "replies with JM, the Joint Menu (1650/1850 Hz); caller confirms with CJ. Result: V.90.",
            kColV8);

    // ---- V.34 Phase 2: probing and ranging -----------------------------------------------------
    const double rInfo = 600.0;
    const std::vector<int> info0c = infoFrame({1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 1, 0});
    const std::vector<int> info0a = infoFrame({1, 1, 1, 1, 1, 1, 1, 1, 0, 1, 0, 1, 0});
    const double ci0End = c0 + double(info0c.size()) / rInfo;
    const double ai0End = a0 + double(info0a.size()) / rInfo;
    const double tA1 = std::max(ci0End, ai0End) + 0.30;  // ISP reverses tone A
    const double tB1 = tA1 + oneWay + 0.040;             // caller answers 40 ms after seeing A-bar
    const double cBOff = tB1 + 0.010;
    const double rtdMs = 2 * oneWay * 1000;
    const double aAOff = tB1 + oneWay + 0.050;

    auto flipsC = Builder::dpskFlips(c0, info0c, rInfo);
    flipsC.push_back(tB1);
    B.carrier(C, c0, cBOff, 1200, 0.20, flipsC);
    auto flipsA = Builder::dpskFlips(a0, info0a, rInfo);
    flipsA.push_back(tA1);
    B.carrier(A, a0, aAOff, 2400, 0.20, flipsA);

    const double l2Dur = 0.55 + rtdMs / 1000;  // L2 lasts at least 550 ms + round-trip delay
    const double aL1 = aAOff + 0.020, aL2 = aL1 + 0.160, aL2End = aL2 + l2Dur;
    B.probe(A, aL1, aL2, aL2End, 0.072, 0.036);
    const double cL1 = aL2End + oneWay + 0.060, cL2 = cL1 + 0.160, cL2End = cL2 + l2Dur;
    const double aA2Off = cL1 + oneWay + 0.030;
    B.carrier(A, aL2End, aA2Off, 2400, 0.20, {});
    B.probe(C, cL1, cL2, cL2End, 0.072, 0.036);

    const std::vector<int> info1c = infoFrame(randomBits(B.rng, 77));
    const double ci1 = cL2End + 0.010, ci1End = ci1 + double(info1c.size()) / rInfo;
    B.carrier(C, ci1, ci1End, 1200, 0.20, Builder::dpskFlips(ci1, info1c, rInfo));
    const std::vector<int> info1a = infoFrame(randomBits(B.rng, 38));
    const double aA3 = ci1End + oneWay + 0.020, ai1 = aA3 + 0.060, ai1End = ai1 + double(info1a.size()) / rInfo;
    B.carrier(A, aA3, ai1End, 2400, 0.20, Builder::dpskFlips(ai1, info1a, rInfo));

    B.segment(C, c0, ci0End, "INFO0c",
              "Caller's V.34 capabilities (symbol rates, power-reduction support), DPSK at 600 bit/s on a "
              "1200 Hz carrier.",
              1200);
    B.segment(C, ci0End, cBOff, "Tone B",
              "Tone B, 1200 Hz. Its phase reversal (B-bar) answers the ISP's A-bar exactly 40 ms later, so "
              "round-trip delay can be timed.",
              1200);
    B.segment(A, a0, ai0End, "INFO0a", "ISP's V.34 capabilities, DPSK at 600 bit/s on a 2400 Hz carrier.", 2400);
    B.segment(A, ai0End, aAOff, "Tone A",
              "Tone A, 2400 Hz. Its phase reversal (A-bar) starts the round-trip delay measurement.", 2400);
    B.segment(A, aL1, aL2, "L1",
              "Line probe L1: 21 tones from 150 to 3750 Hz in 150 Hz steps (900/1200/1800/2400 Hz left out), "
              "6 dB hot, 160 ms. The caller analyses the ISP-to-caller line.",
              3750);
    B.segment(A, aL2, aL2End, "L2",
              "Line probe L2: the same tone comb at normal level. The receiver measures loss and noise per tone "
              "to choose symbol rate, carrier frequency and pre-emphasis.",
              3750);
    B.segment(A, aL2End, aA2Off, "Tone A", "Tone A again: the ISP has finished probing and waits for the caller.", 2400);
    B.segment(C, cL1, cL2, "L1", "Caller's L1 probe: now the ISP analyses the caller-to-ISP (upstream) line.", 3750);
    B.segment(C, cL2, cL2End, "L2", "Caller's L2 probe at normal level, used by the ISP to plan the upstream.", 3750);
    B.segment(C, ci1, ci1End, "INFO1c",
              "Downstream probe results: power reduction, pre-emphasis filter and the highest symbol rate the "
              "caller can receive.",
              1200);
    B.segment(A, aA3, ai1, "Tone A", "Tone A, 2400 Hz, ahead of INFO1a.", 0);
    B.segment(A, ai1, ai1End, "INFO1a",
              "Upstream decision for the caller's V.34 transmitter: 3200 baud, 1829 Hz carrier, transmit level.",
              2400);

    B.log(c0, C, "INFO0c  DPSK 600 bit/s on 1200 Hz");
    B.log(a0, A, "INFO0a  DPSK 600 bit/s on 2400 Hz");
    B.log(ci0End, C, "Tone B 1200 Hz");
    B.log(ai0End, A, "Tone A 2400 Hz");
    B.log(tA1, A, "A-bar (tone A phase reversal)");
    B.log(tB1, C, "B-bar, 40 ms after A-bar");
    B.log(tB1 + oneWay, A, format("Round-trip delay = %.0f ms", rtdMs));
    B.log(aL1, A, "L1/L2 probe: 150-3750 Hz tone comb");
    B.log(cL1, C, "L1/L2 probe: 150-3750 Hz tone comb");
    B.log(ci1, C, "INFO1c  downstream probe results");
    B.log(ai1, A, "INFO1a  upstream: 3200 baud, 1829 Hz");

    const double p3 = std::max(ci1End, ai1End) + 0.060;
    B.phase(p2, p3, "PHASE 2: LINE PROBING",
            "V.34 Phase 2. INFO0 frames (DPSK, 600 bit/s on 1200/2400 Hz), tones A/B with phase reversals to "
            "time the round trip, then L1/L2: a comb of tones every 150 Hz that maps each direction's frequency "
            "response and noise.",
            kColPhase2);

    // ---- V.90 Phase 3: equaliser / echo-canceller training and DIL ----------------------------
    Scrambler scrA(5, 23, 0x2A5A5A), scrC(18, 23, 0x1C3C3C);
    const double U = dsp::ucodeLevel(84);  // training level, about -12 dBm0
    const std::vector<int> sdPat = {1, 1, 1, -1, -1, -1}, sdBar = {-1, -1, -1, 1, 1, 1};

    const double tJd = p3 + 0.200 + 0.016 + 0.550;
    const double cS = tJd + 0.400;               // caller has decoded Jd and starts its own training
    const double jdEnd = cS + oneWay + 0.050;    // ISP sees S, finishes with J'd

    Burst<float> isp3;
    isp3.add("Sd", "Sd: the PCM pattern +U+U+U-U-U-U repeated, i.e. a 1333 Hz tone. The caller locks its clock and "
                   "gain to it.", 1333, pcmPattern(int(0.200 * kFs), sdPat, U));
    isp3.add("Sd-bar", "Sd-bar: Sd with its sign inverted, marking the start of TRN1d.", 0,
             pcmPattern(int(0.016 * kFs), sdBar, U));
    isp3.add("TRN1d", "TRN1d: scrambled +/-U PCM codes, i.e. white noise, to train the caller's downstream equaliser.",
             3500, pcmTrn(int(0.550 * kFs), scrA, U));
    {
        std::vector<int> jd(16, 1);
        const auto r = randomBits(B.rng, 32);
        jd.insert(jd.end(), r.begin(), r.end());
        const int reps = std::max(1, int(std::lround((jdEnd - tJd) * kFs / (6.0 * double(jd.size())))));
        isp3.add("Jd", "Jd: the ISP's PCM capabilities (data rates, codec law), repeated until the caller replies.",
                 1500, pcmBlocks(jd, reps, U));
    }
    isp3.add("J'd", "J'd: terminates Jd.", 0, pcmPattern(int(0.030 * kFs), sdBar, U));
    const double isp3End = B.emitPcm(A, p3, isp3);

    Burst<cd> cal3;
    const double baud = 3200.0, fcUp = 1829.0, qamAmp = 0.15;
    cal3.add("S", "S: two alternating constellation points, a few strong spectral lines for the ISP's timing "
                  "recovery and gain control.", 1829, symS(256, false));
    cal3.add("S-bar", "S-bar: S rotated 180 degrees, a time marker.", 0, symS(16, true));
    cal3.add("PP", "PP: six periods of a 48-symbol constant-amplitude sequence with a flat spectrum, for fast "
                   "equaliser training.", 1829, symPP());
    cal3.add("TRN", "TRN: scrambled ones at 3200 baud, i.e. full-band noise. Trains the ISP's upstream equaliser "
                    "and echo canceller.", 3300, symTrn(1536, scrC));
    cal3.add("Ja", "Ja: tells the ISP how to run DIL (which PCM levels and sign patterns to send).", 2600,
             symPattern(480, scrC, 0x0991));
    const double cal3End = B.emitQam(C, cS, cal3, baud, fcUp, qamAmp);

    // Digital Impairment Learning: a scripted sweep through PCM levels (Ucodes) with simple sign
    // patterns, alternating with a fixed reference level.
    const double dil0 = cal3End + oneWay + 0.060;
    Burst<float> dil;
    {
        const std::vector<std::vector<int>> pats = {{1, 1, 1, 1, -1, -1, -1, -1},
                                                    {1, 1, -1, -1},
                                                    {1, 1, 1, -1, -1, -1},
                                                    {1, 1, 1, 1, 1, 1, -1, -1, -1, -1, -1, -1}};
        const int levels[] = {16, 32, 46, 58, 68, 76, 84, 90, 96, 100, 96, 88, 76, 56};
        std::vector<float> d;
        int k = 0;
        for (int u : levels) {
            const auto ref = pcmPattern(int(0.030 * kFs), pats[0], U);
            const auto trn = pcmPattern(int(0.055 * kFs), pats[size_t(k++ % 4)], dsp::ucodeLevel(u));
            d.insert(d.end(), ref.begin(), ref.end());
            d.insert(d.end(), trn.begin(), trn.end());
        }
        dil.add("DIL", "Digital Impairment Learning: the ISP plays a scripted sweep of PCM levels so the caller "
                       "learns which mu-law codes survive the network (robbed-bit signalling, digital pads).",
                3000, d);
    }
    const double dilEnd = B.emitPcm(A, dil0, dil);

    B.log(p3, A, "Sd  1333 Hz PCM pattern");
    B.log(isp3.timeOf("TRN1d", p3, kFs), A, "TRN1d  downstream equaliser training");
    B.log(tJd, A, "Jd  ISP PCM capabilities");
    B.log(cS, C, "S / PP / TRN  upstream training");
    B.log(cal3.timeOf("Ja", cS, baud), C, "Ja  DIL request");
    B.log(dil0, A, "DIL  probing PCM levels (Ucodes)");
    (void)isp3End;

    const double p4 = dilEnd + 0.050;
    B.phase(p3, p4, "PHASE 3: TRAINING",
            "Equaliser and echo-canceller training. The ISP's digital modem sends PCM training (Sd, TRN1d, Jd); "
            "the caller trains its V.34 upstream (S, PP, TRN). DIL then works out which PCM levels survive the "
            "phone network's digital path.",
            kColPhase3);

    // ---- V.90 Phase 4: final training, then data ----------------------------------------------
    Burst<float> isp4;
    isp4.add("Ri", "Ri: the ISP starts Phase 4.", 1000, pcmPattern(int(0.100 * kFs), {1, 1, 1, 1, -1, -1, -1, -1}, U));
    isp4.add("TRN2d", "TRN2d: PCM training across the full set of levels.", 3500,
             pcmMultiLevel(int(0.550 * kFs), scrA, B.rng, {68, 76, 84, 92}));
    isp4.add("MP", "MP: modulation parameters for the upstream (data rate, trellis code, precoder).", 3000,
             pcmTrn(int(0.150 * kFs), scrA, U));
    isp4.add("E", "E: end of training.", 0, pcmTrn(int(0.020 * kFs), scrA, U));
    isp4.add("B1d", "B1d: the first frame in data-mode format.", 0,
             pcmMultiLevel(int(0.060 * kFs), scrA, B.rng, {60, 72, 84, 96}));

    const double cS2 = p4 + 0.100 + oneWay + 0.040;
    Burst<cd> cal4;
    cal4.add("S", "S: timing marker for the ISP.", 1829, symS(128, false));
    cal4.add("S-bar", "S-bar: S rotated 180 degrees.", 0, symS(16, true));
    cal4.add("TRN", "TRN: final upstream training (scrambled ones).", 3300, symTrn(1280, scrC));
    cal4.add("CP", "CP: constellation parameters - which PCM levels the ISP should use for each downstream rate.",
             2600, symPattern(480, scrC, 0x0D91));
    cal4.add("E", "E: end of training.", 0, symTrn(64, scrC));
    cal4.add("B1", "B1: the first frame in data-mode format.", 0, symTrn(256, scrC));

    const double isp4End = p4 + isp4.duration(kFs);
    const double cal4End = cS2 + cal4.duration(baud);
    const double connectT = std::max(isp4End, cal4End) + 0.050;
    const double endT = connectT + 1.60;

    isp4.add("Data", "V.90 PCM downstream: one mu-law code per 125 us sample. Up to 56 kbit/s on paper; FCC "
                     "power limits kept real links near 53.3 kbit/s.",
             3500, pcmMultiLevel(int((endT - isp4End) * kFs) + 8, scrA, B.rng, {40, 56, 68, 76, 84, 92, 100}));
    cal4.add("Data", "V.34 upstream data at 3200 baud, scrambled, so it sounds like white noise.", 3300,
             symData(int((endT - cal4End) * baud) + 8, scrC, B.rng));
    B.emitPcm(A, p4, isp4);
    B.emitQam(C, cS2, cal4, baud, fcUp, qamAmp);

    B.log(p4, A, "Ri  start of Phase 4");
    B.log(isp4.timeOf("TRN2d", p4, kFs), A, "TRN2d  final PCM training");
    B.log(cS2, C, "S / TRN  final upstream training");
    B.log(isp4.timeOf("MP", p4, kFs), A, "MP  upstream modulation parameters");
    B.log(cal4.timeOf("CP", cS2, baud), C, "CP  downstream constellation");
    B.log(isp4End, A, "E / B1d  entering data mode");
    B.log(connectT, C, "CONNECT 50666/ARQ/V90/LAPM/V42BIS");  // also Handshake::result, below
    B.log(connectT + 0.001, N, "Down 50,666 bit/s V.90 | Up 31,200 bit/s V.34");
    B.log(connectT + 0.040, C,
          options.speakerAlwaysOn ? "Speaker stays on (ATM2). PPP starts." : "Speaker off (ATM1). PPP starts.");
    B.phase(p4, connectT, "PHASE 4: FINAL TRAINING",
            "Final training. The modems swap modulation and constellation parameters (MP, CP), then send E and "
            "B1 to switch into data mode.",
            kColPhase4);
    B.phase(connectT, endT, "CONNECTED",
            options.speakerAlwaysOn
                ? "CONNECT. With ATM2 the speaker stays on, so you hear what a modem normally hides: scrambled "
                  "data in both directions, which is white noise."
                : "CONNECT. The modem mutes its speaker (ATM1). The line still carries scrambled data in both "
                  "directions; that is the white noise in the spectrogram.",
            kColData);
    B.hs.connectTime = connectT;
    B.hs.result = "CONNECT 50666/ARQ/V90/LAPM/V42BIS";
    B.hs.resultTime = connectT;

    // ---- Mix the two directions through a telephone line ---------------------------------------
    return finish(B, endT, options.speakerAlwaysOn ? -1.0 : connectT, 1e9f);
}

bool writeWav(const std::string& path, const std::vector<float>& samples, int rate) {
    std::ofstream f(path, std::ios::binary);
    if (!f) return false;
    auto u32 = [&](uint32_t v) { f.write(reinterpret_cast<const char*>(&v), 4); };
    auto u16 = [&](uint16_t v) { f.write(reinterpret_cast<const char*>(&v), 2); };
    const uint32_t dataBytes = uint32_t(samples.size() * 2);
    f.write("RIFF", 4);
    u32(36 + dataBytes);
    f.write("WAVEfmt ", 8);
    u32(16);
    u16(1);  // PCM
    u16(1);  // mono
    u32(uint32_t(rate));
    u32(uint32_t(rate * 2));
    u16(2);
    u16(16);
    f.write("data", 4);
    u32(dataBytes);
    for (float s : samples) {
        const int16_t v = int16_t(std::lround(std::clamp(s, -1.0f, 1.0f) * 32767.0f));
        u16(uint16_t(v));
    }
    return bool(f);
}
