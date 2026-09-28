#include "runtime/ps2_stream_audio.h"

#include "runtime/ps2_audio_mixer.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace
{
    // How far ahead of the mixer's current position the first chunk of a stream is scheduled.
    // Enough to absorb the gap between the guest submitting and the callback running, small
    // enough not to be heard as latency on narration.
    constexpr uint64_t kStartLeadFrames = 2048u;

    // Session 21: no gain of our own any more. The stream is core 0's sound-data input and is
    // heard at BVOL - the register softFX 'o' writes (0x3FFF = one half, as on the console) - which
    // the mixer now applies. The old fixed 0.55 x 'o' was a guess that left narration and the song
    // previews ~5 dB under the console.

    bool streamAudioDisabled()
    {
        static const bool s_off = []()
        {
            const char *value = std::getenv("PS2X_STREAM_OFF");
            return value != nullptr && *value != 0 && *value != '0';
        }();
        return s_off;
    }
}

PS2StreamAudio &ps2StreamAudio()
{
    static PS2StreamAudio s_instance;
    return s_instance;
}

void PS2StreamAudio::endOfStream()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_playing)
        ++m_stats.streams;
    // Only the schedule resets. The audio already handed to the mixer keeps playing out of the
    // ring - the guest's stream ends when the FILE ends, which is earlier than the sound.
    m_playing = false;
    m_inputFrames = 0;
    m_partialBytes = 0u; // a unit split across the end of one clip must not start the next
}

void PS2StreamAudio::push(const uint8_t *pcm, uint32_t bytes)
{
    if (pcm == nullptr || bytes < 2u)
    {
        endOfStream();
        return;
    }
    if (streamAudioDisabled())
        return;

    PS2AudioMixer &mixer = ps2AudioMixer();
    if (!mixer.running())
        return;

    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_running || m_mode != 1u)
    {
        // softFX is stopped or doing something other than stream playback: the module would not
        // consume this, so neither do we (4 #151).
        m_partialBytes = 0u;
        return;
    }
    if (m_ring.empty())
        m_ring.resize(kRingSamples);

    // Whole 1024-byte units only (256 L samples, then 256 R): a tail waits in m_partial. The EE
    // submits 12 or 16 KB, and every `.str` checked is a whole number of units, so in practice
    // this only ever joins nothing - but a split unit would otherwise swap the channels for good.
    const uint32_t available = m_partialBytes + bytes;
    const uint32_t units = available / kUnitBytes;
    const uint32_t frames = units * (kUnitBytes / 4u);   // 256 stereo frames per unit
    if (frames == 0u)
    {
        std::memcpy(m_partial + m_partialBytes, pcm, bytes);
        m_partialBytes += bytes;
        return;
    }

    // Deinterleave into the ring as L R L R, wrapping. A chunk that would straddle the end is
    // placed at the start instead of being split: the mixer voice needs one contiguous run.
    const size_t samples = static_cast<size_t>(frames) * 2u;
    if (m_write + samples > m_ring.size())
        m_write = 0;
    int16_t *dst = m_ring.data() + m_write;
    uint8_t unit[kUnitBytes];
    uint32_t consumed = 0;   // bytes of `pcm` used
    for (uint32_t u = 0; u < units; ++u)
    {
        const uint8_t *src;
        if (u == 0u && m_partialBytes != 0u)
        {
            std::memcpy(unit, m_partial, m_partialBytes);
            std::memcpy(unit + m_partialBytes, pcm, kUnitBytes - m_partialBytes);
            consumed = kUnitBytes - m_partialBytes;
            m_partialBytes = 0u;
            src = unit;
        }
        else
        {
            src = pcm + consumed;
            consumed += kUnitBytes;
        }
        int16_t left[256];
        int16_t right[256];
        std::memcpy(left, src, sizeof(left));
        std::memcpy(right, src + sizeof(left), sizeof(right));
        int16_t *out = dst + static_cast<size_t>(u) * 512u;
        for (uint32_t i = 0; i < 256u; ++i)
        {
            out[2u * i] = left[i];
            out[2u * i + 1u] = right[i];
        }
    }
    if (consumed < bytes)
    {
        m_partialBytes = bytes - consumed;
        std::memcpy(m_partial, pcm + consumed, m_partialBytes);
    }
    m_write += samples;

    const uint32_t outRate = mixer.sampleRate();
    const uint32_t inRate = (m_inputRate != 0u) ? m_inputRate : 48000u;

    if (!m_playing)
    {
        m_playing = true;
        m_baseFrame = mixer.framesMixed() + kStartLeadFrames;
        m_inputFrames = 0;
    }

    // Exact schedule: the chunk starts at the output frame corresponding to all the input frames
    // before it. Derived from the running input total each time rather than accumulated, so the
    // boundaries stay sample-accurate however the 22050 -> 48000 ratio falls.
    const uint64_t due =
        m_baseFrame + static_cast<uint64_t>((m_inputFrames * static_cast<uint64_t>(outRate)) / inRate);

    PS2AudioMixer::NoteRequest request;
    request.pcm = dst;
    request.frames = frames;
    request.pcmChannels = 2u;
    request.inputStep = static_cast<double>(inRate) / static_cast<double>(outRate);
    request.loop = false;
    request.dueFrame = due;
    // Not a voice: SOFTFX_S.IRX feeds core 0's sound-data input (sceSdBlockTrans on core 0), so
    // it is heard at BVOL, and MMIX's input bits - softFX 'm' - decide whether it reaches the dry
    // path, the effect, or both.
    request.coreInput = true;

    const int32_t voice = mixer.noteOn(request);
    if (voice < 0)
        ++m_stats.dropped;
    else
    {
        // Remember it so a stop can cut it. Chunks are ~2-85 ms and at most ~320 ms is ever ahead
        // (the softFX ring), so the last 256 handles cover everything still playing or pending.
        m_voices.push_back(voice);
        if (m_voices.size() > 256u)
            m_voices.erase(m_voices.begin(), m_voices.begin() + 64);
    }

    m_inputFrames += frames;
    ++m_stats.chunks;
    m_stats.bytes += bytes;
    m_stats.ringUsed = static_cast<uint32_t>(m_write);
}

// Cut everything this stream handed to the mixer - playing or still scheduled - and start the next
// clip on a fresh schedule.
void PS2StreamAudio::cutLocked()
{
    PS2AudioMixer &mixer = ps2AudioMixer();
    for (const int32_t voice : m_voices)
        mixer.noteOff(voice, 0u);
    m_voices.clear();
    m_playing = false;
    m_inputFrames = 0;
    m_partialBytes = 0u;
}

void PS2StreamAudio::setRunning(bool running)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!running && m_running)
        cutLocked(); // 'g': the module stops consuming its ring, so nothing queued is heard
    m_running = running;
}

void PS2StreamAudio::setMode(uint32_t mode)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (mode != 1u && m_mode == 1u)
        cutLocked(); // another effect replaces the stream player
    m_mode = mode;
}

PS2StreamAudio::Stats PS2StreamAudio::stats() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_stats;
}
