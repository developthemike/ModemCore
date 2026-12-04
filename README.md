# modem56k: the 56K dial-up handshake, heard and seen

A C++ program that synthesises a complete V.90 ("56K") dial-up connection, from picking up the
line to `CONNECT`. It plays the audio through your sound card and draws it as a live
spectrogram, annotated with each signal as it happens.

![modem56k 9.6 s into the call: the live spectrogram shows the answer tone, V.8 negotiation and Phase 2 line probing, above the whole-call timeline, waveform, spectrum, current-phase panel and modem log](docs/screenshot.png)

*9.6 s into the call, during V.34 Phase 2 line probing.*

> **Disclaimer:** This repository was created and developed with AI-assisted tools.

## Build

Needs a C++17 compiler, CMake, GLFW 3.3+ and OpenGL. It runs on Linux and macOS, and builds on
Windows (see below).

```sh
sudo apt install build-essential cmake libglfw3-dev libgl-dev   # Debian/Ubuntu
brew install cmake glfw                                         # macOS (with Xcode command line tools)
cmake -S . -B build
cmake --build build -j
```

On Windows, use Visual Studio's C++ tools; CMake downloads and builds GLFW itself, so nothing
else needs installing. The binary lands in `build\Release\modem56k.exe`:

```bat
cmake -S . -B build
cmake --build build --config Release
```

The Windows build and its tests run in CI, but the window and the WinMM sound output have not
yet been tried on a real Windows machine.

No audio development packages are needed. On macOS, sound goes through CoreAudio to the default
output device, and on Windows through WinMM. On Linux, PulseAudio (`libpulse-simple.so.0`, which also works with PipeWire) or
ALSA (`libasound.so.2`) is loaded at run time. If no audio backend is available, the visuals
still run in real time without sound.

## Test

```sh
ctest --test-dir build --output-on-failure
```

The tests need no window or sound card. They check the DSP helpers against known values (G.711
mu-law, FFT, filters), then synthesise a call and measure it: every DTMF key's two tones, the
answer tone's phase reversals, the L1/L2 comb and its four missing tones, and the V.8 menus,
which are demodulated back out of the audio and compared with the octets shown in the modem log.
`cmake -DMODEM56K_BUILD_GUI=OFF` builds just the library and tests, without GLFW or OpenGL.

## Run

```sh
./build/modem56k                         # dial 555-0199, play and visualise
./build/modem56k -n 1,5550142            # your own number (',' = 2 s pause)
./build/modem56k --loop --volume 40      # keep replaying, quieter
./build/modem56k --wav handshake.wav --no-gui   # export audio only
./build/modem56k --speaker-on            # ATM2: keep the speaker on after CONNECT
./build/modem56k --scenario busy         # the line is engaged: busy tone, then BUSY
./build/modem56k --scenario no-answer    # ringback until the S7 timer expires: NO ANSWER
./build/modem56k --snapshot 9.6 frame.png       # render one frame to PNG
```

| Key | Action |
|---|---|
| Space | pause / resume (replays after the end) |
| R | restart |
| L | loop: start over when the call ends |
| Left / Right | seek 2 s |
| Up / Down | zoom the live spectrogram in / out |
| M | mute |
| - / + | volume down / up |
| Mouse | click or drag on the whole-call timeline to seek |
| Esc / Q | quit |

Set `MODEM56K_AUDIO` to `coreaudio`, `winmm`, `pulse` or `alsa` to force an audio backend.

## What's on screen

- **Live spectrogram:** the last 6 s, 0 to 4 kHz, newest on the right. Each signal is labelled
  where it appears, in blue for your modem (CALLER) and orange for the ISP's modem.
- **Whole call:** the phase bar, the full spectrogram (bright for the part already played) and
  three lanes showing who transmits what and when.
- **Waveform** and **spectrum** at the playhead, with the strongest frequency.
- **Now panel:** the current phase and a short description of the signal each modem is sending.
- **Modem log:** AT command, V.8 menus in hex, round-trip delay, `CONNECT 50666/ARQ/V90/...`.

## The sequence

| Phase | What you hear | What it does |
|---|---|---|
| Dial tone | 350 + 440 Hz hum | Exchange is ready |
| Dialing | DTMF beeps | Each digit is a row tone plus a column tone |
| Ringing | 440 + 480 Hz | ISP's line rings, then answers |
| Answer tone | 2100 Hz with clicks every 450 ms | ANSam. The phase reversals disable network echo cancellers |
| V.8 | warbling (300 bit/s FSK) | CM (980/1180 Hz) offers modes, JM (1650/1850 Hz) agrees after a 75 ms pause, CJ ends it. V.90 selected |
| Phase 2 | "ding-dong" then bongs | INFO0 (600 bit/s DPSK on 1200/2400 Hz), tones A/B for round-trip delay, L1/L2 line probes (21 tones, 150 Hz apart) |
| Phase 3 | tone, hiss, buzzy stepped tones | PCM training from the ISP (Sd, TRN1d, Jd), V.34 upstream training (S, PP, TRN), DIL level sweep |
| Phase 4 | hiss | Parameter exchange (MP, CP), then E/B1 and data mode |
| Connected | silence | Speaker muted (ATM1). The spectrogram still shows the data on the line. `--speaker-on` (ATM2) lets you hear it |

Not every call got that far. `--scenario busy` plays busy tone (480 + 620 Hz, 0.5 s on, 0.5 s
off) until the modem reports `BUSY`. `--scenario no-answer` plays the ringback cadence (2 s on,
4 s off) until the modem's S7 timer runs out and it reports `NO ANSWER`. S7 is set to 20 s
there, rather than the usual 50 s, to keep the wait short.

## How accurate is it?

Signal *types*, frequencies, rates and ordering follow ITU-T V.8, V.34 Phase 2 and V.90
Phases 3 and 4:

- the DTMF, dial tone and ringback frequencies
- ANSam's 15 Hz AM and 450 ms reversals
- V.21 FSK channels
- DPSK INFO frames at 600 bit/s
- the L1/L2 tone comb with 900/1200/1800/2400 Hz omitted
- V.34 symbol sequences at 3200 baud on 1829 Hz
- mu-law PCM at 8 kHz with the V.34 scrambler polynomials

The line model applies a mu-law codec on the ISP's side, a 300 to 3400 Hz band limit and
background hiss.

It is a model, not a recording. These parts are representative rather than byte-exact:

- the menu and INFO bit contents
- the PCM training patterns and DIL script
- some V.90 Phase 3/4 sequence details and timings

The whole call runs about 16.6 s; real calls varied by modem.

## Code layout

| File | Contents |
|---|---|
| `src/handshake.cpp` | builds the call: one track per modem, signal generators, annotations, line model |
| `src/main.cpp` | window, layout, spectrogram textures, panels, input, command line |
| `src/audio_out.cpp` | playback thread; maps output latency so the playhead matches what you hear |
| `src/dsp.cpp` | FFT, biquad filters, G.711 mu-law, RNG |
| `src/gfx.cpp` | OpenGL helpers, built-in 5x7 bitmap font, PNG writer |
| `tests/` | unit and end-to-end tests, run by `ctest` |
