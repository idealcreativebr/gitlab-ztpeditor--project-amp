#pragma once

// PS2X_LATENCY_STATS=1 (session 23): where the time goes between a button press and the picture /
// the sound, measured on one clock (steady_clock = QPC on Windows). Every 2 s a `[latency]` line:
//   pad    - when the game reads the pad (ms after its VBlank), how old the host sample it gets is,
//            and how often the host samples the controller
//   video  - from the guest VBlank that shows a frame to our present, and to the display refresh
//            that starts scanning it out (the compositor's vblank clock)
//   audio  - the output path's buffering (see PS2AudioMixer)
// Nothing here changes timing; every call is a no-op unless the variable is set.

#include <cstdint>

namespace latency
{
    bool on();
    int64_t nowNs();

    void vblank(uint64_t tick);  // EE thread: guest VBlankStart delivered (tick = the new vsync tick)
    void dispfbWrite();          // the game wrote DISPFB1/2 - its flip
    // Always recorded (cheap): the steady_clock ns of guest VBlank `tick` (0 if no longer known), and
    // how many flips (first DISPFB write after a VBlank) there have been.
    int64_t vblankTimeNs(uint64_t tick);
    uint64_t flipCount();
    // The vsync tick of the most recent flip (the tick current when DISPFB was first written).
    uint64_t lastFlipTick();
    int64_t lastFlipNs();
    void padPoll();              // the host sampled the controller
    void padRead();              // the game called scePadRead
    // Main thread: the frame of guest tick `tick` was handed to SwapBuffers between the two times.
    void present(uint64_t tick, int64_t swapBeginNs, int64_t swapEndNs);
    // Audio: frames queued between our mixer and the speaker (device buffer + engine), in ms.
    void audioOutput(double bufferedMs, double enginePeriodMs, const char *path);
    // A MIDI event reached the synth with `delayMs` of look-ahead (its offset from the batch).
    void midiEvent(uint8_t status, uint8_t data1, uint8_t data2, uint32_t delayMs);
    // PS2X_LATENCY_AUDIO_PROBE=1: once a second, a 24 kHz blip scheduled on the mixer's clock
    // (framesNow, like a note with no look-ahead), timed until the engine outputs it (loopback).
    void audioProbeTick(); // main thread, every host frame
    // Main thread: timestamps of the present path's stages for the frame of `tick` (0..kStages-1),
    // then stagesDone(tick) adds them, relative to that tick's VBlank, to the window.
    constexpr int kStages = 6; // flip seen, pre-upload, uploaded, drawn, fence waited, swapped
    void stage(int index);
    void stagesDone(uint64_t tick);
    void report(); // main thread, every host frame; prints every 2 s
    // Main thread: a diagnostic line written after the swap instead of on the present path (a log
    // write there now and then took ~10 ms - once per stats window, the whole frame's margin).
    void deferPrint(const char *format, ...);
    void flushDeferred();
}
