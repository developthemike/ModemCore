// Small DSP toolkit: filters, FFT, G.711 mu-law, deterministic RNG.
#pragma once

#include <cmath>
#include <complex>
#include <cstdint>
#include <vector>

namespace dsp {

constexpr double kPi = 3.14159265358979323846;
constexpr double kTwoPi = 2.0 * kPi;

// Raised-cosine step: 0 for u <= 0, 1 for u >= 1, smooth in between.
inline double smoothStep(double u) {
    if (u <= 0.0) return 0.0;
    if (u >= 1.0) return 1.0;
    return 0.5 - 0.5 * std::cos(kPi * u);
}

// RBJ-cookbook biquad, transposed direct form II.
struct Biquad {
    double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    double z1 = 0, z2 = 0;

    static Biquad lowpass(double fs, double f0, double q);
    static Biquad highpass(double fs, double f0, double q);

    double process(double x) {
        double y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }
};

// In-place iterative radix-2 FFT. a.size() must be a power of two.
void fft(std::vector<std::complex<float>>& a);

// ITU-T G.711 mu-law.
uint8_t ulawEncode(int16_t pcm);
int16_t ulawDecode(uint8_t code);
// Pass a [-1, 1] sample through an 8-bit mu-law codec (what the digital network does).
float ulawRoundTrip(float x);
// Linear magnitude (0..1) of V.90 Ucode u (0..127): the u-th positive mu-law level.
double ucodeLevel(int u);

// xorshift64* - small, fast, and deterministic so every run sounds identical.
class Rng {
public:
    explicit Rng(uint64_t seed) : s_(seed ? seed : 0x9E3779B97F4A7C15ull) {}
    uint64_t next() {
        s_ ^= s_ >> 12;
        s_ ^= s_ << 25;
        s_ ^= s_ >> 27;
        return s_ * 0x2545F4914F6CDD1Dull;
    }
    double uniform() { return double(next() >> 11) * (1.0 / 9007199254740992.0); }
    int bit() { return int(next() >> 63); }
    int range(int lo, int hi) { return lo + int(next() % uint64_t(hi - lo + 1)); }
    double gauss() {
        double u1 = uniform(), u2 = uniform();
        if (u1 < 1e-12) u1 = 1e-12;
        return std::sqrt(-2.0 * std::log(u1)) * std::cos(kTwoPi * u2);
    }

private:
    uint64_t s_;
};

}  // namespace dsp
