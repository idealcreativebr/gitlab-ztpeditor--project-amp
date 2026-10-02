#ifndef PS2_AUDIO_MIXER_H
#define PS2_AUDIO_MIXER_H

// The SPU2, as a continuous low-latency mixer.
//
// One audio stream, pulled by raylib's audio thread through a callback, rendering the SPU2 itself:
// two cores of 24 voices each, their mix switches, effect units and volumes, and core 0's
// sound-data input - so a buffer size we choose (and can report), and a single place to line the
// music up against the game's clock.
//
// Session 21 made the voice path the hardware's rather than an approximation of it:
//   * voices are the SPU2's 2 x 24, allocated at key-on by SYNTH_S.IRX's own rule (sub_30B0 /
//     sub_220C: the core with fewer voices when the zone does not name one, the first free voice,
//     otherwise the keyed-on voice of lowest channel priority, then oldest note) - a stolen voice is
//     simply keyed on again, as on the console;
//   * every value is the register the IRX writes: pitch (0x1000 = 48 kHz, stepped as the SPU2's
//     12-bit counter), VOLL/VOLR (volume/sweep format), ADSR1/ADSR2;
//   * integer arithmetic as the chip does it (PCSX2 Mixer.cpp, DuckStation's hardware-tested
//     envelope): 4-tap gaussian with each product >> 15, x envelope >> 15, x volume >> 15, the
//     per-core 16-bit clamp, core volumes MVOL / EVOL / AVOL / BVOL;
//   * commands take effect on the exact output frame they are due, not at the start of the block.
//
// Threading: the audio thread owns every voice. Other threads post commands through a single-
// producer/single-consumer ring that the callback drains; nothing in the callback allocates or
// locks (bar the pull-source mutex, taken once per chunk).

#include <atomic>
#include <mutex>
#include <cstdint>
#include <vector>

#include "runtime/ps2_spu2_reverb.h"

class PS2AudioMixer
{
public:
    static constexpr uint32_t kCoreVoices = 24u;  // per core, as the hardware (and SYNTH_S) has
    static constexpr uint32_t kInputSlots = 32u;  // core 0 sound-data chunks (.str streams) in flight
    static constexpr uint32_t kCommandRing = 8192u;
    static constexpr uint32_t kPendingCommands = 4096u;

    PS2AudioMixer();
    ~PS2AudioMixer();

    // bufferFrames is the raylib stream's block size. With a callback the device's own period is
    // what sets the latency (10 ms on the WASAPI shared path), reported once the first callback
    // has run. PS2X_AUDIO_BUFFER overrides; PS2X_AUDIO_TEST=1 plays a tone instead of the SPU2.
    bool start(uint32_t sampleRate = 48000u, uint32_t bufferFrames = 128u);
    // Session 23: our own low-latency WASAPI stream (runtime/ps2_audio_wasapi.h), started BEFORE
    // raylib's device so raylib cannot hold the engine at its 10 ms period. True when it runs;
    // start() is then a no-op. PS2X_AUDIO_BACKEND=raylib = the old path.
    bool startNative(uint32_t sampleRate = 48000u);
    bool nativeOutput() const { return m_native; }
    // PS2X_LATENCY_AUDIO_PROBE (session 23): an 8-sample 24 kHz burst on mixer frame `frame`.
    void injectProbe(uint64_t frame) { m_probeFrame.store(frame, std::memory_order_release); }
    // From a sample scheduled at framesNow() to the speaker, as far as the output path knows.
    double outputPathLatencyMs() const;
    void stop();
    bool running() const { return m_running.load(std::memory_order_acquire); }

    // Sample data must stay alive until the voice ends; the caller owns it and must keep it
    // alive for the process (the synth's sample arena is append-only for exactly this reason).
    //
    // `dueFrame` is an ABSOLUTE position on the mixer's own output clock (framesMixed()), not a
    // delay; 0 means as soon as possible. Every command lands on exactly that frame.
    struct NoteRequest
    {
        const int16_t *pcm = nullptr;
        uint32_t frames = 0;
        uint32_t pcmChannels = 1;   // 2 only for core-input chunks
        uint32_t loopStart = 0;     // frame index; `loop` false plays once
        bool loop = false;
        uint64_t dueFrame = 0;
        // The voice's SPU2 registers, as the IRX writes them.
        uint16_t pitch = 0x1000;    // SD_VP_PITCH: 0x1000 = one sample per 48 kHz frame (max 0x3FFF)
        uint16_t volLeft = 0x3FFF;  // SD_VP_VOLL/R: volume/sweep format; bit 15 clear = fixed level
        uint16_t volRight = 0x3FFF; //   (bits 0-14, signed, 0x3FFF = +1.0, 0x4000+ = inverted)
        uint16_t adsr1 = 0x000F;    // SD_VP_ADSR1: AM | AR<<8 | DR<<4 | SL
        uint16_t adsr2 = 0x0000;    // SD_VP_ADSR2: SM | SD | SR<<6 | RM | RR
        // Routing. `core` -1 = either (SYNTH_S sub_30B0's rule); `dry`/`wet` are VMIXL/R and
        // VMIXEL/R. `priority` and `serial` are SYNTH_S's stealing keys (channel CC 16, default 10;
        // the note-on serial, lower = older).
        int8_t core = -1;
        bool dry = true;
        bool wet = false;
        uint8_t priority = 10;
        uint32_t serial = 0;
        // Not a voice: core 0's sound-data input (the .str streams SOFTFX_S feeds by AutoDMA),
        // heard at BVOL through MMIX's input bits. `inputStep` is its read rate (1.0 at 48 kHz).
        bool coreInput = false;
        double inputStep = 1.0;
    };

    // Returns a handle, or -1 if the ring is full.
    int32_t noteOn(const NoteRequest &request);
    // Key off (release) at `dueFrame`. A note that has not started yet is cancelled.
    void noteOff(int32_t voice, uint64_t dueFrame = 0);
    void allNotesOff();
    // Re-write a voice's pitch / volume registers at `dueFrame` (SYNTH_S's live controllers:
    // sub_4798 / sub_521C retune, sub_4418 re-levels). A handle whose voice has ended or been
    // stolen is ignored; one whose note-on is still waiting for its frame is updated there.
    void setVoicePitch(int32_t voice, uint16_t pitch, uint64_t dueFrame = 0);
    void setVoiceVolume(int32_t voice, uint16_t volLeft, uint16_t volRight, uint64_t dueFrame = 0);

    // A source the mixer pulls from while it renders, for audio the hardware reads in real time
    // (the SPU2's AutoDMA block transfers): `source` adds `frames` stereo frames, starting at the
    // absolute output frame `firstFrame`, into `accumulator` (L R L R, raw 16-bit sample values -
    // BVOL is applied by the mixer). It runs on the audio thread. One slot; nullptr clears it.
    using PullSource = void (*)(void *user, int32_t *accumulator, uint32_t frames, uint64_t firstFrame);
    void setPullSource(PullSource source, void *user);

    // SPU2 effects (session 20). sceSdSetEffectAttr for `core` (0/1), applied at `dueFrame`.
    void setEffect(uint32_t core, const Spu2Reverb::Attr &attr, uint64_t dueFrame = 0);
    // sceSdSetParam(SD_P_EVOLL/R): the effect return volume alone.
    void setEffectVolume(uint32_t core, int16_t left, int16_t right, uint64_t dueFrame = 0);
    // sceSdSetParam(SD_P_MMIX): which sources reach a core's dry path and its effect (PCSX2's
    // gate bits: 0x800/0x400 voices dry L/R, 0x200/0x100 voices wet, 0x80/0x40 input dry,
    // 0x20/0x10 input wet, 0x8/0x4 core 0's output dry into core 1, 0x2/0x1 wet). SYNTH_S.IRX's
    // init sets core 0 = 0xFF0, core 1 = 0xFFC; softFX 'm'/'n' change core 0's input/voice-wet bits.
    void setMixSwitches(uint32_t core, uint16_t mmix, uint64_t dueFrame = 0);
    uint16_t mixSwitches(uint32_t core) const;
    // The core volumes, as register values (session 21):
    //   Master   SD_P_MVOLL/R - volume/sweep format (0x3FFF = +1.0); SYNTH_S's 't' and the movie
    //            write 0x3FFF. A sweep (bit 15) is not modelled: the level is left as it was.
    //   Input    SD_P_BVOLL/R - linear signed (0x7FFF = +1.0): core 0's sound-data input. softFX
    //            'd'/'o' write it (0x3FFF, 0x7FFE for the Freestyle), the movie 0x7FFF.
    //   External SD_P_AVOLL/R - linear signed: core 1's input from core 0 (sceSdInit: 0x7FFF).
    // `sides`: 1 = left (the ...L param), 2 = right, 3 = both.
    enum class CoreVolume : uint8_t { Master, Input, External };
    void setCoreVolume(uint32_t core, CoreVolume which, uint32_t sides, uint16_t value, uint64_t dueFrame = 0);

    // SOFTFX_S.IRX's DSP (session 20, the synth Freestyle). softFX reads core 0's WET voice mix
    // out of sound RAM 256 samples at a time (IRQ + sceSdBlockTrans read of words 0x1400-0x17FF),
    // processes it by mode ('j') and writes it into core 0's AutoDMA input (0x4000) - heard at
    // BVOL ('o') through MMIX's input bits ('m'). The mode is the song's bus_1 filter type
    // (EE sub_27B7A8). Modes 2/5/7: a resonant 2-pole filter (sub_291C); 9: the same, clipped
    // (sub_2A58); 6: a mono two-tap flanger with feedback (sub_1488, Weezer's - session 30); 0 or
    // stopped: silence (sub_1DDC). 1 is the .str stream (ps2_stream_audio); 3/4/8 are not modelled
    // (silence; no song uses them). 'k' = 16 dwords, sent every frame: the filter reads [2]/[3]
    // (left) and [10]/[11] (right) of the PREVIOUS 'k' (sub_11C8 keeps the old values), the flanger
    // [2]..[7] of the latest.
    void setSoftFx(uint32_t mode, bool running);
    void setSoftFxParams(const int32_t (&k)[16]);
    // PS2X_SPU2_FX=0: no effects and every voice dry, as before session 20.
    bool effectsEnabled() const { return m_effectsEnabled; }

    // The host's own output level (F2 settings, session 21), applied AFTER the SPU2's output - the
    // console's mix, clipping included, is untouched; this is the TV's volume knob. 0..1.
    void setOutputVolume(float volume);
    float outputVolume() const { return m_outputVolume.load(std::memory_order_relaxed); }

    uint32_t sampleRate() const { return m_sampleRate; }
    uint32_t bufferFrames() const { return m_bufferFrames; }
    double outputLatencyMs() const;
    // The device's own period, once the first callback has run (0 before).
    uint32_t devicePeriodFrames() const { return m_lastCallbackFrames.load(std::memory_order_relaxed); }

    // Diagnostics, printed by PS2X_AUDIO_STATS=1.
    uint64_t callbacks() const { return m_callbacks.load(std::memory_order_relaxed); }
    uint64_t droppedCommands() const { return m_dropped.load(std::memory_order_relaxed); }
    uint32_t activeVoices() const { return m_activeVoices.load(std::memory_order_relaxed); }
    uint64_t framesMixed() const { return m_framesMixed.load(std::memory_order_relaxed); }
    // framesMixed() advances once per device callback (~10 ms). This interpolates it by the wall
    // time since that callback (at most one callback's worth), so a caller scheduling "now +
    // delay" gets a position that moves smoothly with real time instead of in 10 ms steps.
    uint64_t framesNow() const;
    uint64_t notesStarted() const { return m_notesStarted.load(std::memory_order_relaxed); }
    uint64_t clippedSamples() const { return m_clipped.load(std::memory_order_relaxed); }
    float peakLevel() const { return m_peakLevel.load(std::memory_order_relaxed); }
    // Voices taken from a keyed-on note because every voice of the core was busy (SYNTH_S's
    // stealing, as on the console).
    uint64_t notesStolen() const { return m_notesStolen.load(std::memory_order_relaxed); }
    uint32_t peakVoices() const { return m_peakVoices.load(std::memory_order_relaxed); }
    // Most voices one core had allocated at once since the last call (read and reset).
    void takeCorePeaks(uint32_t &core0, uint32_t &core1);

    // Device-side timing since the previous call (read and reset). The deficit is wall time x rate
    // minus the frames delivered, from the first callback: the device asks ahead of what it plays,
    // so while nothing glitches it stays inside a fixed band; a late callback pokes its max up, and
    // an underrun (the device played silence) shifts the whole band up for good.
    struct OutputTiming
    {
        double maxGapMs = 0.0;  // longest time between two callbacks
        double maxMixMs = 0.0;  // longest callback
        double deficitMinMs = 0.0, deficitMaxMs = 0.0;
        uint32_t minFrames = 0u, maxFrames = 0u; // frames asked for per callback
        // Most commands applied, commands pending and render segments in one callback.
        uint32_t maxApplied = 0u, maxPending = 0u, maxSegments = 0u;
        // Peak |level| per SPU2 stage since the last call (#184): core 0 voices dry / wet, core 1
        // voices dry / wet (before each core's 16-bit clamp), core 0's output, the two effect
        // returns, the final sum (before the clamp).
        float stagePeak[9] = {};
    };
    OutputTiming takeOutputTiming();

    // Always on, called once per host frame from the main loop: if a device callback came late
    // enough to risk an underrun (a click) since the last report, say so on stderr - at most one
    // line per 2 s, nothing while the output is healthy.
    void reportLateCallbacks();

    // Test hook (ps2x_tests): render `frames` stereo frames into `out` without a device, as the
    // callback would. Only valid while the mixer is not running.
    void renderForTest(int16_t *out, uint32_t frames);
    // Test hook: softFX's DSP alone - `blocks` x 256 stereo frames through `mode` with one 'k' sent
    // before the first block (and `kBefore` before that), out the processed frames in order.
    static std::vector<int16_t> softFxForTest(uint32_t mode, const int32_t (&kBefore)[16], const int32_t (&k)[16],
                                              const std::vector<int16_t> &in, uint32_t blocks);
    // Test hook: reset every voice and register to the power-on state, and enable the command
    // path without a device (so noteOn etc. queue commands for renderForTest).
    void resetForTest();

private:
    enum class Phase : uint8_t { Attack, Decay, Sustain, Release, Off };

    // The SPU2's envelope stepper (DuckStation's hardware-verified VolumeEnvelope, as PCSX2's
    // V_ADSR): a rate's top five bits pick a shift, the low two a step; shifts below 11 scale the
    // step, above 11 slow the counter; "exponential" scales a decrease by the level and slows an
    // increase above 0x6000.
    struct Envelope
    {
        uint32_t counter = 0;
        uint32_t increment = 0;
        int32_t step = 0;
        uint8_t rate = 0;
        bool decreasing = false;
        bool exponential = false;
        void reset(uint8_t rate, uint8_t rateMask, bool decreasing, bool exponential);
        void tick(int32_t &level);
    };

    struct Voice
    {
        uint32_t id = 0;       // the note-on's handle; 0 = no owner
        uint8_t state = 0;     // SYNTH_S's view: 0 free, 2 keyed on, 3 keyed off (releasing)
        uint8_t priority = 0;
        uint32_t serial = 0;
        bool sounding = false; // the envelope has not stopped
        const int16_t *pcm = nullptr;
        uint32_t frames = 0;
        uint32_t loopStart = 0;
        bool loop = false;
        uint32_t pos = 0;      // the decode FIFO's read position (a sample index)
        uint32_t counter = 0;  // the pitch counter's 12-bit fraction
        uint32_t pitch = 0x1000;
        int32_t volLeft = 0;   // VOLL/R as the chip uses them: sign-extended (reg << 1)
        int32_t volRight = 0;
        uint16_t adsr1 = 0, adsr2 = 0;
        Phase phase = Phase::Off;
        int32_t level = 0;     // ENVX, 0..0x7FFF
        Envelope env;
        bool dry = true;
        bool wet = false;
    };

    struct InputChunk
    {
        uint32_t id = 0;
        bool active = false;
        const int16_t *pcm = nullptr;
        uint32_t frames = 0;
        uint32_t channels = 2;
        double position = 0.0;
        double step = 1.0;
    };

    enum class CommandKind : uint8_t
    {
        NoteOn, NoteOff, AllOff, SetPitch, SetVolume, Effect, EffectVolume, MixSwitches, CoreVolume,
        SoftFx, SoftFxParams
    };

    struct Command
    {
        CommandKind kind = CommandKind::NoteOff;
        uint32_t id = 0;
        uint64_t dueFrame = 0;
        NoteRequest note;             // NoteOn
        uint16_t pitch = 0;           // SetPitch
        uint16_t volLeft = 0, volRight = 0; // SetVolume, CoreVolume
        uint8_t core = 0;             // Effect, EffectVolume, MixSwitches, CoreVolume
        uint8_t which = 0;            // CoreVolume
        Spu2Reverb::Attr effect;      // Effect
        int16_t effectLeft = 0;       // EffectVolume
        int16_t effectRight = 0;
        uint16_t mixSwitches = 0;     // MixSwitches
        int32_t softFx[16] = {};      // SoftFx: mode, running; SoftFxParams: the 'k' dwords
    };

    // softFX's stage (audio thread): the block it is filling from core 0's wet voices, and what it
    // has processed, played back two blocks (512 samples) later - its buffers' ping-pong.
    struct SoftFxStage
    {
        uint32_t mode = 0;
        bool running = false;
        int32_t k[16] = {};      // the latest 'k' (0 until the first, as the IRX's BSS)
        int32_t kPrev[16] = {};  // the one before it
        int16_t state[2][3] = {};  // per side: d, y, prev (sub_291C's word_533C/533A/533E ...)
        int16_t line[2304] = {};   // mode 6: 2048 samples of history + this block (unk_5348)
        int16_t in[256][2] = {};
        uint32_t inCount = 0;
        int16_t out[1024][2] = {};
        uint32_t outRead = 0, outWrite = 512; // two blocks of silence ahead
        void process();
    };

    static void audioThreadCallback(void *buffer, unsigned int frames);
    void mix(int16_t *out, uint32_t frames);
    void renderSegment(int16_t *out, uint32_t frames, uint64_t firstFrame);
    void drainRing();
    void applyDue(uint64_t frame);
    uint64_t nextDue() const;
    void apply(const Command &command);
    bool push(const Command &command);
    int32_t allocateHandle();

    void keyOn(const Command &command);
    void keyOff(Voice &voice);
    Voice *findVoice(uint32_t id);
    int32_t voiceSample(Voice &voice);

    struct Impl;
    Impl *m_impl = nullptr;

    Voice m_voices[2][kCoreVoices]{};
    InputChunk m_inputs[kInputSlots]{};
    Command m_ring[kCommandRing]{};
    std::atomic<uint32_t> m_writeIndex{0};
    std::atomic<uint32_t> m_readIndex{0};
    std::atomic<uint32_t> m_nextId{1};

    // Commands whose dueFrame has not arrived yet, in arrival order. Audio-thread only.
    Command m_pending[kPendingCommands]{};
    uint32_t m_pendingCount = 0;

    std::atomic<bool> m_running{false};
    bool m_native = false;
    std::atomic<uint64_t> m_probeFrame{0};
    void configure(uint32_t sampleRate, uint32_t bufferFrames);
    bool m_testMode = false;
    std::atomic<uint64_t> m_callbacks{0};
    std::atomic<uint64_t> m_dropped{0};
    std::atomic<uint64_t> m_framesMixed{0};
    uint64_t m_renderFrame = 0;                    // audio thread: the next frame renderSegment makes
    std::atomic<int64_t> m_lastCallbackNs{0};      // steady_clock of the last callback (framesNow)
    std::atomic<uint32_t> m_lastCallbackFrames{0};
    std::atomic<uint32_t> m_activeVoices{0};
    std::atomic<uint64_t> m_notesStarted{0};
    std::atomic<uint64_t> m_notesStolen{0};
    std::atomic<uint32_t> m_peakVoices{0};
    std::atomic<uint32_t> m_corePeak[2] = {};
    std::atomic<uint64_t> m_clipped{0};
    std::atomic<float> m_peakLevel{0.0f};

    // The two SPU2 cores' registers (audio thread), and the switches as last set, for callers that
    // read-modify-write them (softFX).
    Spu2Reverb m_reverb[2];
    uint16_t m_mmix[2] = {0xFF0u, 0xFFCu};
    std::atomic<uint16_t> m_mmixShadow[2] = {0xFF0u, 0xFFCu};
    int32_t m_masterVol[2][2] = {{0x7FFE, 0x7FFE}, {0x7FFE, 0x7FFE}}; // MVOL 0x3FFF
    int32_t m_inputVol[2][2] = {{0x3FFF, 0x3FFF}, {0, 0}};            // BVOL (softFX 'd': 0x3FFF)
    int32_t m_externalVol[2][2] = {{0x7FFF, 0x7FFF}, {0x7FFF, 0x7FFF}}; // AVOL (sceSdInit)
    bool m_effectsEnabled = true;
    SoftFxStage m_softFx;
    bool m_gaussian = true; // PS2X_SPU2_INTERP=0: no interpolation (the sample the counter is on)
    uint32_t m_voiceLimit = kCoreVoices; // PS2X_SPU2_VOICES: fewer (or none) to A/B the stealing
    std::atomic<float> m_outputVolume{1.0f};

    // takeOutputTiming's state. The atomics are written by the audio thread and exchanged by the
    // reporter; the plain fields are audio-thread only.
    void noteOutputTiming(int64_t nowNs, uint32_t frames);
    std::atomic<int64_t> m_timingMaxGapNs{0};
    std::atomic<int64_t> m_timingMaxMixNs{0};
    std::atomic<int64_t> m_timingDeficitMinQ{INT64_MAX}; // 1/16 frame
    std::atomic<int64_t> m_timingDeficitMaxQ{INT64_MIN};
    std::atomic<uint32_t> m_timingMinFrames{UINT32_MAX};
    std::atomic<uint32_t> m_timingMaxFrames{0};
    std::atomic<float> m_stagePeak[9] = {};
    std::atomic<uint32_t> m_timingMaxApplied{0};
    std::atomic<uint32_t> m_timingMaxPending{0};
    std::atomic<uint32_t> m_timingMaxSegments{0};
    uint32_t m_appliedThisCallback = 0; // audio thread
    int64_t m_timingPrevNs = 0;
    uint32_t m_timingPrevFrames = 0;
    int64_t m_timingStartNs = 0;
    uint64_t m_timingStartFrames = 0;
    std::atomic<uint64_t> m_lateCallbacks{0};
    std::atomic<int64_t> m_lateMaxGapNs{0};
    uint64_t m_lateReported = 0; // main thread
    // Where registering the output thread with MMCSS got to: 0 not tried, 1 done, -1 failed.
    std::atomic<int> m_mmcss{0};
    unsigned long m_mmcssError = 0;

    uint32_t m_sampleRate = 48000u;
    uint32_t m_bufferFrames = 128u;
    // PS2X_AUDIO_RECORD=<path> writes everything the mixer produces to a 16-bit stereo WAV,
    // so a run can be listened to or measured afterwards instead of only heard live. It records
    // the SPU2's output, before the host volume.
    void *m_recordFile = nullptr;
    uint64_t m_recordedFrames = 0;
    uint64_t m_headerFrames = 0;
    void openRecording();
    void writeRecording(const int16_t *frames, uint32_t count);
    void closeRecording();

    bool m_testTone = false;
    std::mutex m_pullMutex;
    PullSource m_pullSource = nullptr;
    void *m_pullUser = nullptr;
    double m_testPhase = 0.0;
};

// The SPU2's 4-tap gaussian interpolation weights for a voice at fractional phase 0..255 (the
// pitch counter's bits 4-11): taps for the four samples from the decode FIFO's read position on,
// signed 1.15, each row summing to ~0x7F80. Built from the published generator (Near, after
// nocash / Ryphecha), as PCSX2's interpolate_table.h is.
const int16_t *ps2Spu2GaussianWeights(uint32_t phase);

// One mixer for the process; the audio callback needs a stable target.
PS2AudioMixer &ps2AudioMixer();

#endif
