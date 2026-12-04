// 56K modem handshake visualiser.
//
// Synthesises a complete V.90 dial-up call (dial tone -> DTMF -> ringback -> V.8 -> V.34 Phase 2 ->
// V.90 Phases 3/4 -> CONNECT), plays it through the sound card and draws it as a live spectrogram
// with protocol annotations, a timeline of who is transmitting what, and a modem event log.

#define GL_SILENCE_DEPRECATION
#include <GLFW/glfw3.h>

// The OpenGL header that ships with Windows stops at version 1.1.
#ifndef GL_CLAMP_TO_EDGE
#define GL_CLAMP_TO_EDGE 0x812F
#endif
#ifndef GL_GENERATE_MIPMAP
#define GL_GENERATE_MIPMAP 0x8191
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <complex>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "audio_out.hpp"
#include "dsp.hpp"
#include "gfx.hpp"
#include "handshake.hpp"

namespace {

using gfx::rgba;

constexpr uint32_t kBg = rgba(0x0A0D13);
constexpr uint32_t kPanel = rgba(0x111722);
constexpr uint32_t kBorder = rgba(0x263041);
constexpr uint32_t kText = rgba(0xD5DCE4);
constexpr uint32_t kDim = rgba(0x8B95A1);
constexpr uint32_t kFaint = rgba(0x3B4453);
constexpr uint32_t kCaller = rgba(0x4FC3F7);
constexpr uint32_t kAnswer = rgba(0xFFB74D);
constexpr uint32_t kNetwork = rgba(0xB39DDB);
constexpr uint32_t kAccent = rgba(0x7EE787);

uint32_t partyColor(Party p) {
    switch (p) {
        case Party::Caller: return kCaller;
        case Party::Answer: return kAnswer;
        default: return kNetwork;
    }
}

const char* partyTag(Party p) {
    switch (p) {
        case Party::Caller: return "CALLER";
        case Party::Answer: return "ISP";
        default: return "LINE";
    }
}

std::string fmt(const char* f, double v) {
    char b[64];
    std::snprintf(b, sizeof b, f, v);
    return b;
}

// Matplotlib "inferno"-like colour map.
void inferno(float t, uint8_t* out) {
    static const float k[8][3] = {{0, 0, 4},       {40, 11, 84},   {101, 21, 110}, {159, 42, 99},
                                  {212, 72, 66},   {245, 125, 21}, {250, 193, 39}, {252, 255, 164}};
    t = std::clamp(t, 0.0f, 1.0f) * 7.0f;
    const int i = std::min(6, int(t));
    const float f = t - float(i);
    for (int c = 0; c < 3; ++c) out[c] = uint8_t(k[i][c] + (k[i + 1][c] - k[i][c]) * f);
}

// ---------------------------------------------------------------------------------------------
// Spectrogram: STFT of the whole call, stored as a row of GL textures (time on x, Hz on y).
// ---------------------------------------------------------------------------------------------
class Spectrogram {
public:
    static constexpr int kWin = 384, kFft = 1024, kHop = 32, kTile = 2048;
    static constexpr float kDbLo = -84.0f, kDbHi = -14.0f;

    void build(const std::vector<float>& x, int fs) {
        fs_ = fs;
        const int bins = kFft / 2 + 1;
        const int cols = int(x.size() / kHop) + 1;
        std::vector<float> win(kWin);
        double wsum = 0;
        for (int i = 0; i < kWin; ++i) {
            win[size_t(i)] = float(0.5 - 0.5 * std::cos(dsp::kTwoPi * (i + 0.5) / kWin));
            wsum += win[size_t(i)];
        }
        const float norm = float(2.0 / wsum);
        std::vector<std::complex<float>> buf(kFft);

        for (int c0 = 0; c0 < cols; c0 += kTile) {
            const int n = std::min(kTile, cols - c0);
            std::vector<uint8_t> img(size_t(n) * bins * 3);
            for (int j = 0; j < n; ++j) {
                const long centre = long(c0 + j) * kHop;
                std::fill(buf.begin(), buf.end(), std::complex<float>(0, 0));
                for (int i = 0; i < kWin; ++i) {
                    const long s = centre - kWin / 2 + i;
                    if (s >= 0 && s < long(x.size())) buf[size_t(i)] = x[size_t(s)] * win[size_t(i)];
                }
                dsp::fft(buf);
                for (int k = 0; k < bins; ++k) {
                    const float db = 20.0f * std::log10(std::abs(buf[size_t(k)]) * norm + 1e-9f);
                    inferno((db - kDbLo) / (kDbHi - kDbLo), &img[(size_t(k) * n + j) * 3]);
                }
            }
            GLuint tex = 0;
            glGenTextures(1, &tex);
            glBindTexture(GL_TEXTURE_2D, tex);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
            glTexParameteri(GL_TEXTURE_2D, GL_GENERATE_MIPMAP, GL_TRUE);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, n, bins, 0, GL_RGB, GL_UNSIGNED_BYTE, img.data());
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            tex_.push_back(tex);
            tileCols_.push_back(n);
        }
        glBindTexture(GL_TEXTURE_2D, 0);
    }

    // Draws the time range [ta, tb] (clipped to the recording), 0..fMax Hz, into the rectangle
    // whose left edge corresponds to `tLeft` and right edge to `tRight`.
    void draw(double ta, double tb, double tLeft, double tRight, float x0, float y0, float x1, float y1, float fMax,
              float bright) const {
        if (tb <= ta || tRight <= tLeft) return;
        const int bins = kFft / 2 + 1;
        const double colPerSec = double(fs_) / kHop;
        const float vTop = float((fMax * kFft / fs_ + 0.5) / bins), vBot = float(0.5 / bins);
        auto xOf = [&](double t) { return x0 + float((t - tLeft) / (tRight - tLeft)) * (x1 - x0); };
        glEnable(GL_TEXTURE_2D);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
        glColor4f(bright, bright, bright, 1.0f);
        for (size_t i = 0; i < tex_.size(); ++i) {
            const int c0 = int(i) * kTile, n = tileCols_[i];
            const double a = std::max({ta, (c0 - 0.5) / colPerSec, 0.0});
            const double b = std::min(tb, (c0 + n - 0.5) / colPerSec);
            if (b <= a) continue;
            const float u0 = float((a * colPerSec - c0 + 0.5) / n), u1 = float((b * colPerSec - c0 + 0.5) / n);
            glBindTexture(GL_TEXTURE_2D, tex_[i]);
            glBegin(GL_QUADS);
            glTexCoord2f(u0, vTop);
            glVertex2f(xOf(a), y0);
            glTexCoord2f(u1, vTop);
            glVertex2f(xOf(b), y0);
            glTexCoord2f(u1, vBot);
            glVertex2f(xOf(b), y1);
            glTexCoord2f(u0, vBot);
            glVertex2f(xOf(a), y1);
            glEnd();
        }
        glBindTexture(GL_TEXTURE_2D, 0);
        glDisable(GL_TEXTURE_2D);
    }

private:
    int fs_ = 8000;
    std::vector<GLuint> tex_;
    std::vector<int> tileCols_;
};

// ---------------------------------------------------------------------------------------------
// Application state and drawing
// ---------------------------------------------------------------------------------------------
struct App {
    Handshake hs;
    Spectrogram spec;
    std::unique_ptr<AudioPlayer> player;
    double liveSpan = 6.0;  // seconds shown in the live spectrogram
    float ui = 1.0f;        // HiDPI multiplier
    bool snapshot = false;
    // Overview rectangle (framebuffer pixels), for click-to-seek.
    float ovX0 = 0, ovX1 = 0, ovY0 = 0, ovY1 = 0;
    bool dragging = false;
    double dragT = -1;
    std::string lastFrame;  // what the previous frame showed; see renderWindow
};

struct Rect {
    float x, y, w, h;
    bool overlaps(const Rect& o) const { return x < o.x + o.w && o.x < x + w && y < o.y + o.h && o.y < y + h; }
};

void scissor(int fbH, float x, float y, float w, float h) {
    glEnable(GL_SCISSOR_TEST);
    glScissor(int(x), int(float(fbH) - (y + h)), int(std::max(0.0f, w)), int(std::max(0.0f, h)));
}
void noScissor() { glDisable(GL_SCISSOR_TEST); }

void panel(float x, float y, float w, float h, float s) {
    gfx::rect(x, y, w, h, kPanel);
    gfx::rectOutline(x, y, w, h, kBorder, std::max(1.0f, s));
}

const Phase* phaseAt(const Handshake& hs, double t) {
    for (const Phase& p : hs.phases)
        if (t >= p.t0 && t < p.t1) return &p;
    return hs.phases.empty() ? nullptr : (t < hs.phases.front().t0 ? &hs.phases.front() : &hs.phases.back());
}

const Segment* activeSegment(const Handshake& hs, Party who, double t) {
    const Segment* best = nullptr;
    for (const Segment& s : hs.segments)
        if (s.who == who && t >= s.t0 && t < s.t1) best = &s;
    return best;
}

// ---- Live (scrolling) spectrogram with annotations -------------------------------------------
void drawLive(App& app, int fbH, float x0, float y0, float x1, float y1, double t, float ts) {
    const Handshake& hs = app.hs;
    const float s = app.ui, w = x1 - x0, h = y1 - y0;
    const float fMax = 4000.0f;
    const double tl = t - app.liveSpan, tr = t;
    auto xOf = [&](double tt) { return x0 + float((tt - tl) / (tr - tl)) * w; };
    auto yOf = [&](double hz) { return y1 - float(hz / fMax) * h; };

    gfx::rect(x0, y0, w, h, rgba(0x000004));
    app.spec.draw(std::max(0.0, tl), tr, tl, tr, x0, y0, x1, y1, fMax, 1.0f);

    // Frequency grid and axis.
    const int labelStep = h / 8.0f < 10 * ts ? 1000 : 500;  // keep axis labels from colliding
    for (int hz = 0; hz <= 4000; hz += 500) {
        const float y = yOf(hz);
        if (hz > 0 && hz < 4000) gfx::line(x0, y, x1, y, rgba(0xFFFFFF, 22), 1);
        if (hz % labelStep) continue;
        const std::string lab = std::to_string(hz);
        gfx::text(x0 - gfx::textWidth(lab, ts) - 6 * s, std::clamp(y - 4 * ts, y0 - 2 * ts, y1 - 7 * ts), lab, kDim, ts);
    }
    gfx::text(x0 - gfx::textWidth("Hz", ts) - 6 * s, y1 + 3 * s, "Hz", kFaint, ts);

    // Time grid.
    for (int sec = int(std::ceil(std::max(0.0, tl))); sec <= int(tr); ++sec) {
        const float x = xOf(sec);
        gfx::line(x, y0, x, y1, rgba(0xFFFFFF, 18), 1);
        const std::string lab = std::to_string(sec) + "s";
        // Keep the label inside the plot's width: at the left edge it would run into "Hz".
        const float lw = gfx::textWidth(lab, ts);
        gfx::text(std::clamp(x - lw / 2, x0, x1 - lw), y1 + 3 * s, lab, kDim, ts);
    }

    scissor(fbH, x0, y0, w, h);

    // Phase boundaries, named along the bottom edge. A name that has scrolled off the left sticks
    // to the edge, shortened if the next phase's name follows close behind.
    for (size_t i = 0; i < hs.phases.size(); ++i) {
        const Phase& p = hs.phases[i];
        if (p.t0 > tr || p.t1 < tl) continue;
        const float px = std::max(x0, xOf(p.t0));
        if (p.t0 >= tl) gfx::line(px, y0, px, y1, rgba(p.rgb, 120), 1.5f * s);
        const float room = (i + 1 < hs.phases.size() && hs.phases[i + 1].t0 < tr) ? xOf(hs.phases[i + 1].t0) - px - 10 * s
                                                                                  : x1 - px - 10 * s;
        std::string name = p.name;
        while (!name.empty() && gfx::textWidth(name, ts) > room) name.pop_back();
        if (name.size() < 3) continue;
        gfx::rect(px + 1, y1 - 10 * ts, gfx::textWidth(name, ts) + 6 * s, 10 * ts, rgba(0x000000, 150));
        gfx::text(px + 4 * s, y1 - 9 * ts, name, rgba(p.rgb), ts);
    }

    // Signal labels, nudged to avoid overlapping each other.
    std::vector<Rect> placed;
    const float lh = 9 * ts;
    for (const Segment& sg : hs.segments) {
        if (sg.labelHz <= 0 || sg.t0 > tr || sg.t1 < tl) continue;
        const float tw = gfx::textWidth(sg.name, ts) + 8 * s;
        const float lx = std::max(x0 + 2 * s, std::min(xOf(sg.t0) + 2 * s, x1 - tw - 4 * s));
        const float base = yOf(sg.labelHz);
        const float tries[] = {base - lh - 2 * s, base + 3 * s, base - 2 * lh - 2 * s, base + lh + 3 * s};
        for (float ly : tries) {
            ly = std::clamp(ly, y0 + 2 * s, y1 - lh - 11 * ts);
            Rect r{lx, ly, tw, lh};
            bool clash = false;
            for (const Rect& o : placed) clash = clash || r.overlaps(o);
            if (clash) continue;
            placed.push_back(r);
            const uint32_t pc = partyColor(sg.who);
            gfx::rect(r.x, r.y, r.w, r.h, rgba(0x000000, 165));
            gfx::rect(r.x, r.y, 2 * s, r.h, pc);
            gfx::text(r.x + 5 * s, r.y + 1 * ts, sg.name, pc, ts);
            break;
        }
    }
    noScissor();

    // "Now" edge.
    gfx::line(x1 - 1, y0, x1 - 1, y1, kAccent, 2 * s);
    gfx::rectOutline(x0, y0, w, h, kBorder, s);
}

// ---- Overview: phases, full spectrogram, who-transmits-what lanes ----------------------------
void drawOverview(App& app, float x0, float y0, float x1, double t, float ts) {
    const Handshake& hs = app.hs;
    const float s = app.ui, w = x1 - x0;
    const double D = hs.duration();
    auto xOf = [&](double tt) { return x0 + float(std::clamp(tt / D, 0.0, 1.0)) * w; };

    float y = y0;
    // Phase band
    const float bandH = 11 * ts;
    for (const Phase& p : hs.phases) {
        const float a = xOf(p.t0), b = xOf(p.t1);
        const bool cur = t >= p.t0 && t < p.t1;
        gfx::rect(a, y, b - a - 1, bandH, rgba(p.rgb, cur ? 235 : (t >= p.t1 ? 120 : 55)));
        // Shorten to fit: drop the part after ':', then whole words, then characters.
        std::string name = p.name;
        const float room = b - a - 8 * s;
        if (gfx::textWidth(name, ts) > room) name = name.substr(0, name.find(':'));
        while (gfx::textWidth(name, ts) > room && name.find(' ') != std::string::npos) name.erase(name.rfind(' '));
        while (!name.empty() && gfx::textWidth(name, ts) > room) name.pop_back();
        gfx::text(a + 4 * s, y + 1.5f * ts, name, cur ? rgba(0x0A0D13) : rgba(0xFFFFFF, t >= p.t1 ? 230 : 140), ts);
    }
    y += bandH + 3 * s;

    // Spectrogram strip: the future is dimmed, the part already heard is bright.
    const float specH = 36 * ts;
    gfx::rect(x0, y, w, specH, rgba(0x000004));
    app.spec.draw(0, D, 0, D, x0, y, x1, y + specH, 4000, 0.28f);
    app.spec.draw(0, t, 0, D, x0, y, x1, y + specH, 4000, 1.0f);
    // live window bracket
    const float lx0 = xOf(std::max(0.0, t - app.liveSpan)), lx1 = xOf(t);
    gfx::rectOutline(lx0, y, std::max(2.0f, lx1 - lx0), specH, rgba(0xFFFFFF, 90), s);
    app.ovX0 = x0;
    app.ovX1 = x1;
    app.ovY0 = y0;
    const float specY0 = y;
    y += specH + 3 * s;

    // Lanes
    const float laneH = 10 * ts;
    const Party lanes[3] = {Party::Network, Party::Caller, Party::Answer};
    for (Party p : lanes) {
        gfx::rect(x0, y, w, laneH, rgba(0x000000, 70));
        const uint32_t pc = partyColor(p);
        gfx::text(x0 - gfx::textWidth(partyTag(p), ts) - 6 * s, y + 1.5f * ts, partyTag(p), pc, ts);
        for (const Segment& sg : hs.segments) {
            if (sg.who != p) continue;
            const float a = xOf(sg.t0), b = std::max(a + 1.0f, xOf(sg.t1));
            const bool heard = sg.t0 <= t;
            const bool cur = t >= sg.t0 && t < sg.t1;
            gfx::rect(a, y + s, b - a, laneH - 2 * s, gfx::withAlpha(pc, cur ? 1.0f : (heard ? 0.55f : 0.18f)));
            if (gfx::textWidth(sg.name, ts) < b - a - 4 * s)
                gfx::text(a + 3 * s, y + 1.5f * ts, sg.name, cur ? rgba(0x0A0D13) : rgba(0x0A0D13, heard ? 230 : 120), ts);
        }
        y += laneH + 2 * s;
    }

    // Playhead
    const float px = xOf(t);
    gfx::line(px, y0, px, y, kAccent, 2 * s);
    gfx::rect(px - 3 * s, specY0 - 2 * s, 6 * s, 4 * s, kAccent);

    // Time axis
    for (int sec = 0; sec <= int(D); sec += 2) {
        const float x = xOf(sec);
        gfx::line(x, y, x, y + 3 * s, kFaint, 1);
        const std::string lab = std::to_string(sec) + "s";
        gfx::text(std::min(x - gfx::textWidth(lab, ts) / 2, x1 - gfx::textWidth(lab, ts)), y + 4 * s, lab, kDim, ts);
    }
    app.ovY1 = y;
}

// ---- Oscilloscope ------------------------------------------------------------------------------
void drawScope(const App& app, float x, float y, float w, float h, double t, float ts) {
    const float s = app.ui;
    panel(x, y, w, h, s);
    gfx::text(x + 6 * s, y + 5 * s, "WAVEFORM  32 ms", kDim, ts);
    const float py0 = y + 12 * ts, ph = h - 12 * ts - 6 * s, mid = py0 + ph / 2;
    gfx::line(x + 6 * s, mid, x + w - 6 * s, mid, kFaint, 1);
    const auto& v = app.hs.line;
    const int fs = app.hs.sampleRate, n = fs * 32 / 1000;
    const long end = long(t * fs);
    std::vector<float> xy;
    for (int i = 0; i < n; ++i) {
        const long j = end - n + i;
        const float sv = (j >= 0 && j < long(v.size())) ? v[size_t(j)] : 0.0f;
        xy.push_back(x + 6 * s + (w - 12 * s) * float(i) / float(n - 1));
        xy.push_back(mid - std::clamp(sv * 1.4f, -1.0f, 1.0f) * ph * 0.48f);
    }
    gfx::polyline(xy, kAccent, 1.5f * s);
}

// ---- Instantaneous spectrum ---------------------------------------------------------------------
void drawSpectrum(const App& app, float x, float y, float w, float h, double t, float ts) {
    const float s = app.ui;
    panel(x, y, w, h, s);
    constexpr int N = 512;
    const auto& v = app.hs.line;
    const int fs = app.hs.sampleRate;
    std::vector<std::complex<float>> buf(N);
    const long end = long(t * fs);
    double wsum = 0;
    for (int i = 0; i < N; ++i) {
        const float wv = float(0.5 - 0.5 * std::cos(dsp::kTwoPi * (i + 0.5) / N));
        wsum += wv;
        const long j = end - N + i;
        buf[size_t(i)] = (j >= 0 && j < long(v.size())) ? v[size_t(j)] * wv : 0.0f;
    }
    dsp::fft(buf);

    const float px0 = x + 6 * s, px1 = x + w - 6 * s, py0 = y + 12 * ts, py1 = y + h - 10 * ts;
    const float dbLo = -95, dbHi = -10;
    const int kMax = N * 4000 / fs;
    std::vector<float> xy;
    int peakK = 0;
    float peakDb = -200;
    glBegin(GL_TRIANGLE_STRIP);
    for (int k = 1; k <= kMax; ++k) {
        const float db = 20.0f * std::log10(std::abs(buf[size_t(k)]) * float(2.0 / wsum) + 1e-9f);
        if (db > peakDb && k * fs / N > 100) {
            peakDb = db;
            peakK = k;
        }
        const float xx = px0 + (px1 - px0) * float(k) / float(kMax);
        const float yy = py1 - std::clamp((db - dbLo) / (dbHi - dbLo), 0.0f, 1.0f) * (py1 - py0);
        gfx::setColor(rgba(0x7EE787, 70));
        glVertex2f(xx, yy);
        gfx::setColor(rgba(0x7EE787, 8));
        glVertex2f(xx, py1);
        xy.push_back(xx);
        xy.push_back(yy);
    }
    glEnd();
    gfx::polyline(xy, kAccent, 1.2f * s);
    for (int khz = 0; khz <= 4; ++khz) {
        const float xx = px0 + (px1 - px0) * float(khz) / 4.0f;
        const std::string lab = std::to_string(khz) + "k";
        gfx::text(std::clamp(xx - gfx::textWidth(lab, ts) / 2, px0, px1 - gfx::textWidth(lab, ts)), py1 + 2 * s, lab,
                  kFaint, ts);
    }
    std::string title = "SPECTRUM";
    if (peakDb > -60 && peakK > 0 && peakK < N / 2) {
        // Parabolic interpolation between bins for a more exact peak frequency.
        auto dbAt = [&](int k) { return 20.0 * std::log10(std::abs(buf[size_t(k)]) + 1e-12); };
        const double a = dbAt(peakK - 1), b = dbAt(peakK), c = dbAt(peakK + 1), den = a - 2 * b + c;
        const double delta = std::abs(den) > 1e-9 ? std::clamp(0.5 * (a - c) / den, -0.5, 0.5) : 0.0;
        title += fmt("  peak %.0f Hz", (peakK + delta) * fs / N);
    }
    gfx::text(x + 6 * s, y + 5 * s, title, kDim, ts);
}

// ---- "Now" panel: current phase and what each modem is sending ---------------------------------
void drawNow(const App& app, int fbH, float x, float y, float w, float h, double t, float ts) {
    const float s = app.ui;
    panel(x, y, w, h, s);
    scissor(fbH, x, y, w, h);
    const Handshake& hs = app.hs;
    const float lh = 10 * ts, cw = 6 * ts, gap = 0.4f * lh;
    const size_t maxChars = size_t(std::max(8.0f, (w - 14 * s) / cw));
    const Phase* ph = phaseAt(hs, t);

    // One block per transmitting party: "CALLER: <signal> <description...>", wrapped. The head is
    // reserved with placeholder characters so the first line wraps at the right place.
    struct Block {
        Party p;
        const Segment* sg;
        std::string head;
        std::vector<std::string> lines;
    };
    std::vector<Block> blocks;
    for (Party p : {Party::Caller, Party::Answer, Party::Network}) {
        const Segment* sg = activeSegment(hs, p, t);
        if (!sg && p == Party::Network) continue;
        if (!sg && p == Party::Answer && !hs.connected()) continue;  // no modem ever answers this call
        Block b{p, sg, std::string(partyTag(p)) + ": " + (sg ? sg->name : ""), {}};
        b.lines = sg ? gfx::wrap(std::string(b.head.size(), '#') + "  " + sg->info, maxChars)
                     : std::vector<std::string>{std::string(b.head.size(), '#')};
        blocks.push_back(std::move(b));
    }
    const std::vector<std::string> blurb = ph ? gfx::wrap(ph->blurb, maxChars) : std::vector<std::string>{};
    float need = lh + gap + 12 * s;
    for (const Block& b : blocks) need += float(b.lines.size()) * lh + gap;
    const bool showBlurb = need + float(blurb.size()) * lh <= h;  // drop the blurb if space is short

    float yy = y + 6 * s;
    if (ph) {
        gfx::text(x + 7 * s, yy, ph->name, rgba(ph->rgb), ts);
        yy += lh;
        if (showBlurb)
            for (const auto& l : blurb) {
                gfx::text(x + 7 * s, yy, l, kDim, ts);
                yy += lh;
            }
    }
    yy += gap;
    for (const Block& b : blocks) {
        const uint32_t pc = partyColor(b.p);
        for (size_t i = 0; i < b.lines.size(); ++i) {
            float xx = x + 7 * s;
            std::string body = b.lines[i];
            if (i == 0) {
                const std::string tag = std::string(partyTag(b.p)) + ": ";
                xx = gfx::text(xx, yy, tag, pc, ts);
                if (b.sg) {
                    xx = gfx::text(xx, yy, b.sg->name, rgba(0xFFFFFF), ts);
                } else {
                    const char* idle = hs.connected() && t >= hs.connectTime ? "sending data"
                                       : hs.hangupTime >= 0 && t >= hs.hangupTime ? "on-hook"
                                                                                  : "listening";
                    gfx::text(xx, yy, idle, kFaint, ts);
                }
                body = body.substr(std::min(body.size(), b.head.size()));
            }
            gfx::text(xx, yy, body, gfx::withAlpha(pc, 0.8f), ts);
            yy += lh;
        }
        yy += gap;
    }
    noScissor();
}

// ---- Modem log ------------------------------------------------------------------------------------
void drawLog(const App& app, int fbH, float x, float y, float w, float h, double t, float ts) {
    const float s = app.ui;
    panel(x, y, w, h, s);
    scissor(fbH, x, y, w, h);
    gfx::text(x + 7 * s, y + 6 * s, "MODEM LOG", kDim, ts);
    const float lh = 10 * ts, cw = 6 * ts;
    constexpr size_t kHead = 13;  // "SS.ss TAG    "
    const size_t maxChars = size_t(std::max(float(kHead + 8), (w - 14 * s) / cw));

    struct L {
        std::string text;
        uint32_t c;
        bool newest, continuation;
    };
    std::vector<L> lines;
    size_t lastIdx = 0;
    for (size_t i = 0; i < app.hs.log.size(); ++i)
        if (app.hs.log[i].t <= t) lastIdx = i + 1;
    for (size_t i = 0; i < lastIdx; ++i) {
        const LogLine& e = app.hs.log[i];
        char head[32];
        std::snprintf(head, sizeof head, "%05.2f %-6s ", e.t, partyTag(e.who));
        const auto wrapped = gfx::wrap(e.text, maxChars - kHead);
        for (size_t k = 0; k < wrapped.size(); ++k)
            lines.push_back({(k == 0 ? std::string(head) : std::string(kHead, ' ')) + wrapped[k], partyColor(e.who),
                             i + 1 == lastIdx, k > 0});
    }
    const int fit = int((h - 12 * ts - 6 * s) / lh);
    size_t start = lines.size() > size_t(fit) ? lines.size() - size_t(fit) : 0;
    while (start < lines.size() && lines[start].continuation) ++start;  // never show a headless tail
    float yy = y + 6 * s + 12 * ts;
    for (size_t i = start; i < lines.size(); ++i) {
        const float age = float(lines.size() - 1 - i) / float(std::max(1, fit));
        uint32_t c = lines[i].newest ? rgba(0xFFFFFF) : gfx::withAlpha(lines[i].c, 0.95f - 0.5f * age);
        if (lines[i].newest) gfx::rect(x + 2 * s, yy - 1.5f * s, w - 4 * s, lh, rgba(0xFFFFFF, 18));
        gfx::text(x + 7 * s, yy, lines[i].text, c, ts);
        yy += lh;
    }
    noScissor();
}

void drawFrame(App& app, int W, int H, double t) {
    const Handshake& hs = app.hs;
    const float s = app.ui, ts = 2 * s, pad = 12 * s;
    const double D = hs.duration();
    t = std::clamp(t, 0.0, D);

    glViewport(0, 0, W, H);
    glClearColor(float((kBg >> 24) & 255) / 255.f, float((kBg >> 16) & 255) / 255.f, float((kBg >> 8) & 255) / 255.f, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glOrtho(0, W, H, 0, -1, 1);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    // ---- Header
    const float headH = 8 * 3 * s + 2 * pad - 4 * s;
    gfx::rect(0, 0, float(W), headH, kPanel);
    gfx::rect(0, headH - s, float(W), s, kBorder);
    const float hx = gfx::text(pad, pad - 2 * s, "56K DIAL-UP HANDSHAKE", kText, 3 * s);
    const std::string subtitle = hs.connected() ? "ITU-T V.8 / V.34 / V.90  -  caller dials an ISP"
                                                : "caller dials an ISP  -  " + hs.result;

    const bool paused = app.player ? app.player->paused() : true;
    const bool ended = app.player && app.player->finished() && t >= D - 0.05;
    // "CONNECTED", "BUSY" or "NO ANSWER": the result code without its parameters.
    const std::string outcome = hs.connected() ? "CONNECTED" : hs.result;
    std::string status = app.snapshot ? "SNAPSHOT" : ended ? outcome + " - END" : paused ? "PAUSED" : "PLAYING";
    char clock[64];
    std::snprintf(clock, sizeof clock, "%05.2f / %05.2f s", t, D);
    const float cwid = gfx::textWidth(clock, ts), swid = gfx::textWidth(status, ts);
    const float cy = pad + 6 * s;
    gfx::text(float(W) - pad - cwid, cy, clock, kText, ts);
    const float sx = float(W) - pad - cwid - 24 * s - swid;
    gfx::text(sx, cy, status, paused || ended ? kAnswer : kAccent, ts);
    if (hx + 14 * s + gfx::textWidth(subtitle, ts) < sx - 120 * s) gfx::text(hx + 14 * s, cy, subtitle, kDim, ts);
    // play / pause glyph
    const float gx = sx - 18 * s, gy = cy;
    if (paused || ended) {
        gfx::rect(gx, gy, 4 * s, 14 * s, kAnswer);
        gfx::rect(gx + 7 * s, gy, 4 * s, 14 * s, kAnswer);
    } else {
        gfx::setColor(kAccent);
        glBegin(GL_TRIANGLES);
        glVertex2f(gx, gy);
        glVertex2f(gx + 12 * s, gy + 7 * s);
        glVertex2f(gx, gy + 14 * s);
        glEnd();
    }
    if (app.player) {
        std::string flags = app.player->looping() ? "LOOP" : "";
        if (app.player->muted()) flags += flags.empty() ? "MUTED" : "  MUTED";
        if (!flags.empty()) gfx::text(sx - 18 * s - gfx::textWidth(flags, ts) - 20 * s, cy, flags, kAnswer, ts);
    }

    // ---- Layout
    const float axisW = gfx::textWidth("CALLER", ts) + 14 * s;
    const float x0 = pad + axisW, x1 = float(W) - pad;
    const float footH = 10 * ts + 2 * s;
    float y = headH + pad;

    // Live spectrogram
    gfx::text(x0, y, "LIVE SPECTROGRAM", kText, ts);
    const std::string liveSub = fmt("  last %.0f s, 0-4000 Hz, newest at right", app.liveSpan);
    const float liveSubEnd = x0 + gfx::textWidth("LIVE SPECTROGRAM" + liveSub, ts);
    {
        float lx = x1;
        for (auto [p, name] : {std::pair{Party::Network, "LINE"}, std::pair{Party::Answer, "ISP"},
                               std::pair{Party::Caller, "CALLER"}}) {
            lx -= gfx::textWidth(name, ts);
            gfx::text(lx, y, name, partyColor(p), ts);
            lx -= 6 * ts;
            gfx::rect(lx, y + 1 * s, 4 * ts, 4 * ts, partyColor(p));
            lx -= 4 * ts;
        }
        // The subtitle gives way to the legend in a narrow window.
        if (liveSubEnd < lx) gfx::text(x0 + gfx::textWidth("LIVE SPECTROGRAM", ts), y, liveSub, kDim, ts);
    }
    y += 11 * ts;
    // Everything below the live view has a fixed height except the bottom panels, which get
    // about 14 lines of text; the live spectrogram takes what is left.
    const float overviewH = 11 * ts + 3 * s + 36 * ts + 3 * s + 3 * (10 * ts + 2 * s) + 10 * ts;
    const float belowLive = 9 * ts + pad + 11 * ts + overviewH + pad * 0.5f + footH + pad * 0.5f;
    const float bottomWanted = std::min(14.5f * 10 * ts, 0.5f * (float(H) - y - belowLive));
    const float liveH = std::clamp(float(H) - y - belowLive - bottomWanted, 120 * s, float(H) * 0.42f);
    drawLive(app, H, x0, y, x1, y + liveH, t, ts);
    y += liveH + 9 * ts + pad;

    // Overview
    gfx::text(x0, y, "WHOLE CALL", kText, ts);
    gfx::text(x0 + gfx::textWidth("WHOLE CALL", ts), y, "  click or drag to seek; box = live window", kDim, ts);
    y += 11 * ts;
    drawOverview(app, x0, y, x1, t, ts);
    y = app.ovY1 + 10 * ts + pad * 0.5f;

    // Bottom panels
    const float by = y, bh = float(H) - footH - pad * 0.5f - by;
    const float fullW = float(W) - 2 * pad;
    const float c1 = std::round(fullW * 0.21f), c2 = std::round(fullW * 0.41f);
    const float gap = 8 * s;
    drawScope(app, pad, by, c1, bh * 0.42f, t, ts);
    drawSpectrum(app, pad, by + bh * 0.42f + gap, c1, bh * 0.58f - gap, t, ts);
    drawNow(app, H, pad + c1 + gap, by, c2 - gap, bh, t, ts);
    drawLog(app, H, pad + c1 + c2 + gap, by, fullW - c1 - c2 - gap, bh, t, ts);

    // ---- Footer
    const float fy = float(H) - footH + 2 * s;
    float keysRoom = float(W) - 2 * pad;
    if (app.player) {
        const std::string a = "audio: " + app.player->backendName() +
                              fmt(", vol %.0f%%", std::round(app.player->volume() * 100.0f));
        gfx::text(float(W) - pad - gfx::textWidth(a, ts), fy, a, kFaint, ts);
        keysRoom -= gfx::textWidth(a, ts) + 4 * ts;
    }
    // The longest key summary that fits beside the audio status.
    for (const char* keys : {"SPACE pause  R restart  L loop  LEFT/RIGHT seek  UP/DOWN zoom  M mute  -/+ volume  ESC quit",
                             "SPACE pause  R restart  L loop  ARROWS seek/zoom  M mute  -/+ vol  ESC quit",
                             "SPACE  R  L loop  ARROWS  M mute  -/+ vol  ESC", "SPACE R L ARROWS M -/+ ESC"})
        if (gfx::textWidth(keys, ts) <= keysRoom) {
            gfx::text(pad, fy, keys, kFaint, ts);
            break;
        }
}

// ---------------------------------------------------------------------------------------------
// Input
// ---------------------------------------------------------------------------------------------

// Seeks; if playback had already reached the end, it starts playing again from the new spot.
void seekFrom(AudioPlayer& p, double t) {
    const bool wasFinished = p.finished();
    p.seek(t);
    if (wasFinished) p.setPaused(false);
}

void onKey(GLFWwindow* win, int key, int, int action, int) {
    if (action != GLFW_PRESS && action != GLFW_REPEAT) return;
    auto* app = static_cast<App*>(glfwGetWindowUserPointer(win));
    AudioPlayer& p = *app->player;
    const double pos = p.position();
    switch (key) {
        case GLFW_KEY_ESCAPE:
        case GLFW_KEY_Q: glfwSetWindowShouldClose(win, GLFW_TRUE); break;
        case GLFW_KEY_SPACE:
            if (p.finished()) {
                p.seek(0);
                p.setPaused(false);
            } else {
                p.setPaused(!p.paused());
            }
            break;
        case GLFW_KEY_R:
            p.seek(0);
            p.setPaused(false);
            break;
        case GLFW_KEY_LEFT: seekFrom(p, std::max(0.0, pos - 2.0)); break;
        case GLFW_KEY_RIGHT:
            if (!p.finished()) p.seek(pos + 2.0);  // at the end there is nowhere to go
            break;
        case GLFW_KEY_UP: app->liveSpan = std::max(2.0, app->liveSpan / 1.25); break;
        case GLFW_KEY_DOWN: app->liveSpan = std::min(20.0, app->liveSpan * 1.25); break;
        case GLFW_KEY_M: p.setMuted(!p.muted()); break;
        case GLFW_KEY_L: p.setLooping(!p.looping()); break;
        case GLFW_KEY_MINUS:
        case GLFW_KEY_KP_SUBTRACT: p.setVolume(std::round(p.volume() * 10.0f - 1.0f) / 10.0f); break;
        case GLFW_KEY_EQUAL:  // the key that carries '+' on a US layout
        case GLFW_KEY_KP_ADD:
            p.setVolume(std::round(p.volume() * 10.0f + 1.0f) / 10.0f);
            p.setMuted(false);
            break;
        default: break;
    }
}

bool cursorTime(GLFWwindow* win, const App& app, double& out, bool requireInside) {
    double cx, cy;
    int ww, wh, fw, fh;
    glfwGetCursorPos(win, &cx, &cy);
    glfwGetWindowSize(win, &ww, &wh);
    glfwGetFramebufferSize(win, &fw, &fh);
    const double fx = cx * fw / std::max(1, ww), fy = cy * fh / std::max(1, wh);
    if (requireInside && (fx < app.ovX0 || fx > app.ovX1 || fy < app.ovY0 || fy > app.ovY1)) return false;
    out = std::clamp((fx - app.ovX0) / std::max(1.0f, app.ovX1 - app.ovX0), 0.0, 1.0) * app.hs.duration();
    return true;
}

void onMouse(GLFWwindow* win, int button, int action, int) {
    auto* app = static_cast<App*>(glfwGetWindowUserPointer(win));
    if (button != GLFW_MOUSE_BUTTON_LEFT) return;
    if (action == GLFW_PRESS) {
        double t;
        if (cursorTime(win, *app, t, true)) {
            app->dragging = true;
            app->dragT = t;
            seekFrom(*app->player, t);
        }
    } else if (action == GLFW_RELEASE) {
        app->dragging = false;
    }
}

// ---------------------------------------------------------------------------------------------
// Command line
// ---------------------------------------------------------------------------------------------
// The layout needs about this much room (in units of the UI scale) before panels start to collide.
constexpr int kMinWidth = 960, kMinHeight = 600;

struct Options {
    std::string number = "5550199";
    std::string wav;
    bool mute = false, loop = false, speakerOn = false, noAudio = false, noGui = false;
    int volume = 100;  // percent
    Scenario scenario = Scenario::Connect;
    double snapAt = -1;
    std::string snapFile;
    int width = 0, height = 0;
};

void usage(const char* argv0) {
    std::printf(
        "Usage: %s [options]\n"
        "Synthesises, plays and visualises a 56K (V.90) dial-up modem handshake.\n\n"
        "  -n, --number DIGITS     number to dial (0-9 * # A-D; ',' pauses 2 s). Default 5550199\n"
        "      --scenario NAME     how the call ends: connect (default), busy or no-answer\n"
        "  -w, --wav FILE          also write the speaker audio to a 16-bit WAV file\n"
        "  -s, --speaker-on        keep the speaker on after CONNECT (ATM2), so the data on the\n"
        "                          line is heard, and written by --wav, as well\n"
        "  -m, --mute              start with the sound muted\n"
        "  -v, --volume PERCENT    playback volume, 0-100. Default 100\n"
        "  -l, --loop              start over when the call ends, until you quit\n"
        "      --no-audio          do not open an audio device (visuals only)\n"
        "      --no-gui            exit after synthesis (use with --wav)\n"
        "      --size WxH          window size in pixels\n"
        "      --snapshot SEC FILE render the screen at SEC seconds to a PNG and exit\n"
        "  -h, --help              show this help\n\n"
        "Audio: CoreAudio on macOS, WinMM on Windows, PulseAudio or ALSA on Linux. Set\n"
        "       MODEM56K_AUDIO to coreaudio, winmm, pulse or alsa to force one.\n\n"
        "Keys: SPACE pause/resume, R restart, L loop, LEFT/RIGHT seek 2 s, UP/DOWN zoom the live\n"
        "      view, M mute, -/+ volume, ESC quit. Click or drag on the whole-call timeline to seek.\n",
        argv0);
}

// Returns -1 to carry on, otherwise the process exit code.
int parseArgs(int argc, char** argv, Options& o) {
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto value = [&]() -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "%s needs a value (try --help)\n", a.c_str());
                return nullptr;
            }
            return argv[++i];
        };
        if (a == "-h" || a == "--help") {
            usage(argv[0]);
            return 0;
        } else if (a == "-n" || a == "--number") {
            const char* v = value();
            if (!v) return 2;
            o.number = v;
        } else if (a == "-w" || a == "--wav") {
            const char* v = value();
            if (!v) return 2;
            o.wav = v;
        } else if (a == "-m" || a == "--mute") {
            o.mute = true;
        } else if (a == "--scenario") {
            const char* v = value();
            if (!v) return 2;
            const std::string name = v;
            if (name == "connect") {
                o.scenario = Scenario::Connect;
            } else if (name == "busy") {
                o.scenario = Scenario::Busy;
            } else if (name == "no-answer") {
                o.scenario = Scenario::NoAnswer;
            } else {
                std::fprintf(stderr, "--scenario expects connect, busy or no-answer\n");
                return 2;
            }
        } else if (a == "-s" || a == "--speaker-on") {
            o.speakerOn = true;
        } else if (a == "-l" || a == "--loop") {
            o.loop = true;
        } else if (a == "-v" || a == "--volume") {
            const char* v = value();
            if (!v) return 2;
            char* end = nullptr;
            const long pct = std::strtol(v, &end, 10);
            if (end == v || *end || pct < 0 || pct > 100) {
                std::fprintf(stderr, "--volume expects a whole number from 0 to 100\n");
                return 2;
            }
            o.volume = int(pct);
        } else if (a == "--no-audio") {
            o.noAudio = true;
        } else if (a == "--no-gui") {
            o.noGui = true;
        } else if (a == "--size") {
            const char* v = value();
            if (!v) return 2;
            if (std::sscanf(v, "%dx%d", &o.width, &o.height) != 2 || o.width < kMinWidth ||
                o.height < kMinHeight) {
                std::fprintf(stderr, "--size expects WxH, at least %dx%d\n", kMinWidth, kMinHeight);
                return 2;
            }
        } else if (a == "--snapshot") {
            const char* sec = value();
            const char* file = sec ? value() : nullptr;
            if (!file) return 2;
            char* end = nullptr;
            o.snapAt = std::strtod(sec, &end);
            if (end == sec || *end || !(o.snapAt >= 0)) {
                std::fprintf(stderr, "--snapshot expects a time in seconds (0 or more) and a file name\n");
                return 2;
            }
            o.snapFile = file;
        } else {
            std::fprintf(stderr, "Unknown option: %s (try --help)\n", a.c_str());
            return 2;
        }
    }
    return -1;
}

// HiDPI multiplier for the monitor the window is on (2 on a Retina display).
float uiScale(GLFWwindow* win) {
    int fw, fh, ww, wh;
    float xs = 1, ys = 1;
    glfwGetFramebufferSize(win, &fw, &fh);
    glfwGetWindowSize(win, &ww, &wh);
    glfwGetWindowContentScale(win, &xs, &ys);
    return std::max(1.0f, std::round(std::max(xs, float(fw) / float(std::max(1, ww)))));
}

// Draws and presents a frame. Unless `force` is set, the frame is skipped when it would be
// identical to the one already on screen, which is the common case while paused.
void renderWindow(GLFWwindow* win, App& app, bool force) {
    int fw, fh;
    glfwGetFramebufferSize(win, &fw, &fh);
    if (fw <= 0 || fh <= 0) return;
    app.ui = uiScale(win);  // re-read every frame: the window may move between monitors
    const double t = app.player ? app.player->position() : 0.0;
    if (app.player) {
        const AudioPlayer& p = *app.player;
        char key[192];
        std::snprintf(key, sizeof key, "%d %d %.2f %.6f %.3f %.2f %d%d%d%d %s", fw, fh, double(app.ui), t, app.liveSpan,
                      double(p.volume()), p.paused(), p.finished(), p.muted(), p.looping(), p.backendName().c_str());
        if (!force && app.lastFrame == key) return;
        app.lastFrame = key;
    }
    drawFrame(app, fw, fh, t);
    glfwSwapBuffers(win);
}

}  // namespace

int main(int argc, char** argv) {
#ifndef _WIN32
    std::setvbuf(stdout, nullptr, _IOLBF, 0);  // show progress even when piped
#endif
    Options opt;
    if (const int rc = parseArgs(argc, argv, opt); rc >= 0) return rc;

    const std::string dial = dialString(opt.number);
    if (dial.find_first_not_of(',') == std::string::npos) {
        std::fprintf(stderr, "The number must contain at least one DTMF digit (0-9 * # A-D).\n");
        return 2;
    }

    App app;
    CallOptions call;
    call.speakerAlwaysOn = opt.speakerOn;
    call.scenario = opt.scenario;
    app.hs = synthesizeHandshake(opt.number, call);
    std::printf("%s: synthesised a %.1f s call (%s at %.1f s).\n", app.hs.log.front().text.c_str(),
                app.hs.duration(), app.hs.connected() ? "CONNECT" : app.hs.result.c_str(), app.hs.resultTime);
    if (!opt.wav.empty()) {
        if (!writeWav(opt.wav, app.hs.speaker, app.hs.sampleRate)) {
            std::fprintf(stderr, "Could not write %s\n", opt.wav.c_str());
            return 1;
        }
        std::printf("Wrote %s\n", opt.wav.c_str());
    }
    if (opt.noGui) return 0;

    glfwSetErrorCallback([](int code, const char* msg) { std::fprintf(stderr, "GLFW error %d: %s\n", code, msg); });
    if (!glfwInit()) {
        std::fprintf(stderr, "Could not open a window (no display?). Use --wav FILE --no-gui to export audio only.\n");
        return 1;
    }
    app.snapshot = opt.snapAt >= 0;
    glfwWindowHint(GLFW_SAMPLES, 4);
    if (app.snapshot) glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
    int ww = opt.width ? opt.width : 1600, wh = opt.height ? opt.height : 960;
    if (!opt.width) {
        if (const GLFWvidmode* vm = glfwGetVideoMode(glfwGetPrimaryMonitor())) {
            ww = std::min(ww, int(vm->width * 0.94));
            wh = std::min(wh, int(vm->height * 0.90));
        }
    }
    GLFWwindow* win = glfwCreateWindow(ww, wh, "56K Modem Handshake (V.90)", nullptr, nullptr);
    if (!win) {
        glfwTerminate();
        return 1;
    }
    glfwMakeContextCurrent(win);
    glfwSwapInterval(1);
    gfx::init();
    app.spec.build(app.hs.line, app.hs.sampleRate);

    app.ui = uiScale(win);
    {
        // Size limits are in screen coordinates, which are not pixels on every platform.
        int fw, fh, sw, sh;
        glfwGetFramebufferSize(win, &fw, &fh);
        glfwGetWindowSize(win, &sw, &sh);
        const float toScreen = app.ui * float(std::max(1, sw)) / float(std::max(1, fw));
        glfwSetWindowSizeLimits(win, int(kMinWidth * toScreen), int(kMinHeight * toScreen), GLFW_DONT_CARE,
                                GLFW_DONT_CARE);
    }

    if (app.snapshot) {
        int fw, fh;
        glfwGetFramebufferSize(win, &fw, &fh);
        drawFrame(app, fw, fh, opt.snapAt);
        glFinish();
        std::vector<uint8_t> px(size_t(fw) * fh * 3), flipped(px.size());
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadBuffer(GL_BACK);
        glReadPixels(0, 0, fw, fh, GL_RGB, GL_UNSIGNED_BYTE, px.data());
        for (int yy = 0; yy < fh; ++yy)
            std::memcpy(&flipped[size_t(yy) * fw * 3], &px[size_t(fh - 1 - yy) * fw * 3], size_t(fw) * 3);
        const bool ok = gfx::writePng(opt.snapFile, fw, fh, flipped);
        std::printf(ok ? "Wrote %s (%dx%d)\n" : "Could not write %s\n", opt.snapFile.c_str(), fw, fh);
        glfwDestroyWindow(win);
        glfwTerminate();
        return ok ? 0 : 1;
    }

    app.player = std::make_unique<AudioPlayer>(app.hs.speaker, app.hs.sampleRate);
    app.player->setMuted(opt.mute);
    app.player->setVolume(float(opt.volume) / 100.0f);
    app.player->setLooping(opt.loop);
    app.player->start(!opt.noAudio);
    std::printf("Audio: %s. SPACE pause, R restart, L loop, arrows seek/zoom, M mute, -/+ volume, ESC quit.\n",
                app.player->backendName().c_str());

    glfwSetWindowUserPointer(win, &app);
    glfwSetKeyCallback(win, onKey);
    glfwSetMouseButtonCallback(win, onMouse);
    // macOS (and some Linux window managers) block the event loop while the window is being
    // resized; redraw from the refresh callback so the picture keeps up.
    glfwSetWindowRefreshCallback(win, [](GLFWwindow* w) {
        renderWindow(w, *static_cast<App*>(glfwGetWindowUserPointer(w)), true);
    });

    while (!glfwWindowShouldClose(win)) {
        // Nothing moves while paused, so sleep until there is input instead of redrawing at the
        // display rate. The short timeout lets the playhead settle after a pause or seek.
        if (app.player->paused() && !app.dragging)
            glfwWaitEventsTimeout(0.1);
        else
            glfwPollEvents();
        const double frameStart = glfwGetTime();
        if (app.dragging) {
            double t;
            if (cursorTime(win, app, t, false) && std::abs(t - app.dragT) > 0.01) {
                app.dragT = t;
                app.player->seek(t);
            }
        }
        renderWindow(win, app, false);
        // Vsync normally paces this loop, but it is not honoured when the window is hidden,
        // minimised or (on macOS) fully covered. Cap the rate ourselves so we never spin a core.
        const double dt = glfwGetTime() - frameStart;
        if (dt < 0.004) std::this_thread::sleep_for(std::chrono::duration<double>(0.008 - dt));
    }

    app.player->stop();
    glfwDestroyWindow(win);
    glfwTerminate();
    return 0;
}
