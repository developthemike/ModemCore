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
    std::vector<float> speaker;  // `line` as the modem's speaker plays it (muted at CONNECT unless ATM2)
    std::vector<Segment> segments;
    std::vector<Phase> phases;
    std::vector<LogLine> log;
    std::string result;       // the modem's result code: "CONNECT ...", "BUSY" or "NO ANSWER"
    double resultTime = 0;    // when the result code is reported
    double connectTime = -1;  // when data mode starts; negative if the call never connects
    double hangupTime = -1;   // when the caller goes back on-hook; negative if it stays connected

    bool connected() const { return connectTime >= 0; }

    double duration() const { return double(line.size()) / sampleRate; }
};

// The part of `number` a modem would dial: 0-9 * # A-D (upper-cased) and ',' (a 2 s pause).
// Anything else, such as the punctuation in "555-0199", is dropped.
std::string dialString(const std::string& number);

// How the call turns out.
enum class Scenario {
    Connect,   // the ISP answers and the modems train up to data mode
    Busy,      // the ISP's line is engaged: busy tone, then BUSY
    NoAnswer,  // nobody picks up: ringback until the S7 timer expires, then NO ANSWER
};

struct CallOptions {
    Scenario scenario = Scenario::Connect;
    // The modem's speaker setting. false is the usual ATM1: the speaker goes quiet at CONNECT.
    // true is ATM2: it stays on, so the data-mode hiss on the line is audible too.
    bool speakerAlwaysOn = false;
};

// Builds the whole handshake, dialing dialString(number).
Handshake synthesizeHandshake(const std::string& number, const CallOptions& options = {});

// 16-bit mono PCM WAV.
bool writeWav(const std::string& path, const std::vector<float>& samples, int rate);
