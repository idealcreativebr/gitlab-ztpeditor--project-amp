// PS2X_LATENCY_STATS - see runtime/ps2_latency.h (session 23).

#include "runtime/ps2_latency.h"
#include "runtime/ps2_host_settings.h"
#include "runtime/ps2_audio_mixer.h"
#include "runtime/ps2_audio_wasapi.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

namespace
{
    struct Stat
    {
        double sum = 0.0, min = 1e30, max = -1e30;
        uint64_t n = 0;
        void add(double v)
        {
            sum += v;
            min = std::min(min, v);
            max = std::max(max, v);
            ++n;
        }
        double avg() const { return n != 0u ? sum / static_cast<double>(n) : 0.0; }
    };

    std::mutex g_mutex;
    // Guest VBlank times by tick (EE thread writes, main thread reads).
    constexpr uint32_t kRing = 128u;
    std::atomic<int64_t> g_vblankNs[kRing];
    std::atomic<uint64_t> g_vblankTick[kRing];
    std::atomic<int64_t> g_lastVblankNs{0};
    std::atomic<int64_t> g_lastPollNs{0};
    std::atomic<bool> g_flippedThisFrame{false};
    std::atomic<uint64_t> g_flipCount{0};
    std::atomic<uint64_t> g_lastTick{0}, g_flipTick{0};
    std::atomic<int64_t> g_flipNs{0};
    Stat g_flipPhase;
    std::string g_deferred; // main thread only
    uint64_t g_repeats = 0, g_skips = 0, g_late = 0;
    int64_t g_stageNs[latency::kStages]{};
    Stat g_stage[latency::kStages];

    // Window accumulators (under g_mutex).
    Stat g_readPhase, g_readAge, g_toSwap, g_swapCall, g_toScanout, g_swapToScanout;
    uint64_t g_reads = 0, g_polls = 0, g_vblanks = 0, g_presents = 0;
    uint64_t g_readFrames = 0;       // VBlank intervals that saw at least one read
    uint64_t g_lastReadFrame = ~0ull;
    double g_audioBufferedMs = -1.0, g_audioPeriodMs = 0.0;
    std::string g_audioPath;
    int64_t g_windowStart = 0;
    // The audio probe: when the pending blip was scheduled (0 = none pending).
    std::atomic<int64_t> g_probeSentNs{0};
    Stat g_probe;
    uint64_t g_probeLost = 0;

    void probeHeard(int64_t engineNs)
    {
        const int64_t sent = g_probeSentNs.exchange(0, std::memory_order_acq_rel);
        if (sent == 0)
            return;
        std::lock_guard<std::mutex> lock(g_mutex);
        g_probe.add(static_cast<double>(engineNs - sent) * 1e-6);
    }
    // Look-ahead histograms: note-ons and CC 7 (track volume) - buckets 0, 1-9, 10-19, 20-39, 40-79,
    // 80-159, 160+ ms.
    constexpr int kBuckets = 7;
    uint64_t g_noteAhead[kBuckets]{}, g_ccAhead[kBuckets]{};
    int bucketOf(uint32_t ms)
    {
        return ms == 0u ? 0 : ms < 10u ? 1 : ms < 20u ? 2 : ms < 40u ? 3 : ms < 80u ? 4 : ms < 160u ? 5 : 6;
    }
    std::string histogram(const uint64_t *h)
    {
        std::string s;
        for (int i = 0; i < kBuckets; ++i)
            s += (i ? "/" : "") + std::to_string(h[i]);
        return s;
    }
}

namespace latency
{
    bool on()
    {
        static const bool s_on = []()
        {
            const char *value = std::getenv("PS2X_LATENCY_STATS");
            return value != nullptr && *value != 0 && *value != '0';
        }();
        return s_on;
    }

    int64_t nowNs()
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }

    void vblank(uint64_t tick)
    {
        const int64_t t = nowNs();
        g_vblankNs[tick % kRing].store(t, std::memory_order_relaxed);
        g_vblankTick[tick % kRing].store(tick, std::memory_order_release);
        g_lastVblankNs.store(t, std::memory_order_release);
        g_lastTick.store(tick, std::memory_order_release);
        g_flippedThisFrame.store(false, std::memory_order_relaxed);
        hostLoopWake();
        if (!on())
            return;
        std::lock_guard<std::mutex> lock(g_mutex);
        ++g_vblanks;
    }

    void dispfbWrite()
    {
        if (g_flippedThisFrame.exchange(true, std::memory_order_relaxed))
            return;
        const int64_t t = nowNs();
        g_flipNs.store(t, std::memory_order_relaxed);
        g_flipTick.store(g_lastTick.load(std::memory_order_acquire), std::memory_order_release);
        g_flipCount.fetch_add(1u, std::memory_order_release);
        hostLoopWake();
        if (!on())
            return;
        const int64_t vb = g_lastVblankNs.load(std::memory_order_acquire);
        std::lock_guard<std::mutex> lock(g_mutex);
        if (vb != 0)
            g_flipPhase.add(static_cast<double>(t - vb) * 1e-6);
    }

    int64_t vblankTimeNs(uint64_t tick)
    {
        if (g_vblankTick[tick % kRing].load(std::memory_order_acquire) != tick)
            return 0;
        return g_vblankNs[tick % kRing].load(std::memory_order_relaxed);
    }

    uint64_t flipCount()
    {
        return g_flipCount.load(std::memory_order_acquire);
    }

    uint64_t lastFlipTick()
    {
        return g_flipTick.load(std::memory_order_acquire);
    }

    int64_t lastFlipNs()
    {
        return g_flipNs.load(std::memory_order_acquire);
    }

    void padPoll()
    {
        if (!on())
            return;
        g_lastPollNs.store(nowNs(), std::memory_order_release);
        std::lock_guard<std::mutex> lock(g_mutex);
        ++g_polls;
    }

    void padRead()
    {
        if (!on())
            return;
        const int64_t t = nowNs();
        const int64_t vb = g_lastVblankNs.load(std::memory_order_acquire);
        const int64_t poll = g_lastPollNs.load(std::memory_order_acquire);
        std::lock_guard<std::mutex> lock(g_mutex);
        ++g_reads;
        if (vb != 0)
        {
            g_readPhase.add(static_cast<double>(t - vb) * 1e-6);
            const uint64_t frame = static_cast<uint64_t>(vb);
            if (frame != g_lastReadFrame)
            {
                g_lastReadFrame = frame;
                ++g_readFrames;
            }
        }
        if (poll != 0)
            g_readAge.add(static_cast<double>(t - poll) * 1e-6);
    }

    void present(uint64_t tick, int64_t swapBeginNs, int64_t swapEndNs)
    {
        if (!on())
            return;
        int64_t vbNs = 0;
        if (g_vblankTick[tick % kRing].load(std::memory_order_acquire) == tick)
            vbNs = g_vblankNs[tick % kRing].load(std::memory_order_relaxed);
        // The display refresh that starts scanning this frame out: the first compositor vblank after
        // the swap was submitted (a flip is taken at a vblank). With composition (a window) the
        // compositor needs one more refresh; that is reported separately, not added here.
        int64_t vblankNs = 0, periodNs = 0, scanoutNs = 0;
        if (hostCompositorVblank(vblankNs, periodNs) && periodNs > 0)
        {
            int64_t k = (swapEndNs - vblankNs + periodNs - 1) / periodNs;
            if (k < 0)
                k = 0;
            scanoutNs = vblankNs + k * periodNs;
        }
        std::lock_guard<std::mutex> lock(g_mutex);
        ++g_presents;
        // Pacing: a tick shown twice or never, and a frame that reached a later refresh than its lead
        // allows (a missed refresh - with direct flip, what the eye sees as a stutter).
        static uint64_t s_prevTick = 0;
        if (s_prevTick != 0u)
        {
            if (tick == s_prevTick)
                ++g_repeats;
            else if (tick > s_prevTick + 1u)
                g_skips += tick - s_prevTick - 1u;
        }
        s_prevTick = tick;
        const int64_t lead = hostDisplayPresentLeadNs();
        if (scanoutNs != 0 && vbNs != 0 && lead > 0 && scanoutNs - vbNs > lead + 1500000)
            ++g_late;
        g_swapCall.add(static_cast<double>(swapEndNs - swapBeginNs) * 1e-6);
        if (vbNs != 0)
            g_toSwap.add(static_cast<double>(swapBeginNs - vbNs) * 1e-6);
        if (scanoutNs != 0)
        {
            g_swapToScanout.add(static_cast<double>(scanoutNs - swapEndNs) * 1e-6);
            if (vbNs != 0)
                g_toScanout.add(static_cast<double>(scanoutNs - vbNs) * 1e-6);
        }
    }

    void audioOutput(double bufferedMs, double enginePeriodMs, const char *path)
    {
        if (!on())
            return;
        std::lock_guard<std::mutex> lock(g_mutex);
        g_audioBufferedMs = bufferedMs;
        g_audioPeriodMs = enginePeriodMs;
        g_audioPath = path != nullptr ? path : "";
    }

    void midiEvent(uint8_t status, uint8_t data1, uint8_t data2, uint32_t delayMs)
    {
        if (!on())
            return;
        const uint8_t kind = status & 0xF0u;
        std::lock_guard<std::mutex> lock(g_mutex);
        if (kind == 0x90u && data2 != 0u)
            ++g_noteAhead[bucketOf(delayMs)];
        else if (kind == 0xB0u && data1 == 7u)
            ++g_ccAhead[bucketOf(delayMs)];
    }

    void deferPrint(const char *format, ...)
    {
        char buffer[1024];
        va_list args;
        va_start(args, format);
        std::vsnprintf(buffer, sizeof(buffer), format, args);
        va_end(args);
        g_deferred += buffer;
    }

    void flushDeferred()
    {
        if (g_deferred.empty())
            return;
        std::fputs(g_deferred.c_str(), stderr);
        g_deferred.clear();
    }

    void stage(int index)
    {
        if (on() && index >= 0 && index < kStages)
            g_stageNs[index] = nowNs();
    }

    void stagesDone(uint64_t tick)
    {
        if (!on())
            return;
        const int64_t vb = vblankTimeNs(tick);
        if (vb == 0)
            return;
        std::lock_guard<std::mutex> lock(g_mutex);
        for (int i = 0; i < kStages; ++i)
            if (g_stageNs[i] != 0)
                g_stage[i].add(static_cast<double>(g_stageNs[i] - vb) * 1e-6);
        std::memset(g_stageNs, 0, sizeof(g_stageNs));
    }

    void audioProbeTick()
    {
        static const bool s_on = []()
        {
            const char *value = std::getenv("PS2X_LATENCY_AUDIO_PROBE");
            return value != nullptr && *value != 0 && *value != '0';
        }();
        if (!s_on)
            return;
        static bool s_started = false;
        if (!s_started)
        {
            s_started = true;
            ps2wasapi::startLoopbackProbe(&probeHeard);
        }
        static int64_t s_last = 0;
        const int64_t t = nowNs();
        if (t - s_last < 1000000000ll)
            return;
        s_last = t;
        if (g_probeSentNs.load(std::memory_order_acquire) != 0)
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            ++g_probeLost;
        }
        g_probeSentNs.store(t, std::memory_order_release);
        ps2AudioMixer().injectProbe(std::max<uint64_t>(1u, ps2AudioMixer().framesNow()));
    }

    void report()
    {
        if (!on())
            return;
        const int64_t t = nowNs();
        std::lock_guard<std::mutex> lock(g_mutex);
        if (g_windowStart == 0)
            g_windowStart = t;
        if (t - g_windowStart < 2000000000ll)
            return;
        const double frames = std::max<double>(1.0, static_cast<double>(g_vblanks));
        char audio[160] = "";
        if (g_audioBufferedMs >= 0.0)
            std::snprintf(audio, sizeof(audio), " | audio: %s, %.1f ms from schedule to speaker (period %.2f ms)",
                          g_audioPath.c_str(), g_audioBufferedMs, g_audioPeriodMs);
        std::fprintf(stderr,
                     "[latency] pad: %.2f reads/frame at +%.2f ms after VBlank (%.2f..%.2f), sample age at read %.1f ms (max %.1f), %.2f polls/frame"
                     " | video: VBlank->swap %.1f ms (max %.1f), swap call %.2f ms, swap->refresh %.1f ms, VBlank->scanout %.1f ms (%.1f..%.1f), %.2f presents/frame, repeat %llu skip %llu late %llu%s\n",
                     static_cast<double>(g_reads) / frames, g_readPhase.avg(), g_readPhase.n ? g_readPhase.min : 0.0,
                     g_readPhase.n ? g_readPhase.max : 0.0, g_readAge.avg(), g_readAge.n ? g_readAge.max : 0.0,
                     static_cast<double>(g_polls) / frames, g_toSwap.avg(), g_toSwap.n ? g_toSwap.max : 0.0, g_swapCall.avg(),
                     g_swapToScanout.avg(), g_toScanout.avg(), g_toScanout.n ? g_toScanout.min : 0.0,
                     g_toScanout.n ? g_toScanout.max : 0.0, static_cast<double>(g_presents) / frames,
                     static_cast<unsigned long long>(g_repeats), static_cast<unsigned long long>(g_skips),
                     static_cast<unsigned long long>(g_late), audio);
        g_repeats = g_skips = g_late = 0;
        if (g_noteAhead[0] + g_noteAhead[1] + g_noteAhead[2] + g_noteAhead[3] + g_noteAhead[4] + g_noteAhead[5] + g_noteAhead[6] != 0u)
            std::fprintf(stderr, "[latency] synth look-ahead (0/1-9/10-19/20-39/40-79/80-159/160+ ms): note-ons %s, CC7 %s\n",
                         histogram(g_noteAhead).c_str(), histogram(g_ccAhead).c_str());
        if (g_probe.n != 0u || g_probeLost != 0u)
            std::fprintf(stderr, "[latency] audio probe: schedule -> device engine %.1f ms (%.1f..%.1f, %llu heard, %llu missed)\n",
                         g_probe.avg(), g_probe.n ? g_probe.min : 0.0, g_probe.n ? g_probe.max : 0.0,
                         static_cast<unsigned long long>(g_probe.n), static_cast<unsigned long long>(g_probeLost));
        g_probe = Stat{};
        g_probeLost = 0;
        if (g_flipPhase.n != 0u)
            std::fprintf(stderr, "[latency] flip (DISPFB) at +%.2f ms after VBlank (%.2f..%.2f), %llu flips | present lead %.2f ms | DWM grid %.2f ms after the real vblank\n",
                         g_flipPhase.avg(), g_flipPhase.min, g_flipPhase.max, static_cast<unsigned long long>(g_flipPhase.n),
                         static_cast<double>(hostDisplayPresentLeadNs()) * 1e-6, hostVblankPhaseDiffMs());
        g_flipPhase = Stat{};
        if (g_stage[kStages - 1].n != 0u)
        {
            static const char *kNames[kStages] = {"flip seen", "pre-upload", "uploaded", "drawn", "fence", "swapped"};
            std::string text;
            for (int i = 0; i < kStages; ++i)
            {
                char part[64];
                std::snprintf(part, sizeof(part), "%s%s %.2f/%.2f", i ? " | " : "", kNames[i], g_stage[i].avg(),
                              g_stage[i].n ? g_stage[i].max : 0.0);
                text += part;
            }
            std::fprintf(stderr, "[latency] present stages, ms after VBlank (avg/max): %s\n", text.c_str());
        }
        for (Stat &s : g_stage)
            s = Stat{};
        std::memset(g_noteAhead, 0, sizeof(g_noteAhead));
        std::memset(g_ccAhead, 0, sizeof(g_ccAhead));
        g_readPhase = g_readAge = g_toSwap = g_swapCall = g_toScanout = g_swapToScanout = Stat{};
        g_reads = g_polls = g_vblanks = g_presents = g_readFrames = 0;
        g_windowStart = t;
    }
}
