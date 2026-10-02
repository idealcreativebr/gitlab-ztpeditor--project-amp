#include "runtime/ps2_audio_mixer.h"
#include "runtime/ps2_audio_wasapi.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>

#if !defined(PLATFORM_VITA)
#include "raylib.h"
#endif

#if defined(_WIN32)
// avrt.h would drag in windows.h, which collides with raylib's names; the one entry point is enough.
extern "C" __declspec(dllimport) void *__stdcall AvSetMmThreadCharacteristicsW(const wchar_t *taskName,
                                                                               unsigned long *taskIndex);
extern "C" __declspec(dllimport) unsigned long __stdcall GetLastError(void);
#pragma comment(lib, "avrt.lib")
#endif

namespace
{
    uint32_t envU32(const char *name, uint32_t fallback)
    {
        const char *value = std::getenv(name);
        if (value == nullptr || *value == 0)
            return fallback;
        const long parsed = std::strtol(value, nullptr, 10);
        return parsed > 0 ? static_cast<uint32_t>(parsed) : fallback;
    }

    bool envFlag(const char *name)
    {
        const char *value = std::getenv(name);
        return value != nullptr && *value != 0 && *value != '0';
    }

    constexpr int32_t kEnvelopeMax = 0x7FFF;

    int32_t clamp16(int32_t value)
    {
        return value < -32768 ? -32768 : (value > 32767 ? 32767 : value);
    }

    // A volume/sweep register (VOLL/R, MVOLL/R) in fixed mode: bits 0-14 are a signed level with
    // 0x3FFF = +1.0; the chip uses it shifted up one bit (PCSX2 V_VolumeSlide::RegSet).
    int32_t fixedVolume(uint16_t reg)
    {
        return static_cast<int16_t>(static_cast<uint16_t>(reg << 1));
    }
}

namespace
{
    // A canonical 44-byte PCM WAV header. The sizes are patched on close.
    void writeWavHeader(std::FILE *file, uint32_t sampleRate, uint32_t dataBytes)
    {
        const uint32_t channels = 2u;
        const uint32_t bits = 16u;
        const uint32_t byteRate = sampleRate * channels * bits / 8u;
        const uint16_t blockAlign = static_cast<uint16_t>(channels * bits / 8u);
        uint8_t header[44] = {};
        std::memcpy(header + 0, "RIFF", 4);
        const uint32_t riffSize = 36u + dataBytes;
        std::memcpy(header + 4, &riffSize, 4);
        std::memcpy(header + 8, "WAVEfmt ", 8);
        const uint32_t fmtSize = 16u;
        std::memcpy(header + 16, &fmtSize, 4);
        const uint16_t format = 1u;
        std::memcpy(header + 20, &format, 2);
        const uint16_t channelCount = static_cast<uint16_t>(channels);
        std::memcpy(header + 22, &channelCount, 2);
        std::memcpy(header + 24, &sampleRate, 4);
        std::memcpy(header + 28, &byteRate, 4);
        std::memcpy(header + 32, &blockAlign, 2);
        const uint16_t bitsPerSample = static_cast<uint16_t>(bits);
        std::memcpy(header + 34, &bitsPerSample, 2);
        std::memcpy(header + 36, "data", 4);
        std::memcpy(header + 40, &dataBytes, 4);
        std::fwrite(header, 1, sizeof(header), file);
    }
}

void PS2AudioMixer::openRecording()
{
    const char *path = std::getenv("PS2X_AUDIO_RECORD");
    if (path == nullptr || *path == 0)
        return;
    std::FILE *file = std::fopen(path, "wb");
    if (file == nullptr)
    {
        std::fprintf(stderr, "[audio] could not open %s for recording\n", path);
        return;
    }
    writeWavHeader(file, m_sampleRate, 0u);
    m_recordFile = file;
    m_recordedFrames = 0;
    std::fprintf(stderr, "[audio] recording to %s\n", path);
}

void PS2AudioMixer::writeRecording(const int16_t *frames, uint32_t count)
{
    if (m_recordFile == nullptr)
        return;
    std::FILE *file = static_cast<std::FILE *>(m_recordFile);
    std::fwrite(frames, sizeof(int16_t) * 2u, count, file);
    m_recordedFrames += count;
    // Rewrite the sizes about once a second. The runner is usually killed rather than shut
    // down, so a header only written on close would leave every recording unplayable.
    if (m_recordedFrames - m_headerFrames >= m_sampleRate)
    {
        m_headerFrames = m_recordedFrames;
        std::fseek(file, 0, SEEK_SET);
        writeWavHeader(file, m_sampleRate, static_cast<uint32_t>(m_recordedFrames * 4u));
        std::fseek(file, 0, SEEK_END);
        std::fflush(file);
    }
}

void PS2AudioMixer::closeRecording()
{
    if (m_recordFile == nullptr)
        return;
    std::FILE *file = static_cast<std::FILE *>(m_recordFile);
    const uint32_t dataBytes = static_cast<uint32_t>(m_recordedFrames * 4u);
    std::fseek(file, 0, SEEK_SET);
    writeWavHeader(file, m_sampleRate, dataBytes);
    std::fclose(file);
    m_recordFile = nullptr;
    std::fprintf(stderr, "[audio] recorded %llu frames (%.1f s)\n",
                 (unsigned long long)m_recordedFrames,
                 static_cast<double>(m_recordedFrames) / static_cast<double>(m_sampleRate));
}

struct PS2AudioMixer::Impl
{
#if !defined(PLATFORM_VITA)
    AudioStream stream{};
    bool loaded = false;
#endif
};

PS2AudioMixer::PS2AudioMixer() : m_impl(new Impl()) {}

PS2AudioMixer::~PS2AudioMixer()
{
    stop();
    delete m_impl;
}

PS2AudioMixer &ps2AudioMixer()
{
    static PS2AudioMixer mixer;
    return mixer;
}

double PS2AudioMixer::outputLatencyMs() const
{
    if (m_sampleRate == 0u)
        return 0.0;
    return 1000.0 * static_cast<double>(m_bufferFrames) / static_cast<double>(m_sampleRate);
}

void PS2AudioMixer::audioThreadCallback(void *buffer, unsigned int frames)
{
    ps2AudioMixer().mix(static_cast<int16_t *>(buffer), frames);
}

void PS2AudioMixer::configure(uint32_t sampleRate, uint32_t bufferFrames)
{
    m_sampleRate = envU32("PS2X_AUDIO_RATE", sampleRate);
    m_bufferFrames = envU32("PS2X_AUDIO_BUFFER", bufferFrames);
    m_testTone = envFlag("PS2X_AUDIO_TEST");
    const char *fx = std::getenv("PS2X_SPU2_FX");
    m_effectsEnabled = fx == nullptr || *fx != '0';
    const char *interp = std::getenv("PS2X_SPU2_INTERP");
    m_gaussian = interp == nullptr || *interp != '0';
    (void)ps2Spu2GaussianWeights(0u); // the table is built here, not on the audio thread
}

bool PS2AudioMixer::startNative(uint32_t sampleRate)
{
#if defined(PLATFORM_VITA) || !defined(_WIN32)
    (void)sampleRate;
    return false;
#else
    if (m_running.load(std::memory_order_acquire))
        return m_native;
    configure(sampleRate, 0u);
    openRecording(); // before the output thread can call mix()
    ps2wasapi::setVolume(m_outputVolume.load(std::memory_order_relaxed));
    if (!ps2wasapi::start(m_sampleRate, &PS2AudioMixer::audioThreadCallback))
    {
        closeRecording();
        return false;
    }
    m_native = true;
    m_running.store(true, std::memory_order_release);
    std::fprintf(stderr, "[audio] mixer started on its own WASAPI stream: %u Hz, SPU2 2x%u voices, %.1f ms from schedule to speaker%s%s\n",
                 m_sampleRate, kCoreVoices, outputPathLatencyMs(),
                 m_gaussian ? "" : ", no interpolation (PS2X_SPU2_INTERP=0)", m_testTone ? " (PS2X_AUDIO_TEST tone)" : "");
    return true;
#endif
}

double PS2AudioMixer::outputPathLatencyMs() const
{
    if (m_native)
        return ps2wasapi::outputPathLatencyMs();
    // raylib's device: one block to reach the device, and about two of its periods queued.
    const uint32_t period = m_lastCallbackFrames.load(std::memory_order_relaxed);
    return m_sampleRate != 0u && period != 0u ? 3000.0 * period / m_sampleRate : 0.0;
}

bool PS2AudioMixer::start(uint32_t sampleRate, uint32_t bufferFrames)
{
#if defined(PLATFORM_VITA)
    (void)sampleRate;
    (void)bufferFrames;
    return false;
#else
    if (m_running.load(std::memory_order_acquire))
        return true;
    if (!IsAudioDeviceReady())
        return false;

    configure(sampleRate, bufferFrames);

    // Must be set before the stream is created; this is the latency floor.
    SetAudioStreamBufferSizeDefault(static_cast<int>(m_bufferFrames));
    m_impl->stream = LoadAudioStream(m_sampleRate, 16, 2);
    if (!IsAudioStreamValid(m_impl->stream))
        return false;
    m_impl->loaded = true;

    // raylib pans every stereo stream with 0.5 x (3 - x^2) per side (MixAudioFrames): at the
    // centre that is 0.6875 on both channels - our whole output 3.3 dB under what we mixed. Undo
    // it so the device gets the SPU2's own level (#184: measured with tools/session_volumes.exe).
    SetAudioStreamVolume(m_impl->stream, m_outputVolume.load(std::memory_order_relaxed) / 0.6875f);
    openRecording();
    SetAudioStreamCallback(m_impl->stream, &PS2AudioMixer::audioThreadCallback);
    PlayAudioStream(m_impl->stream);
    m_running.store(true, std::memory_order_release);

    std::fprintf(stderr,
                 // With a callback the stream buffer is not what sets latency: the device's own period
                 // does (10 ms on the WASAPI shared path), reported once the first callback has run.
                 "[audio] mixer started: %u Hz, %u-frame stream buffer (%.2f ms), SPU2 2x%u voices%s%s\n",
                 m_sampleRate, m_bufferFrames, outputLatencyMs(), kCoreVoices,
                 m_gaussian ? "" : ", no interpolation (PS2X_SPU2_INTERP=0)",
                 m_testTone ? " (PS2X_AUDIO_TEST tone)" : "");
    return true;
#endif
}

void PS2AudioMixer::stop()
{
#if !defined(PLATFORM_VITA)
    if (!m_running.exchange(false, std::memory_order_acq_rel))
        return;
    if (m_native)
    {
        ps2wasapi::stop();
        m_native = false;
        closeRecording();
        return;
    }
    closeRecording();
    if (m_impl && m_impl->loaded)
    {
        StopAudioStream(m_impl->stream);
        UnloadAudioStream(m_impl->stream);
        m_impl->loaded = false;
    }
#endif
}

void PS2AudioMixer::setOutputVolume(float volume)
{
    volume = std::clamp(volume, 0.0f, 1.0f);
    m_outputVolume.store(volume, std::memory_order_relaxed);
    if (m_native)
    {
        ps2wasapi::setVolume(volume); // our stream writes the SPU2's output at unity: no pan-law undo
        return;
    }
#if !defined(PLATFORM_VITA)
    // In raylib's float mix, after the SPU2's 16-bit output (and after PS2X_AUDIO_RECORD taps it):
    // no requantisation, and the console's own mix is untouched.
    if (m_impl != nullptr && m_impl->loaded)
        SetAudioStreamVolume(m_impl->stream, volume / 0.6875f);
#endif
}

bool PS2AudioMixer::push(const Command &command)
{
    const uint32_t write = m_writeIndex.load(std::memory_order_relaxed);
    const uint32_t next = (write + 1u) % kCommandRing;
    if (next == m_readIndex.load(std::memory_order_acquire))
    {
        m_dropped.fetch_add(1u, std::memory_order_relaxed);
        return false; // ring full: drop rather than block the guest thread
    }
    m_ring[write] = command;
    m_writeIndex.store(next, std::memory_order_release);
    return true;
}

int32_t PS2AudioMixer::allocateHandle()
{
    uint32_t id = m_nextId.fetch_add(1u, std::memory_order_relaxed) & 0x7FFFFFFFu;
    if (id == 0u)
        id = m_nextId.fetch_add(1u, std::memory_order_relaxed) & 0x7FFFFFFFu;
    return static_cast<int32_t>(id);
}

int32_t PS2AudioMixer::noteOn(const NoteRequest &request)
{
    if (!m_running.load(std::memory_order_acquire) || request.pcm == nullptr || request.frames == 0u)
        return -1;
    Command command;
    command.kind = CommandKind::NoteOn;
    command.id = static_cast<uint32_t>(allocateHandle());
    command.dueFrame = request.dueFrame;
    command.note = request;
    if (command.note.loopStart >= command.note.frames)
        command.note.loopStart = 0u;
    if (command.note.pcmChannels == 0u)
        command.note.pcmChannels = 1u;
    if (!push(command))
        return -1;
    return static_cast<int32_t>(command.id);
}

void PS2AudioMixer::noteOff(int32_t voice, uint64_t dueFrame)
{
    if (voice <= 0 || !m_running.load(std::memory_order_acquire))
        return;
    Command command;
    command.kind = CommandKind::NoteOff;
    command.id = static_cast<uint32_t>(voice);
    command.dueFrame = dueFrame;
    push(command);
}

void PS2AudioMixer::setVoicePitch(int32_t voice, uint16_t pitch, uint64_t dueFrame)
{
    if (voice <= 0 || !m_running.load(std::memory_order_acquire))
        return;
    Command command;
    command.kind = CommandKind::SetPitch;
    command.id = static_cast<uint32_t>(voice);
    command.pitch = pitch;
    command.dueFrame = dueFrame;
    push(command);
}

void PS2AudioMixer::setVoiceVolume(int32_t voice, uint16_t volLeft, uint16_t volRight, uint64_t dueFrame)
{
    if (voice <= 0 || !m_running.load(std::memory_order_acquire))
        return;
    Command command;
    command.kind = CommandKind::SetVolume;
    command.id = static_cast<uint32_t>(voice);
    command.volLeft = volLeft;
    command.volRight = volRight;
    command.dueFrame = dueFrame;
    push(command);
}

void PS2AudioMixer::allNotesOff()
{
    if (!m_running.load(std::memory_order_acquire))
        return;
    Command command;
    command.kind = CommandKind::AllOff;
    command.dueFrame = 0u;
    push(command);
}

void PS2AudioMixer::setEffect(uint32_t core, const Spu2Reverb::Attr &attr, uint64_t dueFrame)
{
    if (core > 1u || !m_running.load(std::memory_order_acquire))
        return;
    Command command;
    command.kind = CommandKind::Effect;
    command.core = static_cast<uint8_t>(core);
    command.effect = attr;
    command.dueFrame = dueFrame;
    push(command);
}

void PS2AudioMixer::setEffectVolume(uint32_t core, int16_t left, int16_t right, uint64_t dueFrame)
{
    if (core > 1u || !m_running.load(std::memory_order_acquire))
        return;
    Command command;
    command.kind = CommandKind::EffectVolume;
    command.core = static_cast<uint8_t>(core);
    command.effectLeft = left;
    command.effectRight = right;
    command.dueFrame = dueFrame;
    push(command);
}

void PS2AudioMixer::setMixSwitches(uint32_t core, uint16_t mmix, uint64_t dueFrame)
{
    if (core > 1u)
        return;
    m_mmixShadow[core].store(mmix, std::memory_order_relaxed);
    if (!m_running.load(std::memory_order_acquire))
    {
        if (!m_testMode)
            m_mmix[core] = mmix; // no audio thread yet: the register itself
        return;
    }
    Command command;
    command.kind = CommandKind::MixSwitches;
    command.core = static_cast<uint8_t>(core);
    command.mixSwitches = mmix;
    command.dueFrame = dueFrame;
    push(command);
}

uint16_t PS2AudioMixer::mixSwitches(uint32_t core) const
{
    return core <= 1u ? m_mmixShadow[core].load(std::memory_order_relaxed) : 0u;
}

void PS2AudioMixer::setCoreVolume(uint32_t core, CoreVolume which, uint32_t sides, uint16_t value, uint64_t dueFrame)
{
    if (core > 1u || (sides & 3u) == 0u)
        return;
    Command command;
    command.kind = CommandKind::CoreVolume;
    command.core = static_cast<uint8_t>(core);
    command.which = static_cast<uint8_t>(which);
    command.volLeft = value;
    command.pitch = static_cast<uint16_t>(sides & 3u); // which sides
    command.dueFrame = dueFrame;
    if (!m_running.load(std::memory_order_acquire))
    {
        if (!m_testMode)
            apply(command); // no audio thread yet: the register itself
        return;
    }
    push(command);
}

void PS2AudioMixer::setSoftFx(uint32_t mode, bool running)
{
    if (!m_running.load(std::memory_order_acquire))
        return;
    Command command;
    command.kind = CommandKind::SoftFx;
    command.softFx[0] = static_cast<int32_t>(mode);
    command.softFx[1] = running ? 1 : 0;
    push(command);
}

void PS2AudioMixer::setSoftFxParams(const int32_t (&k)[16])
{
    if (!m_running.load(std::memory_order_acquire))
        return;
    Command command;
    command.kind = CommandKind::SoftFxParams;
    std::memcpy(command.softFx, k, sizeof(command.softFx));
    push(command);
}

namespace
{
    // The R3000's 32-bit multiply and add (mult/mflo, addu): products and sums wrap.
    int32_t mulLo(int32_t a, int32_t b)
    {
        return static_cast<int32_t>(static_cast<uint32_t>(a) * static_cast<uint32_t>(b));
    }
    int32_t addWrap(int32_t a, int32_t b)
    {
        return static_cast<int32_t>(static_cast<uint32_t>(a) + static_cast<uint32_t>(b));
    }
}

// One 256-sample block, as SOFTFX_S.IRX's DataProcessingThreadHandler (sub_8F0) does it.
void PS2AudioMixer::SoftFxStage::process()
{
    int16_t block[256][2];
    const bool filter = running && (mode == 2u || mode == 5u || mode == 7u || mode == 9u);
    static const bool s_flanger = []()
    {
        const char *value = std::getenv("PS2X_SOFTFX_MODE6"); // 0 = silent, as before session 30
        return value == nullptr || *value != '0';
    }();
    if (running && mode == 6u && s_flanger)
    {
        // sub_1488 (session 30; Weezer's bus_1 "taps", the guitar Freestyle's chorus): the line
        // moves on a block, the left input is copied in, then per sample L/2 + R/2 (each halved
        // towards zero) replaces it; out = mono x k[2] >> 13 plus two taps - the line k[4] / k[6]
        // samples back x the low half of k[5] / k[7] >> 13 - each sum wrapped to 16 bits and
        // clamped to +-16383; the taps x k[3] >> 13 (summed, wrapped, clamped the same way) are
        // fed back into the current sample. One output, the same on both sides.
        const auto clamp14 = [](int32_t v) -> int16_t
        { return static_cast<int16_t>(v < -16383 ? -16383 : (v >= 0x4000 ? 0x3FFF : v)); };
        std::memmove(line, line + 256, 2048u * sizeof(int16_t));
        for (uint32_t i = 0; i < 256u; ++i)
            line[2048u + i] = in[i][0];
        const int16_t dry = static_cast<int16_t>(k[2]);
        const int16_t feedback = static_cast<int16_t>(k[3]);
        for (uint32_t i = 0; i < 256u; ++i)
        {
            const int32_t l = in[i][0], r = in[i][1];
            const int16_t mono = static_cast<int16_t>(((l + (l < 0 ? 1 : 0)) >> 1) + ((r + (r < 0 ? 1 : 0)) >> 1));
            line[2048u + i] = mono;
            int16_t outValue = static_cast<int16_t>(mulLo(mono, dry) >> 13);
            int16_t fed = 0;
            for (uint32_t j = 0; j < 2u; ++j)
            {
                // The IRX reads wherever the delay points; the game keeps it inside the history.
                const int64_t at = 2048 + static_cast<int64_t>(i) - static_cast<int64_t>(k[4u + 2u * j]);
                const int16_t sample = at >= 0 && at < 2304 ? line[at] : static_cast<int16_t>(0);
                const int16_t tap = static_cast<int16_t>(mulLo(sample, static_cast<int16_t>(k[5u + 2u * j])) >> 13);
                outValue = clamp14(static_cast<int16_t>(tap + outValue));
                fed = clamp14(static_cast<int16_t>(fed + (mulLo(tap, feedback) >> 13)));
            }
            block[i][0] = block[i][1] = outValue;
            line[2048u + i] = clamp14(static_cast<int16_t>(fed + line[2048u + i]));
        }
    }
    else if (!filter)
    {
        std::memset(block, 0, sizeof(block)); // sub_1DDC
    }
    else
    {
        // sub_291C (modes 2/5/7) / sub_2A58 (9): per side a resonant 2-pole low-pass, 3.13 fixed
        // point: t = int16(x - (prev * q >> 13)); d += (t - y) * f >> 13; y += d; d = d * q >> 13;
        // out = int16(y). d and y are 32-bit within a block and stored as 16 bits between blocks;
        // mode 9 then clips anything at or above 5729 to +-0x3FFF (the stored state is not clipped).
        for (uint32_t side = 0; side < 2u; ++side)
        {
            const int32_t f = kPrev[side * 8u + 2u];
            const int32_t q = kPrev[side * 8u + 3u];
            int32_t d = state[side][0];
            int32_t y = state[side][1];
            int16_t prev = state[side][2];
            for (uint32_t i = 0; i < 256u; ++i)
            {
                const int16_t t = static_cast<int16_t>(in[i][side] - (mulLo(prev, q) >> 13));
                d = addWrap(d, mulLo(static_cast<int32_t>(t) - y, f) >> 13);
                y = addWrap(y, d);
                d = mulLo(d, q) >> 13;
                prev = static_cast<int16_t>(y);
                int16_t outValue = prev;
                if (mode == 9u && (outValue < 0 ? -static_cast<int32_t>(outValue) : outValue) >= 5729)
                    outValue = outValue < 0 ? static_cast<int16_t>(-16383) : static_cast<int16_t>(0x3FFF);
                block[i][side] = outValue;
            }
            state[side][0] = static_cast<int16_t>(d);
            state[side][1] = static_cast<int16_t>(y);
            state[side][2] = prev;
        }
    }
    for (uint32_t i = 0; i < 256u; ++i)
    {
        int16_t *slot = out[outWrite & 1023u];
        slot[0] = block[i][0];
        slot[1] = block[i][1];
        ++outWrite;
    }
}

// ---------------------------------------------------------------------------------------------
// The envelope (DuckStation spu.cpp VolumeEnvelope - verified against PS1 hardware, whose SPU the
// SPU2's voices are - and PCSX2 ADSR.cpp, which agrees bar the corner cases noted). DuckStation's
// is used as published at commit aa955b8 (2023-12-23), (C) Connor McLaughlin, under GPL-3.0 (that
// file was "GPL-3.0 OR CC-BY-NC-ND-4.0"); see release/licenses/DuckStation-NOTICE.txt.

void PS2AudioMixer::Envelope::reset(uint8_t rate_, uint8_t rateMask, bool decreasing_, bool exponential_)
{
    rate = rate_;
    decreasing = decreasing_;
    exponential = exponential_;
    counter = 0u;
    increment = 0x8000u;
    const int32_t base = 7 - static_cast<int32_t>(rate & 3u);
    step = decreasing ? ~base : base;
    if (rate < 44u)
        step *= 1 << (11u - (rate >> 2));
    else if (rate >= 48u)
    {
        increment >>= ((rate >> 2) - 11u);
        // A rate with every bit set (0x7F, or 0x1F x 4 for decay/release) never ticks.
        if ((rate & rateMask) != rateMask)
            increment = std::max<uint32_t>(increment, 1u);
    }
}

void PS2AudioMixer::Envelope::tick(int32_t &level)
{
    uint32_t inc = increment;
    int32_t st = step;
    if (exponential)
    {
        if (decreasing)
            st = (st * level) >> 15;
        else if (level >= 0x6000)
        {
            if (rate < 40u)
                st >>= 2;
            else if (rate >= 44u)
                inc >>= 2;
            else
            {
                st >>= 1;
                inc >>= 1;
            }
        }
    }
    counter += inc;
    if ((counter & 0x8000u) == 0u)
        return;
    counter = 0u;
    level = std::clamp(level + st, 0, kEnvelopeMax);
}

// ---------------------------------------------------------------------------------------------

PS2AudioMixer::Voice *PS2AudioMixer::findVoice(uint32_t id)
{
    if (id == 0u)
        return nullptr;
    for (auto &core : m_voices)
    {
        for (Voice &voice : core)
        {
            if (voice.id == id && voice.state != 0u)
                return &voice;
        }
    }
    return nullptr;
}

// KON: SYNTH_S.IRX sub_3574 -> sub_30B0 / sub_220C picks the voice, then the key-on writes the
// registers and restarts it - over whatever it was playing, when it had to be stolen.
void PS2AudioMixer::keyOn(const Command &command)
{
    const NoteRequest &n = command.note;
    m_notesStarted.fetch_add(1u, std::memory_order_relaxed);
    if (n.coreInput)
    {
        InputChunk *slot = nullptr;
        for (InputChunk &chunk : m_inputs)
        {
            if (!chunk.active)
            {
                slot = &chunk;
                break;
            }
        }
        if (slot == nullptr)
        {
            m_dropped.fetch_add(1u, std::memory_order_relaxed);
            return;
        }
        slot->id = command.id;
        slot->active = true;
        slot->pcm = n.pcm;
        slot->frames = n.frames;
        slot->channels = n.pcmChannels;
        slot->position = 0.0;
        slot->step = n.inputStep > 0.0 ? n.inputStep : 1.0;
        return;
    }

    auto allocated = [&](uint32_t core)
    {
        uint32_t count = 0u;
        for (const Voice &voice : m_voices[core])
            count += voice.state != 0u ? 1u : 0u;
        return count;
    };
    // sub_30B0: a zone that names no core goes to core 1 unless core 0 has fewer voices.
    const uint32_t core = n.core >= 0 ? static_cast<uint32_t>(n.core & 1) : (allocated(0u) >= allocated(1u) ? 1u : 0u);
    Voice *voices = m_voices[core];
    // sub_220C: the first free voice; if there is none, the keyed-on voice with the lowest
    // priority, then the oldest note - starting from voice 0, which a released voice can only
    // lose that comparison to, never win it.
    uint32_t chosen = kCoreVoices;
    for (uint32_t i = 0; i < kCoreVoices; ++i)
    {
        if (voices[i].state == 0u)
        {
            chosen = i;
            break;
        }
    }
    if (chosen == kCoreVoices)
    {
        chosen = 0u;
        for (uint32_t i = 1; i < kCoreVoices; ++i)
        {
            const Voice &v = voices[i];
            const Voice &c = voices[chosen];
            if (v.state == 2u && (v.priority < c.priority || (v.priority == c.priority && v.serial < c.serial)))
                chosen = i;
        }
        m_notesStolen.fetch_add(1u, std::memory_order_relaxed);
    }

    Voice &voice = voices[chosen];
    voice = Voice{};
    voice.id = command.id;
    voice.state = 2u;
    voice.priority = n.priority;
    voice.serial = n.serial;
    voice.pcm = n.pcm;
    voice.frames = n.frames;
    voice.loopStart = n.loopStart;
    voice.loop = n.loop;
    voice.pitch = n.pitch;
    voice.volLeft = (n.volLeft & 0x8000u) != 0u ? 0 : fixedVolume(n.volLeft);
    voice.volRight = (n.volRight & 0x8000u) != 0u ? 0 : fixedVolume(n.volRight);
    voice.adsr1 = n.adsr1;
    voice.adsr2 = n.adsr2;
    voice.dry = m_effectsEnabled ? n.dry : true;
    voice.wet = m_effectsEnabled ? n.wet : false;
    voice.sounding = true;
    voice.phase = Phase::Attack;
    voice.level = 0;
    voice.env.reset(static_cast<uint8_t>((n.adsr1 >> 8) & 0x7Fu), 0x7Fu, false, (n.adsr1 & 0x8000u) != 0u);

    uint32_t live[2] = {allocated(0u), allocated(1u)};
    for (uint32_t c = 0; c < 2u; ++c)
    {
        uint32_t seen = m_corePeak[c].load(std::memory_order_relaxed);
        while (live[c] > seen && !m_corePeak[c].compare_exchange_weak(seen, live[c], std::memory_order_relaxed))
        {
        }
    }
}

// KOFF: a keyed-on voice starts its release. One whose envelope has already stopped is free at
// once (SYNTH_S's tick frees a released voice as soon as it reads ENVX 0).
void PS2AudioMixer::keyOff(Voice &voice)
{
    if (voice.state != 2u)
        return;
    voice.state = 3u;
    if (!voice.sounding || voice.phase == Phase::Off)
    {
        voice.sounding = false;
        voice.state = 0u;
        return;
    }
    voice.phase = Phase::Release;
    voice.env.reset(static_cast<uint8_t>((voice.adsr2 & 0x1Fu) << 2), 0x7Cu, true, (voice.adsr2 & 0x20u) != 0u);
}

void PS2AudioMixer::apply(const Command &command)
{
    ++m_appliedThisCallback;
    switch (command.kind)
    {
    case CommandKind::NoteOn:
        keyOn(command);
        break;
    case CommandKind::NoteOff:
    {
        if (Voice *voice = findVoice(command.id))
            keyOff(*voice);
        for (InputChunk &chunk : m_inputs)
        {
            if (chunk.active && chunk.id == command.id)
                chunk.active = false;
        }
        // A note that has not started yet is cancelled outright: a stopped stream must not play
        // the chunks it had already scheduled ahead (4 #151).
        for (uint32_t i = 0; i < m_pendingCount; ++i)
        {
            Command &pending = m_pending[i];
            if (pending.kind == CommandKind::NoteOn && pending.id == command.id)
                pending.kind = CommandKind::NoteOff; // a no-op when it comes due
        }
        break;
    }
    case CommandKind::AllOff:
        for (auto &core : m_voices)
        {
            for (Voice &voice : core)
                voice = Voice{};
        }
        for (InputChunk &chunk : m_inputs)
            chunk.active = false;
        m_pendingCount = 0u;
        break;
    case CommandKind::SetPitch:
    case CommandKind::SetVolume:
    {
        // The voice if it is keyed on, and its note-on if that is still waiting for its frame -
        // the IRX re-writes a keyed-on voice that has not started yet as well.
        const bool pitch = command.kind == CommandKind::SetPitch;
        if (Voice *voice = findVoice(command.id))
        {
            if (pitch)
                voice->pitch = command.pitch;
            else
            {
                if ((command.volLeft & 0x8000u) == 0u)
                    voice->volLeft = fixedVolume(command.volLeft);
                if ((command.volRight & 0x8000u) == 0u)
                    voice->volRight = fixedVolume(command.volRight);
            }
        }
        for (uint32_t i = 0; i < m_pendingCount; ++i)
        {
            Command &pending = m_pending[i];
            if (pending.kind == CommandKind::NoteOn && pending.id == command.id)
            {
                if (pitch)
                    pending.note.pitch = command.pitch;
                else
                {
                    pending.note.volLeft = command.volLeft;
                    pending.note.volRight = command.volRight;
                }
            }
        }
        break;
    }
    case CommandKind::Effect:
        m_reverb[command.core & 1u].setAttr(command.effect);
        break;
    case CommandKind::EffectVolume:
        m_reverb[command.core & 1u].setVolume(command.effectLeft, command.effectRight);
        break;
    case CommandKind::MixSwitches:
        m_mmix[command.core & 1u] = command.mixSwitches;
        break;
    case CommandKind::CoreVolume:
    {
        const uint32_t core = command.core & 1u;
        const uint16_t value = command.volLeft;
        for (uint32_t side = 0; side < 2u; ++side)
        {
            if ((command.pitch & (1u << side)) == 0u)
                continue;
            switch (static_cast<CoreVolume>(command.which))
            {
            case CoreVolume::Master:
                // A sweep (bit 15) is not modelled; the level stays where it was.
                if ((value & 0x8000u) == 0u)
                    m_masterVol[core][side] = fixedVolume(value);
                break;
            case CoreVolume::Input:
                m_inputVol[core][side] = static_cast<int16_t>(value);
                break;
            case CoreVolume::External:
                m_externalVol[core][side] = static_cast<int16_t>(value);
                break;
            }
        }
        break;
    }
    case CommandKind::SoftFx:
        m_softFx.mode = static_cast<uint32_t>(command.softFx[0]);
        m_softFx.running = command.softFx[1] != 0;
        break;
    case CommandKind::SoftFxParams:
        // sub_11C8: the old values move aside (the filter keeps running on them), the new ones in.
        std::memcpy(m_softFx.kPrev, m_softFx.k, sizeof(m_softFx.k));
        std::memcpy(m_softFx.k, command.softFx, sizeof(m_softFx.k));
        break;
    }
}

// Everything the other threads have posted moves to the pending list, in arrival order.
void PS2AudioMixer::drainRing()
{
    uint32_t read = m_readIndex.load(std::memory_order_relaxed);
    const uint32_t write = m_writeIndex.load(std::memory_order_acquire);
    while (read != write)
    {
        const Command &command = m_ring[read];
        if (m_pendingCount < kPendingCommands)
            m_pending[m_pendingCount++] = command;
        else
        {
            // No room to hold it: act on it now rather than lose it. A late note is a timing
            // error; a missing one is a missing note.
            m_dropped.fetch_add(1u, std::memory_order_relaxed);
            apply(command);
        }
        read = (read + 1u) % kCommandRing;
    }
    m_readIndex.store(read, std::memory_order_release);
}

// Every pending command due at or before `frame`, in the order the guest sent them. Applying one
// may rewrite another still pending (a note-off cancels its note-on; a re-level reaches a note-on
// not yet started), so each is taken out of the list before it is applied.
void PS2AudioMixer::applyDue(uint64_t frame)
{
    bool any = false;
    for (uint32_t i = 0; i < m_pendingCount; ++i)
    {
        if (m_pending[i].kind == CommandKind::NoteOff && m_pending[i].id == 0xFFFFFFFFu)
            continue;
        if (m_pending[i].dueFrame > frame)
            continue;
        const Command command = m_pending[i];
        m_pending[i].kind = CommandKind::NoteOff; // consumed
        m_pending[i].id = 0xFFFFFFFFu;
        any = true;
        apply(command);
        if (command.kind == CommandKind::AllOff)
            return; // it cleared the list
    }
    if (!any)
        return;
    uint32_t keep = 0u;
    for (uint32_t i = 0; i < m_pendingCount; ++i)
    {
        if (m_pending[i].kind == CommandKind::NoteOff && m_pending[i].id == 0xFFFFFFFFu)
            continue;
        if (keep != i)
            m_pending[keep] = m_pending[i];
        ++keep;
    }
    m_pendingCount = keep;
}

uint64_t PS2AudioMixer::nextDue() const
{
    uint64_t next = UINT64_MAX;
    for (uint32_t i = 0; i < m_pendingCount; ++i)
        next = std::min(next, m_pending[i].dueFrame);
    return next;
}

// The start of the next block to be rendered, moved on by the wall time since the last callback
// (capped at one block). Scheduling "framesNow() + delay" therefore keeps a constant one-block
// offset from the moment of the call, and is never already late - where framesMixed() alone would
// place two calls 9 ms apart on the same frame whenever no callback ran in between.
uint64_t PS2AudioMixer::framesNow() const
{
    const uint64_t mixed = m_framesMixed.load(std::memory_order_relaxed);
    const int64_t at = m_lastCallbackNs.load(std::memory_order_relaxed);
    const uint32_t block = m_lastCallbackFrames.load(std::memory_order_relaxed);
    if (at == 0 || block == 0u)
        return mixed;
    const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                              std::chrono::steady_clock::now().time_since_epoch()).count();
    double elapsed = static_cast<double>(nowNs - at) * 1e-9 * static_cast<double>(m_sampleRate);
    elapsed = std::clamp(elapsed, 0.0, static_cast<double>(block));
    return mixed + static_cast<uint64_t>(elapsed);
}

void PS2AudioMixer::setPullSource(PullSource source, void *user)
{
    std::lock_guard<std::mutex> lock(m_pullMutex);
    m_pullSource = source;
    m_pullUser = user;
}

namespace
{
    template <typename T>
    void atomicMax(std::atomic<T> &target, T value)
    {
        T seen = target.load(std::memory_order_relaxed);
        while (value > seen && !target.compare_exchange_weak(seen, value, std::memory_order_relaxed))
        {
        }
    }
    template <typename T>
    void atomicMin(std::atomic<T> &target, T value)
    {
        T seen = target.load(std::memory_order_relaxed);
        while (value < seen && !target.compare_exchange_weak(seen, value, std::memory_order_relaxed))
        {
        }
    }
}

namespace
{
    // Near's generator for the SPU's gaussian interpolation table (credited to nocash and
    // Ryphecha; the formula PCSX2's interpolate_table.h documents): a windowed sinc over 512 points,
    // scaled so a phase's four taps sum to 0x7F80, then folded into [phase][tap].
    struct GaussianTable
    {
        int16_t w[256][4];
        GaussianTable()
        {
            constexpr double kPi = 3.14159265358979323846;
            double table[512];
            double sum = 0.0;
            for (int n = 0; n < 512; ++n)
            {
                const double k = 0.5 + n;
                const double s = std::sin(kPi * k * 2.048 / 1024.0);
                const double t = (std::cos(kPi * k * 2.000 / 1023.0) - 1.0) * 0.50;
                const double u = (std::cos(kPi * k * 4.000 / 1023.0) - 1.0) * 0.08;
                table[511 - n] = s * (t + u + 1.0) / k;
            }
            for (double v : table)
                sum += v;
            const double scale = 0x7F80 * 128 / sum;
            for (double &v : table)
                v *= scale;
            for (int phase = 0; phase < 256; ++phase)
            {
                const double phaseSum = table[phase] + table[phase + 256] + table[511 - phase] + table[255 - phase];
                const double diff = (phaseSum - 0x7F80) / 4.0;
                w[255 - phase][0] = static_cast<int16_t>(std::round(table[phase] - diff));
                w[255 - phase][1] = static_cast<int16_t>(std::round(table[phase + 256] - diff));
                w[255 - phase][2] = static_cast<int16_t>(std::round(table[511 - phase] - diff));
                w[255 - phase][3] = static_cast<int16_t>(std::round(table[255 - phase] - diff));
            }
        }
    };

    const GaussianTable &gaussianTable()
    {
        static const GaussianTable s_table;
        return s_table;
    }
}

const int16_t *ps2Spu2GaussianWeights(uint32_t phase)
{
    return gaussianTable().w[phase & 255u];
}

// One output sample of one voice, before its volume - PCSX2 MixVoice's order: interpolate the
// four samples from the FIFO's read position, step the envelope, apply it; then the pitch counter
// moves the read position on. Returns 0 (and ends the voice) past a one-shot sample's end.
int32_t PS2AudioMixer::voiceSample(Voice &voice)
{
    const uint32_t frames = voice.frames;
    auto tap = [&](uint32_t j) -> int32_t
    {
        if (j >= frames)
        {
            if (!voice.loop || voice.loopStart >= frames)
                return 0;
            const uint32_t span = frames - voice.loopStart;
            j = voice.loopStart + (j - frames) % span;
        }
        return voice.pcm[j];
    };
    int32_t value;
    if (m_gaussian)
    {
        const int16_t *w = ps2Spu2GaussianWeights((voice.counter & 0xFF0u) >> 4);
        value = ((w[0] * tap(voice.pos)) >> 15) + ((w[1] * tap(voice.pos + 1u)) >> 15) +
                ((w[2] * tap(voice.pos + 2u)) >> 15) + ((w[3] * tap(voice.pos + 3u)) >> 15);
    }
    else
    {
        value = tap(voice.pos + 1u); // the tap the gaussian weights most
    }

    // The envelope (DuckStation TickADSR; PCSX2 applies the level after this step).
    if (voice.env.increment > 0u)
        voice.env.tick(voice.level);
    switch (voice.phase)
    {
    case Phase::Attack:
        if (voice.level >= kEnvelopeMax)
        {
            voice.phase = Phase::Decay;
            voice.env.reset(static_cast<uint8_t>(((voice.adsr1 >> 4) & 0xFu) << 2), 0x7Cu, true, true);
        }
        break;
    case Phase::Decay:
    {
        const int32_t target = std::min<int32_t>(static_cast<int32_t>((voice.adsr1 & 0xFu) + 1u) * 0x800, kEnvelopeMax);
        if (voice.level <= target)
        {
            voice.phase = Phase::Sustain;
            voice.env.reset(static_cast<uint8_t>((voice.adsr2 >> 6) & 0x7Fu), 0x7Fu, (voice.adsr2 & 0x4000u) != 0u,
                            (voice.adsr2 & 0x8000u) != 0u);
        }
        break;
    }
    case Phase::Sustain:
        if (voice.level == 0) // PCSX2: a voice whose sustain reaches silence stops
        {
            voice.phase = Phase::Off;
            voice.sounding = false;
        }
        break;
    case Phase::Release:
        if (voice.level <= 0)
        {
            voice.phase = Phase::Off;
            voice.sounding = false;
        }
        break;
    case Phase::Off:
        break;
    }
    value = (value * voice.level) >> 15;

    voice.counter += std::min<uint32_t>(voice.pitch, 0x3FFFu);
    voice.pos += voice.counter >> 12;
    voice.counter &= 0xFFFu;
    if (voice.pos >= frames)
    {
        if (voice.loop && voice.loopStart < frames)
            voice.pos = voice.loopStart + (voice.pos - frames) % (frames - voice.loopStart);
        else
        {
            voice.sounding = false; // the end block: ENDX, and SYNTH_S's tick frees the voice
            voice.phase = Phase::Off;
        }
    }
    if (!voice.sounding)
    {
        voice.level = 0;
        // Released, or a one-shot that ended: SYNTH_S frees it. A keyed-on voice whose sustain
        // died stays allocated until its note-off.
        if (voice.state == 3u || voice.pos >= frames)
            voice.state = 0u;
    }
    return value;
}

void PS2AudioMixer::noteOutputTiming(int64_t nowNs, uint32_t frames)
{
    const uint64_t delivered = m_framesMixed.load(std::memory_order_relaxed); // before this block
    if (m_timingPrevNs != 0)
    {
        const int64_t gap = nowNs - m_timingPrevNs;
        atomicMax(m_timingMaxGapNs, gap);
        // The device asks for one period at a time and, on the low-latency shared path miniaudio
        // takes at the device's own rate, holds little more than that in reserve: a callback half a
        // period late has eaten most of the margin, and one a whole period late is a click. Count
        // the first kind (the first second is the stream settling in).
        const int64_t periodNs = m_sampleRate != 0u ? static_cast<int64_t>(m_timingPrevFrames) * 1000000000ll /
                                                          static_cast<int64_t>(m_sampleRate)
                                                    : 0;
        // Session 28: not for the pushed exclusive stream - it writes ~1 ms at a time with a deeper
        // queue; "output ran dry" is its click report.
        if (periodNs > 0 && gap * 2 > periodNs * 3 && nowNs - m_timingStartNs > 1000000000ll && !ps2wasapi::exclusiveActive())
        {
            m_lateCallbacks.fetch_add(1u, std::memory_order_relaxed);
            atomicMax(m_lateMaxGapNs, gap);
        }
    }
    m_timingPrevNs = nowNs;
    m_timingPrevFrames = frames;
    atomicMin(m_timingMinFrames, frames);
    atomicMax(m_timingMaxFrames, frames);
    if (m_timingStartNs == 0)
    {
        m_timingStartNs = nowNs;
        m_timingStartFrames = delivered;
    }
    const double deficit = static_cast<double>(nowNs - m_timingStartNs) * 1e-9 * static_cast<double>(m_sampleRate) -
                           static_cast<double>(delivered - m_timingStartFrames);
    const int64_t q = static_cast<int64_t>(std::llround(deficit * 16.0));
    atomicMin(m_timingDeficitMinQ, q);
    atomicMax(m_timingDeficitMaxQ, q);
}

void PS2AudioMixer::reportLateCallbacks()
{
    const int mmcss = m_mmcss.load(std::memory_order_acquire);
    static int s_mmcssReported = 0;
    if (mmcss != s_mmcssReported)
    {
        s_mmcssReported = mmcss;
        if (mmcss > 0)
            std::fprintf(stderr, "[audio] output thread registered with MMCSS (Pro Audio); the device asks for %u frames "
                                 "(%.2f ms) per callback\n",
                         m_lastCallbackFrames.load(std::memory_order_relaxed),
                         m_sampleRate != 0u ? 1000.0 * m_lastCallbackFrames.load(std::memory_order_relaxed) / m_sampleRate : 0.0);
        else if (mmcss < 0)
            std::fprintf(stderr, "[audio] output thread: MMCSS registration failed (error %lu)\n", m_mmcssError);
    }
    static std::chrono::steady_clock::time_point s_last{};
    const auto now = std::chrono::steady_clock::now();
    if (now - s_last < std::chrono::seconds(2))
        return;
    const uint64_t late = m_lateCallbacks.load(std::memory_order_relaxed);
    if (late == m_lateReported)
        return;
    s_last = now;
    std::fprintf(stderr, "[audio] %llu late device callback(s) (%llu in all), longest gap %.1f ms: a click is likely\n",
                 static_cast<unsigned long long>(late - m_lateReported), static_cast<unsigned long long>(late),
                 static_cast<double>(m_lateMaxGapNs.exchange(0, std::memory_order_relaxed)) * 1e-6);
    m_lateReported = late;
}

PS2AudioMixer::OutputTiming PS2AudioMixer::takeOutputTiming()
{
    OutputTiming timing;
    const double msPerQ = m_sampleRate != 0u ? 1000.0 / (16.0 * static_cast<double>(m_sampleRate)) : 0.0;
    timing.maxGapMs = static_cast<double>(m_timingMaxGapNs.exchange(0, std::memory_order_relaxed)) * 1e-6;
    timing.maxMixMs = static_cast<double>(m_timingMaxMixNs.exchange(0, std::memory_order_relaxed)) * 1e-6;
    const int64_t lo = m_timingDeficitMinQ.exchange(INT64_MAX, std::memory_order_relaxed);
    const int64_t hi = m_timingDeficitMaxQ.exchange(INT64_MIN, std::memory_order_relaxed);
    if (lo <= hi)
    {
        timing.deficitMinMs = static_cast<double>(lo) * msPerQ;
        timing.deficitMaxMs = static_cast<double>(hi) * msPerQ;
    }
    for (uint32_t i = 0; i < 9u; ++i)
        timing.stagePeak[i] = m_stagePeak[i].exchange(0.0f, std::memory_order_relaxed);
    timing.maxApplied = m_timingMaxApplied.exchange(0u, std::memory_order_relaxed);
    timing.maxPending = m_timingMaxPending.exchange(0u, std::memory_order_relaxed);
    timing.maxSegments = m_timingMaxSegments.exchange(0u, std::memory_order_relaxed);
    timing.minFrames = m_timingMinFrames.exchange(UINT32_MAX, std::memory_order_relaxed);
    timing.maxFrames = m_timingMaxFrames.exchange(0u, std::memory_order_relaxed);
    if (timing.minFrames == UINT32_MAX)
        timing.minFrames = 0u;
    return timing;
}

void PS2AudioMixer::takeCorePeaks(uint32_t &core0, uint32_t &core1)
{
    core0 = m_corePeak[0].exchange(0u, std::memory_order_relaxed);
    core1 = m_corePeak[1].exchange(0u, std::memory_order_relaxed);
}

// `frames` output frames from m_renderFrame on, with no command falling due inside them: the
// voices of both cores, core 0's input, then the two cores mixed as the SPU2 does (PCSX2
// spu2Mix / MixCore): each core clamps its voice sums to 16 bits, gates everything through MMIX,
// runs its effect unit on the wet sum and adds the return (x EVOL) to the dry; core 0's output,
// clamped and x MVOL, is core 1's external input (x AVOL); core 1's, clamped and x MVOL, is heard.
void PS2AudioMixer::renderSegment(int16_t *out, uint32_t frames, uint64_t firstFrame)
{
    constexpr uint32_t kChunk = 512u;
    int32_t busDry[2][kChunk * 2u];
    int32_t busWet[2][kChunk * 2u];
    int32_t input0[kChunk * 2u];
    uint32_t done = 0u;
    uint64_t clipped = 0u;
    float peak = 0.0f;
    while (done < frames)
    {
        const uint32_t count = std::min(kChunk, frames - done);
        const size_t busBytes = static_cast<size_t>(count) * 2u * sizeof(int32_t);
        for (uint32_t c = 0; c < 2u; ++c)
        {
            std::memset(busDry[c], 0, busBytes);
            std::memset(busWet[c], 0, busBytes);
        }
        std::memset(input0, 0, busBytes);

        for (uint32_t c = 0; c < 2u; ++c)
        {
            for (Voice &voice : m_voices[c])
            {
                if (!voice.sounding || voice.pcm == nullptr)
                    continue;
                int32_t *dry = voice.dry ? busDry[c] : nullptr;
                int32_t *wet = voice.wet ? busWet[c] : nullptr;
                for (uint32_t frame = 0; frame < count; ++frame)
                {
                    const int32_t value = voiceSample(voice);
                    const int32_t left = (value * voice.volLeft) >> 15;
                    const int32_t right = (value * voice.volRight) >> 15;
                    if (dry != nullptr)
                    {
                        dry[frame * 2u + 0u] += left;
                        dry[frame * 2u + 1u] += right;
                    }
                    if (wet != nullptr)
                    {
                        wet[frame * 2u + 0u] += left;
                        wet[frame * 2u + 1u] += right;
                    }
                    if (!voice.sounding)
                        break;
                }
            }
        }
        // Core 0's sound-data input: the .str chunks (raw PCM) ...
        for (InputChunk &chunk : m_inputs)
        {
            if (!chunk.active)
                continue;
            for (uint32_t frame = 0; frame < count; ++frame)
            {
                const uint32_t index = static_cast<uint32_t>(chunk.position);
                if (index >= chunk.frames)
                {
                    chunk.active = false;
                    break;
                }
                const int16_t *src = chunk.pcm + static_cast<size_t>(index) * chunk.channels;
                input0[frame * 2u + 0u] += src[0];
                input0[frame * 2u + 1u] += chunk.channels > 1u ? src[1] : src[0];
                chunk.position += chunk.step;
            }
            if (static_cast<uint32_t>(chunk.position) >= chunk.frames)
                chunk.active = false;
        }
        // ... and the movie's block transfer.
        {
            std::lock_guard<std::mutex> lock(m_pullMutex);
            if (m_pullSource != nullptr)
                m_pullSource(m_pullUser, input0, count, firstFrame + done);
        }

        const uint16_t mmix0 = m_mmix[0];
        const uint16_t mmix1 = m_mmix[1];
        auto gate = [](uint16_t mmix, uint16_t bit, int32_t value) { return (mmix & bit) != 0u ? value : 0; };
        float stagePeak[9] = {};
        auto note = [&](uint32_t stage, int32_t a, int32_t b)
        {
            const float v = static_cast<float>(std::max(std::abs(a), std::abs(b)));
            stagePeak[stage] = std::max(stagePeak[stage], v);
        };
        for (uint32_t frame = 0; frame < count; ++frame)
        {
            const uint32_t l = frame * 2u;
            const uint32_t r = l + 1u;
            note(0u, busDry[0][l], busDry[0][r]);
            note(1u, busWet[0][l], busWet[0][r]);
            note(2u, busDry[1][l], busDry[1][r]);
            note(3u, busWet[1][l], busWet[1][r]);
            const int32_t voiceDry0L = clamp16(busDry[0][l]), voiceDry0R = clamp16(busDry[0][r]);
            const int32_t voiceWet0L = clamp16(busWet[0][l]), voiceWet0R = clamp16(busWet[0][r]);
            const int32_t voiceDry1L = clamp16(busDry[1][l]), voiceDry1R = clamp16(busDry[1][r]);
            const int32_t voiceWet1L = clamp16(busWet[1][l]), voiceWet1R = clamp16(busWet[1][r]);

            int32_t sampleL = input0[l], sampleR = input0[r];
            {
                // softFX: core 0's wet voice mix (as the SPU2 writes it to sound RAM - clamped,
                // whatever MMIX does with it) in; its processed output is core 0's AutoDMA input.
                SoftFxStage &sfx = m_softFx;
                sfx.in[sfx.inCount][0] = static_cast<int16_t>(voiceWet0L);
                sfx.in[sfx.inCount][1] = static_cast<int16_t>(voiceWet0R);
                if (++sfx.inCount == 256u)
                {
                    sfx.process();
                    sfx.inCount = 0u;
                }
                const int16_t *processed = sfx.out[sfx.outRead & 1023u];
                ++sfx.outRead;
                note(8u, processed[0], processed[1]);
                sampleL += processed[0];
                sampleR += processed[1];
            }
            // ReadInput x InpVol (BVOL).
            const int32_t in0L = (clamp16(sampleL) * m_inputVol[0][0]) >> 15;
            const int32_t in0R = (clamp16(sampleR) * m_inputVol[0][1]) >> 15;

            // Core 0: its input and voices; nothing on its external input.
            int32_t dryL = gate(mmix0, 0x080u, in0L) + gate(mmix0, 0x800u, voiceDry0L);
            int32_t dryR = gate(mmix0, 0x040u, in0R) + gate(mmix0, 0x400u, voiceDry0R);
            int32_t wetL = gate(mmix0, 0x020u, in0L) + gate(mmix0, 0x200u, voiceWet0L);
            int32_t wetR = gate(mmix0, 0x010u, in0R) + gate(mmix0, 0x100u, voiceWet0R);
            int32_t fxL = 0, fxR = 0;
            if (m_effectsEnabled)
                m_reverb[0].process(wetL, wetR, fxL, fxR);
            note(5u, fxL, fxR);
            note(4u, dryL + fxL, dryR + fxR);
            // Ext = clamp(out0) x MVOL(core 0), then x AVOL(core 1).
            int32_t extL = (clamp16(dryL + fxL) * m_masterVol[0][0]) >> 15;
            int32_t extR = (clamp16(dryR + fxR) * m_masterVol[0][1]) >> 15;
            extL = (extL * m_externalVol[1][0]) >> 15;
            extR = (extR * m_externalVol[1][1]) >> 15;
            // Core 1: its voices, and core 0's output as its external input.
            dryL = gate(mmix1, 0x800u, voiceDry1L) + gate(mmix1, 0x008u, extL);
            dryR = gate(mmix1, 0x400u, voiceDry1R) + gate(mmix1, 0x004u, extR);
            wetL = gate(mmix1, 0x200u, voiceWet1L) + gate(mmix1, 0x002u, extL);
            wetR = gate(mmix1, 0x100u, voiceWet1R) + gate(mmix1, 0x001u, extR);
            fxL = fxR = 0;
            if (m_effectsEnabled)
                m_reverb[1].process(wetL, wetR, fxL, fxR);
            note(6u, fxL, fxR);
            const int32_t mixedL = dryL + fxL;
            const int32_t mixedR = dryR + fxR;
            note(7u, mixedL, mixedR);
            const int32_t mixed[2] = {mixedL, mixedR};
            for (uint32_t side = 0; side < 2u; ++side)
            {
                const int32_t value = mixed[side];
                const int32_t magnitude = value < 0 ? -value : value;
                if (static_cast<float>(magnitude) > peak)
                    peak = static_cast<float>(magnitude);
                if (magnitude > 32767)
                    ++clipped;
                // Out = clamp(out1) x MVOL(core 1): what the console's DAC gets.
                out[(done + frame) * 2u + side] = static_cast<int16_t>(clamp16((clamp16(value) * m_masterVol[1][side]) >> 15));
            }
        }
        for (uint32_t i = 0; i < 9u; ++i)
            atomicMax(m_stagePeak[i], stagePeak[i]);
        done += count;
    }
    if (clipped != 0u)
        m_clipped.fetch_add(clipped, std::memory_order_relaxed);
    atomicMax(m_peakLevel, peak);
}

void PS2AudioMixer::mix(int16_t *out, uint32_t frames)
{
    const int64_t enterNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch()).count();
    m_callbacks.fetch_add(1u, std::memory_order_relaxed);
#if defined(_WIN32)
    // miniaudio leaves its WASAPI thread at "highest" within the normal class unless asked
    // (raylib doesn't), and with about one 10 ms period of reserve a busy desktop - a game thread
    // spinning, the driver's threads, a wallpaper renderer - can hold it off long enough to click.
    // MMCSS moves it into the band the system reserves for audio. Once, on the thread itself.
    // PS2X_AUDIO_MMCSS=0 leaves it where miniaudio put it (the A/B).
    static const bool s_mmcssOn = !(std::getenv("PS2X_AUDIO_MMCSS") != nullptr && *std::getenv("PS2X_AUDIO_MMCSS") == '0');
    if (!m_testMode && s_mmcssOn && m_mmcss.load(std::memory_order_relaxed) == 0)
    {
        unsigned long taskIndex = 0;
        const bool ok = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex) != nullptr;
        m_mmcssError = ok ? 0ul : GetLastError();
        m_mmcss.store(ok ? 1 : -1, std::memory_order_release);
    }
#endif
    if (!m_testMode)
        noteOutputTiming(enterNs, frames);
    const uint64_t blockStart = m_framesMixed.load(std::memory_order_relaxed);
    drainRing();

    if (m_testTone)
    {
        applyDue(blockStart + frames);
        m_framesMixed.fetch_add(frames, std::memory_order_relaxed);
        m_lastCallbackFrames.store(frames, std::memory_order_relaxed);
        m_lastCallbackNs.store(enterNs, std::memory_order_relaxed);
        // Proves the output path end to end without needing the synth: 440 Hz, quiet.
        const double advance = 2.0 * 3.14159265358979323846 * 440.0 / static_cast<double>(m_sampleRate);
        for (uint32_t frame = 0; frame < frames; ++frame)
        {
            const int16_t value = static_cast<int16_t>(6000.0 * std::sin(m_testPhase));
            m_testPhase += advance;
            if (m_testPhase > 2.0 * 3.14159265358979323846)
                m_testPhase -= 2.0 * 3.14159265358979323846;
            out[frame * 2u + 0u] = value;
            out[frame * 2u + 1u] = value;
        }
        m_activeVoices.store(1u, std::memory_order_relaxed);
        return;
    }

    // Commands take effect on their own frame: the block is rendered in segments that end where
    // the next pending command falls due.
    atomicMax(m_timingMaxPending, m_pendingCount);
    uint64_t frame = blockStart;
    uint32_t done = 0u;
    uint32_t segments = 0u;
    while (done < frames)
    {
        applyDue(frame);
        uint32_t count = frames - done;
        const uint64_t next = nextDue();
        if (next > frame && next < frame + count)
            count = static_cast<uint32_t>(next - frame);
        renderSegment(out + static_cast<size_t>(done) * 2u, count, frame);
        frame += count;
        done += count;
        ++segments;
    }
    atomicMax(m_timingMaxSegments, segments);
    atomicMax(m_timingMaxApplied, m_appliedThisCallback);
    m_appliedThisCallback = 0u;
    m_framesMixed.store(blockStart + frames, std::memory_order_relaxed);
    m_lastCallbackFrames.store(frames, std::memory_order_relaxed);
    m_lastCallbackNs.store(enterNs, std::memory_order_relaxed);

    // The latency probe: 8 samples alternating +-half scale on its frame (or at once, if late).
    if (const uint64_t probe = m_probeFrame.load(std::memory_order_acquire); probe != 0u && probe < blockStart + frames)
    {
        uint32_t at = probe > blockStart ? static_cast<uint32_t>(probe - blockStart) : 0u;
        if (frames >= 8u && at + 8u > frames)
            at = frames - 8u;
        for (uint32_t i = 0; i < 8u && at + i < frames; ++i)
            out[(at + i) * 2u] = out[(at + i) * 2u + 1u] = static_cast<int16_t>((i & 1u) ? -16384 : 16384);
        m_probeFrame.store(0u, std::memory_order_release);
    }

    writeRecording(out, frames);
    uint32_t active = 0u;
    for (const auto &core : m_voices)
    {
        for (const Voice &voice : core)
            active += voice.sounding ? 1u : 0u;
    }
    m_activeVoices.store(active, std::memory_order_relaxed);
    atomicMax(m_peakVoices, active);
    if (!m_testMode)
        atomicMax(m_timingMaxMixNs, std::chrono::duration_cast<std::chrono::nanoseconds>(
                                        std::chrono::steady_clock::now().time_since_epoch()).count() - enterNs);
}

void PS2AudioMixer::resetForTest()
{
    for (auto &core : m_voices)
    {
        for (Voice &voice : core)
            voice = Voice{};
    }
    for (InputChunk &chunk : m_inputs)
        chunk = InputChunk{};
    m_pendingCount = 0u;
    m_readIndex.store(m_writeIndex.load());
    m_framesMixed.store(0u);
    m_reverb[0] = Spu2Reverb();
    m_reverb[1] = Spu2Reverb();
    m_mmix[0] = 0xFF0u;
    m_mmix[1] = 0xFFCu;
    m_masterVol[0][0] = m_masterVol[0][1] = m_masterVol[1][0] = m_masterVol[1][1] = 0x7FFE;
    m_inputVol[0][0] = m_inputVol[0][1] = 0x3FFF;
    m_inputVol[1][0] = m_inputVol[1][1] = 0;
    m_externalVol[0][0] = m_externalVol[0][1] = m_externalVol[1][0] = m_externalVol[1][1] = 0x7FFF;
    m_softFx = SoftFxStage{};
    m_effectsEnabled = true;
    m_gaussian = true;
    m_testMode = true;
    m_notesStolen.store(0u);
    m_clipped.store(0u);
    m_running.store(true, std::memory_order_release); // commands queue; no device is opened
}

void PS2AudioMixer::renderForTest(int16_t *out, uint32_t frames)
{
    mix(out, frames);
}

std::vector<int16_t> PS2AudioMixer::softFxForTest(uint32_t mode, const int32_t (&kBefore)[16], const int32_t (&k)[16],
                                                  const std::vector<int16_t> &in, uint32_t blocks)
{
    std::unique_ptr<SoftFxStage> stage(new SoftFxStage());
    stage->mode = mode;
    stage->running = true;
    std::memcpy(stage->kPrev, kBefore, sizeof(stage->kPrev));
    std::memcpy(stage->k, k, sizeof(stage->k));
    std::vector<int16_t> out;
    out.reserve(static_cast<size_t>(blocks) * 512u);
    for (uint32_t b = 0; b < blocks; ++b)
    {
        for (uint32_t i = 0; i < 256u; ++i)
            for (uint32_t side = 0; side < 2u; ++side)
            {
                const size_t at = (static_cast<size_t>(b) * 256u + i) * 2u + side;
                stage->in[i][side] = at < in.size() ? in[at] : static_cast<int16_t>(0);
            }
        const uint32_t first = stage->outWrite;
        stage->process();
        for (uint32_t i = 0; i < 256u; ++i)
        {
            out.push_back(stage->out[(first + i) & 1023u][0]);
            out.push_back(stage->out[(first + i) & 1023u][1]);
        }
    }
    return out;
}
