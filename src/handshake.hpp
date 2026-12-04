// Synthesis of a V.90 ("56K") dial-up connection, from off-hook to data mode.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

enum class Party { Network, Caller, Answer };

// One signal sent by one party, e.g. "ANSam" from the ISP's modem.
struct Segment {
    double t0 = 0, t1 = 0;
    Party who = Party::Network;
    std::string name;  // short label drawn on the spectrogram / timeline
    std::string info;  // one or two sentences describing the signal
    float labelHz = 0; // where to anchor the label on the spectrogram (0 = no label)
};

// A stage of the handshake, e.g. "V.8 NEGOTIATION".
struct Phase {
    double t0 = 0, t1 = 0;
    std::string name;
    std::string blurb;
    uint32_t rgb = 0xFFFFFF;
};

// A line in the modem's event log.
struct LogLine {
    double t = 0;
    Party who = Party::Network;
    std::string text;
};

struct Handshake {
    int sampleRate = 8000;
    std::vector<float> line;     // signal on the wire, both directions, as heard at the caller
    std::vector<float> speaker;  // `line` with the modem's speaker muting (ATM1) applied
    std::vector<Segment> segments;
    std::vector<Phase> phases;
    std::vector<LogLine> log;
    double connectTime = 0;

    double duration() const { return double(line.size()) / sampleRate; }
};

// The part of `number` a modem would dial: 0-9 * # A-D (upper-cased) and ',' (a 2 s pause).
// Anything else, such as the punctuation in "555-0199", is dropped.
std::string dialString(const std::string& number);

// Builds the whole handshake, dialing dialString(number).
Handshake synthesizeHandshake(const std::string& number);

// 16-bit mono PCM WAV.
bool writeWav(const std::string& path, const std::vector<float>& samples, int rate);
