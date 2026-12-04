#include <complex>
#include <vector>

#include "check.hpp"
#include "dsp.hpp"

TEST(smooth_step_is_a_clamped_raised_cosine) {
    CHECK_NEAR(dsp::smoothStep(-1.0), 0.0, 0);
    CHECK_NEAR(dsp::smoothStep(0.0), 0.0, 0);
    CHECK_NEAR(dsp::smoothStep(0.5), 0.5, 1e-12);
    CHECK_NEAR(dsp::smoothStep(1.0), 1.0, 0);
    CHECK_NEAR(dsp::smoothStep(7.0), 1.0, 0);
    for (double u = 0.0; u < 1.0; u += 0.01) CHECK(dsp::smoothStep(u + 0.01) >= dsp::smoothStep(u));
}

TEST(ulaw_matches_g711_reference_points) {
    // Values every G.711 mu-law implementation agrees on.
    CHECK(dsp::ulawEncode(0) == 0xFF);
    CHECK(dsp::ulawEncode(32767) == 0x80);
    CHECK(dsp::ulawEncode(-32768) == 0x00);
    CHECK(dsp::ulawDecode(0xFF) == 0);
    CHECK(dsp::ulawDecode(0x7F) == 0);
    CHECK(dsp::ulawDecode(0x80) == 32124);
    CHECK(dsp::ulawDecode(0x00) == -32124);
    CHECK(dsp::ulawDecode(0xF0) == 120);  // top of the first (finest) segment
    CHECK(dsp::ulawDecode(0xEF) == 132);  // first step of the second segment
}

TEST(ulaw_codes_survive_a_round_trip) {
    for (int c = 0; c < 256; ++c) {
        if (c == 0x7F) continue;  // "negative zero" decodes to 0, which encodes as 0xFF
        CHECK(dsp::ulawEncode(dsp::ulawDecode(uint8_t(c))) == uint8_t(c));
    }
}

TEST(ulaw_is_monotonic_and_symmetric) {
    int prev = dsp::ulawDecode(dsp::ulawEncode(-32768));
    for (int v = -32768; v <= 32767; v += 7) {
        const int d = dsp::ulawDecode(dsp::ulawEncode(int16_t(v)));
        CHECK(d >= prev);
        prev = d;
    }
    for (int v = 1; v <= 32767; v += 13)
        CHECK(dsp::ulawDecode(dsp::ulawEncode(int16_t(v))) == -dsp::ulawDecode(dsp::ulawEncode(int16_t(-v))));
}

TEST(ulaw_quantisation_error_stays_within_half_a_step) {
    // Step size doubles per segment: 8, 16, ... 1024 on the 16-bit scale used here.
    for (int v = -32635; v <= 32635; v += 3) {
        const int d = dsp::ulawDecode(dsp::ulawEncode(int16_t(v)));
        const int mag = std::abs(v) + 0x84;
        int step = 8;
        for (int top = 0x100; top <= mag && step < 1024; top <<= 1) step <<= 1;
        CHECK(std::abs(d - v) <= step / 2);
    }
}

TEST(ulaw_round_trip_clamps_out_of_range_input) {
    CHECK_NEAR(dsp::ulawRoundTrip(5.0f), dsp::ulawRoundTrip(1.0f), 0);
    CHECK_NEAR(dsp::ulawRoundTrip(-5.0f), dsp::ulawRoundTrip(-1.0f), 0);
    CHECK_NEAR(dsp::ulawRoundTrip(0.0f), 0.0, 0);
}

TEST(ucode_levels_are_the_positive_ulaw_levels) {
    // V.90 Ucode u is the u-th positive mu-law level: mu-law code 0xFF - u.
    for (int u = 0; u < 128; ++u)
        CHECK_NEAR(dsp::ucodeLevel(u), dsp::ulawDecode(uint8_t(0xFF - u)) / 32768.0, 1e-12);
    CHECK_NEAR(dsp::ucodeLevel(-3), dsp::ucodeLevel(0), 0);
    CHECK_NEAR(dsp::ucodeLevel(500), dsp::ucodeLevel(127), 0);
}

TEST(fft_of_an_impulse_is_flat) {
    std::vector<std::complex<float>> a(64);
    a[0] = 1.0f;
    dsp::fft(a);
    for (const auto& v : a) {
        CHECK_NEAR(v.real(), 1.0, 1e-6);
        CHECK_NEAR(v.imag(), 0.0, 1e-6);
    }
}

TEST(fft_puts_a_sine_in_its_bin) {
    constexpr int N = 256, kBin = 19;
    std::vector<std::complex<float>> a(N);
    for (int i = 0; i < N; ++i) a[size_t(i)] = float(std::cos(dsp::kTwoPi * kBin * i / N));
    dsp::fft(a);
    for (int k = 0; k < N; ++k) {
        const double expect = (k == kBin || k == N - kBin) ? N / 2.0 : 0.0;
        CHECK_NEAR(std::abs(a[size_t(k)]), expect, 1e-3);
    }
}

TEST(fft_conserves_energy) {
    constexpr int N = 1024;
    dsp::Rng rng(42);
    std::vector<std::complex<float>> a(N);
    double timeEnergy = 0;
    for (auto& v : a) {
        v = {float(rng.gauss()), float(rng.gauss())};
        timeEnergy += std::norm(v);
    }
    dsp::fft(a);
    double freqEnergy = 0;
    for (const auto& v : a) freqEnergy += std::norm(v);
    CHECK_NEAR(freqEnergy / N / timeEnergy, 1.0, 1e-4);
}

namespace {

// Steady-state gain of a filter at one frequency.
double gainAt(dsp::Biquad f, double fs, double hz) {
    double peak = 0;
    for (int i = 0; i < 8000; ++i) {
        const double y = f.process(std::sin(dsp::kTwoPi * hz * i / fs));
        if (i > 6000) peak = std::max(peak, std::abs(y));
    }
    return peak;
}

}  // namespace

TEST(biquad_lowpass_passes_low_and_stops_high) {
    const auto lp = dsp::Biquad::lowpass(8000, 1000, 0.7071);
    CHECK_NEAR(gainAt(lp, 8000, 50), 1.0, 0.01);
    CHECK_NEAR(gainAt(lp, 8000, 1000), 0.7071, 0.01);  // -3 dB at the corner for a Butterworth Q
    CHECK(gainAt(lp, 8000, 3500) < 0.05);
}

TEST(biquad_highpass_stops_low_and_passes_high) {
    const auto hp = dsp::Biquad::highpass(8000, 1000, 0.7071);
    CHECK(gainAt(hp, 8000, 50) < 0.01);
    CHECK_NEAR(gainAt(hp, 8000, 1000), 0.7071, 0.01);
    CHECK_NEAR(gainAt(hp, 8000, 3500), 1.0, 0.02);
}

TEST(rng_is_deterministic_and_in_range) {
    dsp::Rng a(123), b(123), c(124);
    bool differs = false;
    for (int i = 0; i < 1000; ++i) {
        const uint64_t x = a.next();
        CHECK(x == b.next());
        differs = differs || x != c.next();
    }
    CHECK(differs);

    dsp::Rng r(7);
    int ones = 0;
    double sum = 0, sumSq = 0;
    constexpr int n = 20000;
    for (int i = 0; i < n; ++i) {
        const double u = r.uniform();
        CHECK(u >= 0.0 && u < 1.0);
        const int k = r.range(-2, 5);
        CHECK(k >= -2 && k <= 5);
        ones += r.bit();
        const double g = r.gauss();
        sum += g;
        sumSq += g * g;
    }
    CHECK_NEAR(double(ones) / n, 0.5, 0.02);
    CHECK_NEAR(sum / n, 0.0, 0.03);
    CHECK_NEAR(sumSq / n, 1.0, 0.05);
}

TEST(rng_accepts_a_zero_seed) {
    dsp::Rng r(0);
    CHECK(r.next() != 0);
}
