#include "dsp.hpp"

#include <algorithm>
#include <utility>

namespace dsp {

Biquad Biquad::lowpass(double fs, double f0, double q) {
    const double w0 = kTwoPi * f0 / fs, c = std::cos(w0), alpha = std::sin(w0) / (2.0 * q);
    const double a0 = 1.0 + alpha;
    Biquad f;
    f.b0 = (1.0 - c) / 2.0 / a0;
    f.b1 = (1.0 - c) / a0;
    f.b2 = (1.0 - c) / 2.0 / a0;
    f.a1 = -2.0 * c / a0;
    f.a2 = (1.0 - alpha) / a0;
    return f;
}

Biquad Biquad::highpass(double fs, double f0, double q) {
    const double w0 = kTwoPi * f0 / fs, c = std::cos(w0), alpha = std::sin(w0) / (2.0 * q);
    const double a0 = 1.0 + alpha;
    Biquad f;
    f.b0 = (1.0 + c) / 2.0 / a0;
    f.b1 = -(1.0 + c) / a0;
    f.b2 = (1.0 + c) / 2.0 / a0;
    f.a1 = -2.0 * c / a0;
    f.a2 = (1.0 - alpha) / a0;
    return f;
}

void fft(std::vector<std::complex<float>>& a) {
    const size_t n = a.size();
    for (size_t i = 1, j = 0; i < n; ++i) {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) std::swap(a[i], a[j]);
    }
    for (size_t len = 2; len <= n; len <<= 1) {
        const double ang = -kTwoPi / double(len);
        const std::complex<double> wl(std::cos(ang), std::sin(ang));
        for (size_t i = 0; i < n; i += len) {
            std::complex<double> w(1.0, 0.0);
            for (size_t k = 0; k < len / 2; ++k) {
                const std::complex<float> wf(float(w.real()), float(w.imag()));
                const std::complex<float> u = a[i + k];
                const std::complex<float> v = a[i + k + len / 2] * wf;
                a[i + k] = u + v;
                a[i + k + len / 2] = u - v;
                w *= wl;
            }
        }
    }
}

uint8_t ulawEncode(int16_t pcm16) {
    constexpr int kBias = 0x84, kClip = 32635;
    int pcm = pcm16;
    int sign = 0;
    if (pcm < 0) {
        pcm = -pcm;
        sign = 0x80;
    }
    if (pcm > kClip) pcm = kClip;
    pcm += kBias;
    int exponent = 7;
    for (int mask = 0x4000; (pcm & mask) == 0 && exponent > 0; --exponent, mask >>= 1) {
    }
    const int mantissa = (pcm >> (exponent + 3)) & 0x0F;
    return uint8_t(~(sign | (exponent << 4) | mantissa));
}

int16_t ulawDecode(uint8_t code) {
    code = uint8_t(~code);
    const int sign = code & 0x80, exponent = (code >> 4) & 7, mantissa = code & 0x0F;
    const int sample = (((mantissa << 3) + 0x84) << exponent) - 0x84;
    return int16_t(sign ? -sample : sample);
}

float ulawRoundTrip(float x) {
    x = std::clamp(x, -1.0f, 1.0f);
    return float(ulawDecode(ulawEncode(int16_t(std::lround(x * 32767.0f))))) / 32768.0f;
}

double ucodeLevel(int u) {
    u = std::clamp(u, 0, 127);
    const int e = u >> 4, m = u & 15;
    return double((((m << 3) + 0x84) << e) - 0x84) / 32768.0;
}

}  // namespace dsp
