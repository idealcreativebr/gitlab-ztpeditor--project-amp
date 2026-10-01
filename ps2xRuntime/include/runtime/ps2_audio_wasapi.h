#pragma once

// Our own WASAPI output for the mixer (session 23, Windows): the lowest-latency shared-mode stream
// the default device offers - IAudioClient3 at the device's smallest engine period when its mix
// format runs at our rate (48 kHz), else an ordinary event-driven shared stream. raylib's device
// (miniaudio) asked for nothing and got 10 ms periods; a note then reached the speaker ~30 ms
// after the synth scheduled it. PS2X_AUDIO_BACKEND=raylib keeps the old path; PS2X_AUDIO_PERIOD
// (frames) asks for a larger period than the smallest.

#include <cstdint>

namespace ps2wasapi
{
    // Renders `frames` interleaved stereo int16 frames (the mixer). Called on the output thread.
    using RenderFn = void (*)(void *out, unsigned int frames);

    // Opens the default render device and starts the output thread. False when WASAPI is not
    // available (the caller then uses raylib's device).
    bool start(uint32_t sampleRate, RenderFn render);
    void stop();
    bool running();
    void setVolume(float volume); // linear gain after the mixer (the F2 volume)
    // Session 28: open the device in EXCLUSIVE mode at its smallest period (~3 ms on most devices,
    // where shared mode may only offer 10 ms): the lowest latency, but other programs go silent and
    // Windows' volume slider may not apply. Falls back to shared if the device refuses. Any thread;
    // the output thread re-opens the device when it changes.
    void setExclusive(bool exclusive);
    // The stream is open in exclusive (pushed) mode now - cheap, for the output thread's callers.
    bool exclusiveActive();
    // Session 28: hold all sound back this much more (audio/video sync: the picture takes longer to
    // reach the screen than the sound the speaker). Glides there - the output played 0.2% slower or
    // faster until it arrives - so nothing clicks; at most 300 ms. Any thread.
    void setExtraDelayMs(double ms);
    double extraDelayMs(); // where the hold-back is now

    struct Status
    {
        bool lowLatency = false;      // IAudioClient3 at a small engine period
        bool exclusive = false;       // exclusive mode (session 28)
        uint32_t periodFrames = 0;    // engine period
        uint32_t queuedFrames = 0;    // what we keep written ahead of the engine
        double streamLatencyMs = 0.0; // the engine + device (IAudioClient::GetStreamLatency)
        uint32_t deviceRate = 0;
        uint32_t deviceChannels = 0;
        uint32_t underruns = 0;
        char device[128] = "";
    };
    Status status();

    // PS2X_LATENCY_AUDIO_PROBE=1 (diagnostic, session 23): capture the default render device's
    // own mix (WASAPI loopback) and report, on the steady_clock timeline, each moment the mixer's
    // probe burst (8 samples alternating +-half scale: a 24 kHz blip) passed through the engine.
    // Works whichever path renders (ours or raylib's).
    using ProbeHeardFn = void (*)(int64_t engineNs);
    bool startLoopbackProbe(ProbeHeardFn heard);
    void stopLoopbackProbe();
    // From the moment a sample is scheduled on the mixer's clock (framesNow) to the speaker:
    // measured with the device's clock (IAudioClock) once enough blocks have played (session 29),
    // before that the model below. 0 when not running.
    double outputPathLatencyMs();
    // The model: one mixer block, our queue, and the stream latency.
    double modelPathLatencyMs();
}
