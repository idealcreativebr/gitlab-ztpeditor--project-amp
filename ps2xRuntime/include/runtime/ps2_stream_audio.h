#pragma once

#include <cstdint>
#include <mutex>
#include <vector>

// Playback for Amplitude's `.str` streams - the tutorial narration and the songs' `metaclip`
// previews. These do NOT go through the Harmonix synth: the EE hands them to SOFTFX_S.IRX with
// command 'i', and a zero-length 'i' means end of stream (AMPLITUDE_RECOMP.md 4 #118, #119).
//
// The payload is **16-bit little-endian PCM, STEREO, 48000 Hz, BLOCK-interleaved: 256 left
// samples then 256 right samples per 1024-byte unit** (session 16, AMPLITUDE_RECOMP.md 4 #146).
// Not ADPCM (#119 settled that), but also NOT the "mono 22050" #119/#120 concluded: each unit's
// two halves correlate 0.9999999999 in the narration (the voice is in both channels) and 0.54 in
// a song preview; left runs on into the next unit's left, never into its own right; and
// SOFTFX_S.IRX's consumer (`sub_1F4C`) takes exactly 1024 bytes per SPU2 interrupt, 512 to each
// channel, at the SPU2's 48 kHz. Read at 48 kHz the narrator's F0 is 135-142 Hz; read as mono
// 22050 it was 62-65 Hz - the "evil demon" the user heard, with a click every 256 samples.
class PS2StreamAudio
{
public:
    // One chunk of stream PCM, exactly as the guest submitted it. `bytes == 0` is the guest's
    // end-of-stream marker and flushes the schedule.
    void push(const uint8_t *pcm, uint32_t bytes);
    void endOfStream();

    // softFX control (4 #151). Stopping - 'g', or a mode other than 1 - cuts everything already
    // handed to the mixer: the module stops consuming its ring, so nothing queued is heard.
    void setRunning(bool running);
    void setMode(uint32_t mode);
    // (Its level, softFX 'o', is core 0's BVOL register: PS2AudioMixer::setCoreVolume.)

    // Diagnostics for PS2X_AUDIO_STATS / the census line.
    struct Stats
    {
        uint64_t chunks = 0;
        uint64_t bytes = 0;
        uint64_t streams = 0;
        uint64_t dropped = 0;   // chunks the mixer refused (its command ring was full)
        uint32_t ringUsed = 0;
    };
    Stats stats() const;

    uint32_t inputRate() const { return m_inputRate; }
    void setInputRate(uint32_t rate) { m_inputRate = rate; }

private:
    // The mixer plays from caller-owned memory, so the samples must outlive the voice. A ring
    // big enough to hold far more than is ever in flight is what makes that safe without an
    // arena that grows for ever: 8M int16 = 4M stereo frames, about 87 seconds at 48 kHz, and the
    // guest is credit-throttled to real time (60 KB ahead at most), so a chunk is always played
    // long before the write cursor laps it. Stored frame-interleaved (L R L R), as the mixer wants.
    static constexpr size_t kRingSamples = 8u * 1024u * 1024u;
    static constexpr uint32_t kUnitBytes = 1024u;   // 256 L + 256 R samples

    mutable std::mutex m_mutex;
    std::vector<int16_t> m_ring;
    size_t m_write = 0;
    uint32_t m_inputRate = 48000u;
    // A submission that ends mid-unit: its tail waits here for the rest of the unit.
    uint8_t m_partial[kUnitBytes] = {};
    uint32_t m_partialBytes = 0;

    // softFX state: playing needs processing started ('f') AND mode 1. Voices handed to the mixer
    // are remembered so a stop can cut them.
    bool m_running = true;   // until the game says otherwise - it may never send 'f'
    uint32_t m_mode = 1u;
    std::vector<int32_t> m_voices;
    void cutLocked();

    // Absolute position on the mixer's own output clock for the next chunk, kept as an exact
    // input-frame count scaled on use. Accumulating rounded per-chunk output lengths would drift
    // and click at every boundary, because 22050 -> 48000 is not an integer ratio.
    bool m_playing = false;
    uint64_t m_baseFrame = 0;
    uint64_t m_inputFrames = 0;

    Stats m_stats;
};

PS2StreamAudio &ps2StreamAudio();
