#include "runtime/ee_scheduler.h"
#include "runtime/ps2_perf_report.h"
#include "runtime/ps2_capture.h"

#include "ps2_log.h"
#include "ps2_runtime_macros.h"
#include "runtime/ps2_host_settings.h"
#include "runtime/ps2_latency.h"
#include "runtime/ps2_cheats.h"
#include "ps2_fpu_host.h"
#include "runtime/ps2_video_timeline.h"
#include "runtime/ps2_guest_clock.h"

#include <algorithm>
#include <cassert>
#include <cmath>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <stdexcept>

namespace
{
    constexpr int KE_OK = 0;
    constexpr int KE_ERROR = -1;
    constexpr int KE_ILLEGAL_PRIORITY = -403;
    constexpr int KE_ILLEGAL_THID = -406;
    constexpr int KE_UNKNOWN_THID = -407;
    constexpr int KE_UNKNOWN_SEMID = -408;
    constexpr int KE_UNKNOWN_EVFID = -409;
    constexpr int KE_DORMANT = -413;
    constexpr int KE_NOT_DORMANT = -414;
    constexpr int KE_NOT_SUSPEND = -415;
    constexpr int KE_NOT_WAIT = -416;
    constexpr int KE_RELEASE_WAIT = -418;
    constexpr int KE_SEMA_ZERO = -419;
    constexpr int KE_SEMA_OVF = -420;
    constexpr int KE_EVF_COND = -421;
    constexpr int KE_WAIT_DELETE = -425;

    constexpr uint32_t WEF_OR = 0x01u;
    constexpr uint32_t WEF_CLEAR = 0x10u;
    constexpr uint32_t WEF_CLEAR_ALL = 0x20u;
    // Session 34: the VBlank period comes from the frame_rate setting (hostGuestFramePeriodNs: 16.667 ms,
    // or the PS2's 1001/60000 s) - read at each VBlank, with the EE cycles it spans (294.912 MHz).
    constexpr auto kVBlankDuration = std::chrono::microseconds(500);
    constexpr uint64_t kAlarmTickMicroseconds = 64u;
    constexpr uint32_t kDebugPublishDispatchInterval = 4096u;

    constexpr uint64_t microsecondsToEeCycles(uint64_t microseconds)
    {
        return (microseconds * EeScheduler::kEeClockHz + 999999ull) / 1000000ull;
    }

    std::chrono::nanoseconds eeCyclesToHostDuration(uint64_t cycles)
    {
        constexpr uint64_t kNanosecondsPerSecond = 1000000000ull;
        const uint64_t wholeSeconds = cycles / EeScheduler::kEeClockHz;
        const uint64_t remainingCycles = cycles % EeScheduler::kEeClockHz;
        const uint64_t remainingNanoseconds = (remainingCycles * kNanosecondsPerSecond + EeScheduler::kEeClockHz - 1u) / EeScheduler::kEeClockHz;
        return std::chrono::seconds(wholeSeconds) + std::chrono::nanoseconds(remainingNanoseconds);
    }

    uint64_t vblankPeriodCycles(int64_t periodNs)
    {
        return (static_cast<uint64_t>(periodNs) * EeScheduler::kEeClockHz + 500000000ull) / 1000000000ull;
    }

    // The guest time the VBlanks so far add up to (ps2GuestTimeMicroseconds), ns. EE thread writes.
    std::atomic<uint64_t> g_guestTimeNs{0};
    constexpr uint64_t kVBlankDurationCycles = microsecondsToEeCycles(500u);

    // PS2X_UNCAPPED=1 (measurement only, session 16): VBlank's host-time half of the gate is
    // always already due, so a vsync fires as soon as the EE's cycle count reaches it - the
    // game runs as fast as the host can compute it (audio and wall-clock timers do not follow).
    // It answers "how far past 60 fps are we", which the 60 Hz ladder hides. Not the
    // `time_point{}` sentinel processDueDeadlines uses for "no pacing deadline".
    const bool g_uncapped = []()
    {
        const char *value = std::getenv("PS2X_UNCAPPED");
        return value != nullptr && *value != 0 && *value != '0';
    }();

    // Session 24: the boot behind the launcher, uncapped the same way while it is hidden (ps2EeSetTurbo).
    // Harmonix's start-up is ~10 s of real time on our clock - a 1024-bit modular exponentiation that
    // the 32-cycles-per-loop charge makes ~3.5 s, the loading screen, the memory card check, the sound
    // banks - and ~1.5 s at host speed. Silent and unseen until the title, where the clock goes back to
    // real time from that moment (g_turboEnded re-anchors the VBlank ladder).
    std::atomic<bool> g_turbo{false};
    std::atomic<bool> g_turboEnded{false};
    bool turbo()
    {
        return g_turbo.load(std::memory_order_relaxed);
    }

    // PS2X_VBLANK_STATS=1 (diag, session 16): every ~2 s, how late VBlankStart fired against its
    // 60 Hz host deadline, and the host-time gaps between consecutive VBlanks - short gaps are the
    // ladder catching up after a late one (a burst of frames), long gaps are stalls. Both are
    // what the user hears as music timing wobble and sees as stutter.
    // Read on first use, not at static initialisation: --diagnostics sets the variable in main().
    bool vblankStatsOn()
    {
        static const bool s_on = []()
        {
            const char *value = std::getenv("PS2X_VBLANK_STATS");
            return value != nullptr && *value != 0 && *value != '0';
        }();
        return s_on;
    }
    struct VBlankStats
    {
        std::chrono::steady_clock::time_point windowStart{}, last{};
        uint32_t count = 0, late2 = 0, late8 = 0, late17 = 0, gapShort = 0, gapLong = 0;
        double maxLateMs = 0.0, maxGapMs = 0.0;
    };
    VBlankStats g_vblank;

    // The guest's clock against the host's (session 22): the EE cycle count is the game's time base
    // - COP0 Count, which Amplitude's online ClockSyncTask samples against the server's world timer -
    // so it must keep up with real time. With PS2X_VBLANK_STATS, `[clock]` every 2 s.
    std::chrono::steady_clock::time_point g_eeStartWall{};

    void noteVBlank(std::chrono::steady_clock::time_point hostDeadline)
    {
        const auto now = std::chrono::steady_clock::now();
        if (g_vblank.windowStart.time_since_epoch().count() == 0)
            g_vblank.windowStart = now;
        // The boot's first VBlanks have no real host deadline (the epoch, or a period after it): not
        // "25 hours late". Anything over 10 s is that, not lateness.
        double late = hostDeadline.time_since_epoch().count() != 0
                          ? std::chrono::duration<double, std::milli>(now - hostDeadline).count()
                          : 0.0;
        if (late > 10000.0)
            late = 0.0;
        capture::vblank(late);
        ++g_vblank.count;
        g_vblank.late2 += late > 2.0;
        g_vblank.late8 += late > 8.0;
        g_vblank.late17 += late > 17.0;
        g_vblank.maxLateMs = std::max(g_vblank.maxLateMs, late);
        if (g_vblank.last.time_since_epoch().count() != 0)
        {
            const double gap = std::chrono::duration<double, std::milli>(now - g_vblank.last).count();
            g_vblank.gapShort += gap < 8.0;
            g_vblank.gapLong += gap > 25.0;
            g_vblank.maxGapMs = std::max(g_vblank.maxGapMs, gap);
        }
        g_vblank.last = now;
        const double window = std::chrono::duration<double, std::milli>(now - g_vblank.windowStart).count();
        if (window >= 2000.0)
        {
            std::fprintf(stderr, "[vblank] %u in %.0fms | late >2ms=%u >8ms=%u >17ms=%u max=%.1fms | gaps <8ms=%u >25ms=%u max=%.1fms\n",
                         g_vblank.count, window, g_vblank.late2, g_vblank.late8, g_vblank.late17, g_vblank.maxLateMs,
                         g_vblank.gapShort, g_vblank.gapLong, g_vblank.maxGapMs);
            perfreport::addVblank(g_vblank.count, g_vblank.late8, g_vblank.late17, g_vblank.maxLateMs);
            const auto last = g_vblank.last;
            g_vblank = VBlankStats{};
            g_vblank.windowStart = now;
            g_vblank.last = last;
        }
    }

    // Real-time VBlank (4 #152): how late a VBlankStart may get on the host clock before it is
    // delivered regardless of the EE's cycle count. Normal gameplay runs <= 2 ms late.
    constexpr auto kVBlankLagTolerance = std::chrono::milliseconds(4);
    // How far the cycle count may trail the wall clock between VBlanks (half a millisecond).
    constexpr uint64_t kEeLagToleranceCycles = EeScheduler::kEeClockHz / 2000u;
    bool realtimeVBlankConfigured()
    {
        static const bool s_on = []()
        {
            const char *strict = std::getenv("PS2X_VBLANK_STRICT");
            if (strict != nullptr && *strict != 0 && *strict != '0')
                return false;
            return !g_uncapped; // uncapped runs have no wall-clock VBlank to keep up with
        }();
        return s_on;
    }
    bool realtimeVBlank()
    {
        return realtimeVBlankConfigured() && !turbo(); // nor has the boot's turbo
    }

    std::chrono::steady_clock::time_point vblankHostDeadline(std::chrono::steady_clock::time_point previous,
                                                             std::chrono::nanoseconds period)
    {
        if (g_uncapped || turbo())
        {
            return std::chrono::steady_clock::time_point{} + std::chrono::nanoseconds(1);
        }
        return previous + period;
    }
    constexpr uint64_t kAlarmTickCycles = microsecondsToEeCycles(kAlarmTickMicroseconds);

    template <typename Map>
    int allocatePositiveId(int &nextId, const Map &objects)
    {
        const int first = std::max(1, nextId);
        int candidate = first;
        do
        {
            if (!objects.contains(candidate))
            {
                nextId = (candidate == std::numeric_limits<int>::max()) ? 1 : candidate + 1;
                return candidate;
            }
            candidate = (candidate == std::numeric_limits<int>::max()) ? 1 : candidate + 1;
        } while (candidate != first);
        return 0;
    }
}

void ps2EeSetTurbo(bool on)
{
    if (g_uncapped)
        return;
    const bool was = g_turbo.exchange(on, std::memory_order_acq_rel);
    if (was && !on)
        g_turboEnded.store(true, std::memory_order_release);
}

bool ps2EeTurbo()
{
    return turbo();
}

EeScheduler::EeScheduler(PS2Runtime &runtime)
    : m_runtime(runtime)
{
    // PS2X_SPIN_SKIP=0/1. Default on only in uncapped (measurement) runs: there the skip is what
    // makes "fps past 60" measure work instead of spin. In paced play a skipped spin would just
    // sleep in processDueDeadlines until the VBlank's host time - fine for the vsync wait, but a
    // spin on a word a host thread writes without posting an event would then see it late.
    const char *value = std::getenv("PS2X_SPIN_SKIP");
    m_spinSkip = (value != nullptr && *value != 0) ? (*value != '0') : g_uncapped;
}

EeScheduler::~EeScheduler()
{
    requestStop();
    if (m_vblankPacer.joinable())
        m_vblankPacer.join();
}

void EeScheduler::reset(uint8_t *rdram, const R5900Context &mainContext)
{
    m_executorThread = std::this_thread::get_id();
    m_rdram = rdram;
    m_readyQueues = {};
    m_threads.clear();
    m_semaphores.clear();
    m_eventFlags.clear();
    m_alarms.clear();
    m_intcHandlers.clear();
    m_dmacHandlers.clear();
    m_nextThreadId = kFirstThreadId;
    m_nextInvocationThreadId = -1;
    m_nextSemaphoreId = 1;
    m_nextEventFlagId = 1;
    m_nextAlarmId = 1;
    m_nextIntcHandlerId = 1;
    m_nextDmacHandlerId = 1;
    m_intcHeadOrder = 0;
    m_intcTailOrder = 1000;
    m_dmacHeadOrder = 0;
    m_dmacTailOrder = 1000;
    m_enabledIntcMask = 0xFFFFFFFFu;
    m_enabledDmacMask = 0xFFFFFFFFu;
    m_pendingDmacMask = 0u;
    m_currentThreadId = 0;
    m_rescheduleRequested = false;
    m_timeSliceExpired = false;
    m_insideInterrupt = false;
    m_pendingEeTimerInterrupts = 0u;
    m_eeCycle = 0u;
    m_sliceEndCycle = kDefaultTimeSliceCycles;
    m_stopRequested.store(false, std::memory_order_release);
    m_checkpointPending.store(false, std::memory_order_release);
    m_debugPublishCountdown = 0u;
    {
        std::lock_guard lock(m_eventMutex);
        m_events.clear();
        m_deadlines.clear();
        m_pendingInvocations.clear();
    }
    m_eventSequence = 0;
    m_invocationSequence = 0;
    m_vsyncTick = 0;
    g_guestTimeNs.store(0, std::memory_order_relaxed);
    m_vsyncFlagAddress = 0;
    m_vsyncTickAddress = 0;
    m_gsVSyncCallback = 0;
    m_gsVSyncCallbackGp = 0;
    m_gsVSyncCallbackSp = 0;
    m_runtime.memory().gs().vsyncTick.store(0u, std::memory_order_release);
    m_runtime.memory().resetEeTimers();
    ps2VideoTimelineReset();

    GuestThread main{};
    main.id = kMainThreadId;
    main.context = mainContext;
    main.entry = mainContext.pc;
    // $sp is live execution state, not the stable initial stack descriptor
    // returned by ReferThreadStatus. SetupThread records that metadata.
    main.stack = 0u;
    main.gp = getRegU32(&mainContext, 28);
    main.initialPriority = 0;
    main.currentPriority = 0;
    main.status = EeThreadStatus::Ready;
    m_threads.emplace(main.id, std::move(main));
    m_readyQueues[0].push_back(kMainThreadId);
    g_eeStartWall = std::chrono::steady_clock::now();
    scheduleEvent(m_eeCycle + vblankPeriodCycles(hostGuestFramePeriodNs()),
                  vblankHostDeadline(g_eeStartWall, std::chrono::nanoseconds(hostGuestFramePeriodNs())),
                  EeEvent{EeEventType::VBlankStart, 0, 0});
    publishSnapshot();
}

#if AGRESSIVE_LOGS
#include <atomic>
#include <thread>
#include <chrono>
static std::atomic<const R5900Context *> ps2x_wd_live{nullptr};
static std::atomic<unsigned long long> ps2x_wd_dispatches{0};
static std::atomic<bool> ps2x_wd_started{false};
static void ps2x_wd_start()
{
    // Called on every dispatch: a relaxed load first, so the `lock cmpxchg` below is only paid
    // until the watchdog has started (session 16).
    if (ps2x_wd_started.load(std::memory_order_relaxed)) return;
    bool expected = false;
    if (!ps2x_wd_started.compare_exchange_strong(expected, true)) return;
    std::thread([]() {
        unsigned long long lastSeen = 0;
        int stalls = 0;
        for (;;)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            const unsigned long long n = ps2x_wd_dispatches.load(std::memory_order_relaxed);
            const R5900Context *c = ps2x_wd_live.load(std::memory_order_acquire);
            const unsigned pc = c ? (unsigned)c->pc : 0u;
            if (n == lastSeen)
            {
                ++stalls;
                std::fprintf(stderr, "[wd] STALL %d dispatches=%llu live_pc=0x%08X\n", stalls, n, pc);
            }
            else
            {
                stalls = 0;
                std::fprintf(stderr, "[wd] ok dispatches=%llu live_pc=0x%08X\n", n, pc);
            }
            lastSeen = n;
            std::fflush(stderr);
        }
    }).detach();
}

// PS2X_WATCH_ADDR=<hex guest address>: polls 64 bytes there and prints the EE thread's PC whenever
// they change, which names the guest function that wrote them.
#include "runtime/ps2_gfx_census.h"
#include <cstdlib>
#include <cstring>
static std::atomic<bool> ps2x_watch_started{false};
// Read once, at load time. These starters run from the scheduler's dispatch loop, and the
// getenv used to happen before the "already started" guard below - three environment-block
// scans per dispatch, 4.2% of the guest thread's working time (#90).
static bool ps2x_env_present(const char *name)
{
    const char *value = std::getenv(name);
    return value != nullptr && *value != 0;
}
static const bool ps2x_watch_enabled = ps2x_env_present("PS2X_WATCH_ADDR");
static void ps2x_watch_start()
{
    if (!ps2x_watch_enabled)
        return;
    const char *env = std::getenv("PS2X_WATCH_ADDR");
    if (!env || !*env)
        return;
    bool expected = false;
    if (!ps2x_watch_started.compare_exchange_strong(expected, true))
        return;
    const unsigned int addr = (unsigned int)std::strtoul(env, nullptr, 16);
    int watchMax = 60;
    if (const char *maxText = std::getenv("PS2X_WATCH_MAX"))
    {
        const long value = std::strtol(maxText, nullptr, 10);
        if (value > 0)
            watchMax = (int)value;
    }
    int watchWord = -1;
    if (const char *wordText = std::getenv("PS2X_WATCH_WORD"))
    {
        const long value = std::strtol(wordText, nullptr, 10);
        if (value >= 0 && value < 16)
            watchWord = (int)value;
    }
    std::thread([addr, watchMax, watchWord]() {
        unsigned char previous[64] = {};
        bool have = false;
        int printed = 0;
        for (;;)
        {
            const unsigned char *base = ps2xgfx::g_scanRdram;
            if (!base)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                continue;
            }
            if (!have)
            {
                std::memcpy(previous, base + addr, sizeof(previous));
                have = true;
                continue;
            }
            if (std::memcmp(previous, base + addr, sizeof(previous)) != 0)
            {
                // PS2X_WATCH_WORD=<n>: report only when word n of the window changes. Watching a
                // whole object means its matrix churns every frame and drowns the one field that
                // matters; naming the word turns this into "tell me who writes *(node + 4n)".
                bool report = true;
                if (watchWord >= 0)
                {
                    uint32_t before = 0u;
                    uint32_t after = 0u;
                    std::memcpy(&before, previous + 4 * watchWord, sizeof(before));
                    std::memcpy(&after, base + addr + 4 * watchWord, sizeof(after));
                    report = (before != after);
                }
                std::memcpy(previous, base + addr, sizeof(previous));
                const R5900Context *c = ps2x_wd_live.load(std::memory_order_acquire);
                if (report && printed < watchMax)
                {
                    ++printed;
                    uint32_t w[8];
                    std::memcpy(w, previous, sizeof(w));
                    std::fprintf(stderr,
                                 "[watch] 0x%08X live_pc=0x%08X [%08X %08X %08X %08X %08X %08X %08X %08X]\n",
                                 addr, c ? (unsigned)c->pc : 0u,
                                 w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
                    std::fflush(stderr);
                }
            }
        }
    }).detach();
}
#include <string>
#include <vector>
#include <cstdio>

// PS2X_FINDOBJ=<hex vtable>[,<hex vtable>...]: scans guest RAM for words equal to each value and
// prints the addresses that hold them. A C++ object's first word is its vtable pointer, so this
// locates every live instance of a class once you know its vtable - and tools/rtti_map.py derives
// the vtable for any of the game's ~977 RTTI-registered classes straight from the ELF. Without it,
// finding an object meant guessing at globals.
//
// PS2X_FINDOBJ_DUMP=<hex offset>:<words> also dumps that many words from each hit plus the offset,
// so one run both finds the object and shows its fields.
// PS2X_FINDOBJ_EVERY=<seconds> (default 5) sets the rescan period.
static std::atomic<bool> ps2x_findobj_started{false};
static const bool ps2x_findobj_enabled = ps2x_env_present("PS2X_FINDOBJ");
static void ps2x_findobj_start()
{
    if (!ps2x_findobj_enabled)
        return;
    const char *env = std::getenv("PS2X_FINDOBJ");
    if (!env || !*env)
        return;
    bool expected = false;
    if (!ps2x_findobj_started.compare_exchange_strong(expected, true))
        return;

    std::vector<unsigned int> wanted;
    for (const char *cursor = env; *cursor;)
    {
        char *stop = nullptr;
        const unsigned long value = std::strtoul(cursor, &stop, 16);
        if (stop == cursor)
            break;
        wanted.push_back((unsigned int)value);
        while (*stop == ',' || *stop == ' ')
            ++stop;
        cursor = stop;
    }
    if (wanted.empty())
        return;

    unsigned int dumpOffset = 0u;
    unsigned int dumpWords = 0u;
    if (const char *spec = std::getenv("PS2X_FINDOBJ_DUMP"))
    {
        char *stop = nullptr;
        dumpOffset = (unsigned int)std::strtoul(spec, &stop, 16);
        if (*stop == ':')
            dumpWords = (unsigned int)std::strtoul(stop + 1, &stop, 10);
        if (dumpWords > 256u)
            dumpWords = 256u;
    }

    double period = 5.0;
    if (const char *every = std::getenv("PS2X_FINDOBJ_EVERY"))
    {
        const double value = std::strtod(every, nullptr);
        if (value > 0.0)
            period = value;
    }

    std::thread([wanted, dumpOffset, dumpWords, period]() {
        for (;;)
        {
            const unsigned char *base = ps2xgfx::g_scanRdram;
            if (!base)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                continue;
            }
            for (const unsigned int value : wanted)
            {
                std::vector<unsigned int> hits;
                // The guest heap lives well above the ELF; stop early so the scan stays cheap.
                for (unsigned int addr = 0x00100000u; addr < 0x02000000u; addr += 4u)
                {
                    unsigned int word = 0u;
                    std::memcpy(&word, base + addr, sizeof(word));
                    if (word == value)
                    {
                        hits.push_back(addr);
                        if (hits.size() >= 32u)
                            break;
                    }
                }
                std::string line = "[findobj] vtable=0x";
                char field[64];
                std::snprintf(field, sizeof(field), "%08X hits=%u", value, (unsigned)hits.size());
                line += field;
                for (const unsigned int hit : hits)
                {
                    std::snprintf(field, sizeof(field), " 0x%08X", hit);
                    line += field;
                }
                std::fprintf(stderr, "%s\n", line.c_str());
                if (dumpWords != 0u)
                {
                    for (const unsigned int hit : hits)
                    {
                        std::string dump = "[findobj]   ";
                        std::snprintf(field, sizeof(field), "0x%08X+0x%X:", hit, dumpOffset);
                        dump += field;
                        for (unsigned int i = 0; i < dumpWords; ++i)
                        {
                            const unsigned int at = (hit + dumpOffset + i * 4u) & 0x01FFFFFFu;
                            unsigned int word = 0u;
                            std::memcpy(&word, base + at, sizeof(word));
                            std::snprintf(field, sizeof(field), " %08X", word);
                            dump += field;
                        }
                        std::fprintf(stderr, "%s\n", dump.c_str());
                    }
                }
                std::fflush(stderr);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds((long long)(period * 1000.0)));
        }
    }).detach();
}

// PS2X_PEEK=<spec>[,<spec>...]: prints guest words as hex every PS2X_PEEK_EVERY seconds
// (default 2). A spec is <hex addr>[/<hex offset>]...[:<words>], where each '/off' dereferences
// the address reached so far and adds off, so "43B09C/4/0:60" reads the pointer at 0x43B09C, steps
// to its field +4, follows that pointer and dumps 60 words there. Reading a few fields off an
// object graph is the question this project asks over and over, and without this each one costs a
// probe in a generated file and a rebuild.
static std::atomic<bool> ps2x_peek_started{false};
static const bool ps2x_peek_enabled = ps2x_env_present("PS2X_PEEK");
static void ps2x_peek_start()
{
    if (!ps2x_peek_enabled)
        return;
    const char *env = std::getenv("PS2X_PEEK");
    if (!env || !*env)
        return;
    bool expected = false;
    if (!ps2x_peek_started.compare_exchange_strong(expected, true))
        return;

    struct PeekRange
    {
        unsigned int address;
        std::vector<unsigned int> hops; // each: dereference, then add this offset
        unsigned int words;
    };
    std::vector<PeekRange> ranges;
    for (const char *cursor = env; *cursor;)
    {
        char *stop = nullptr;
        const unsigned long address = std::strtoul(cursor, &stop, 16);
        if (stop == cursor)
            break;
        PeekRange range{(unsigned int)(address & 0x01FFFFFFu), {}, 8u};
        while (*stop == '/')
            range.hops.push_back((unsigned int)std::strtoul(stop + 1, &stop, 16));
        if (*stop == ':')
        {
            unsigned long words = std::strtoul(stop + 1, &stop, 10);
            if (words == 0ul)
                words = 1ul;
            if (words > 256ul)
                words = 256ul;
            range.words = (unsigned int)words;
        }
        ranges.push_back(std::move(range));
        while (*stop == ',' || *stop == ' ')
            ++stop;
        cursor = stop;
    }
    if (ranges.empty())
        return;

    double period = 2.0;
    if (const char *every = std::getenv("PS2X_PEEK_EVERY"))
    {
        const double value = std::strtod(every, nullptr);
        if (value > 0.0)
            period = value;
    }

    std::thread([ranges, period]() {
        for (;;)
        {
            const unsigned char *base = ps2xgfx::g_scanRdram;
            if (!base)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
                continue;
            }
            std::string line = "[peek]";
            char field[32];
            for (const PeekRange &range : ranges)
            {
                unsigned int start = range.address;
                bool broken = false;
                for (const unsigned int hop : range.hops)
                {
                    unsigned int pointer = 0u;
                    std::memcpy(&pointer, base + (start & 0x01FFFFFFu), sizeof(pointer));
                    if ((pointer & 0x01FFFFFFu) == 0u)
                    {
                        broken = true;
                        break;
                    }
                    start = (pointer + hop) & 0x01FFFFFFu;
                }
                std::snprintf(field, sizeof(field), " %08X:", start);
                line += field;
                if (broken)
                {
                    line += " <null>";
                    continue;
                }
                for (unsigned int word = 0u; word < range.words; ++word)
                {
                    unsigned int value = 0u;
                    const unsigned int at = (start + 4u * word) & 0x01FFFFFFu;
                    std::memcpy(&value, base + at, sizeof(value));
                    std::snprintf(field, sizeof(field), " %08X", value);
                    line += field;
                }
            }
            std::fprintf(stderr, "%s\n", line.c_str());
            std::fflush(stderr);
            std::this_thread::sleep_for(std::chrono::duration<double>(period));
        }
    }).detach();
}

#endif

void EeScheduler::run()
{
    assertExecutor();
    m_running.store(true, std::memory_order_release);
    if (realtimeVBlankConfigured() && !m_vblankPacer.joinable())
        m_vblankPacer = std::thread([this]() { vblankPacerLoop(); });

    while (!m_stopRequested.load(std::memory_order_acquire))
    {
        processPendingEvents();
        if (m_stopRequested.load(std::memory_order_acquire))
        {
            break;
        }

        if (m_currentThreadId == 0)
        {
            GuestThread *next = selectReady();
            if (!next && m_pendingInvocations.empty())
            {
                publishSnapshot();
                waitForEvent();
                continue;
            }
            if (next)
            {
                makeRunning(*next);
                // PS2X_EE_SWITCH_TRACE=<fromTick>-<toTick> (TEMP diag, session 20): every thread
                // switch in that vsync range, with the scanline on the video timeline.
                static const std::pair<uint64_t, uint64_t> s_switchTrace = []()
                {
                    const char *value = std::getenv("PS2X_EE_SWITCH_TRACE");
                    if (value == nullptr)
                        return std::pair<uint64_t, uint64_t>{1u, 0u};
                    const char *dash = std::strchr(value, '-');
                    return std::pair<uint64_t, uint64_t>{std::strtoull(value, nullptr, 10),
                                                         dash ? std::strtoull(dash + 1, nullptr, 10) : ~0ull};
                }();
                if (m_vsyncTick >= s_switchTrace.first && m_vsyncTick <= s_switchTrace.second)
                {
                    const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                              std::chrono::steady_clock::now().time_since_epoch()).count();
                    std::fprintf(stderr, "[ee-switch] tick=%llu line=%.1f thread=%d pc=0x%08X\n",
                                 (unsigned long long)m_vsyncTick, std::fmod(ps2VideoTimelineLines(nowNs), 525.0),
                                 next->id, next->activeContext().pc);
                }
            }
            else
            {
                GuestThread *owner = &acquireInvocationThread();
                owner->status = EeThreadStatus::Running;
                m_currentThreadId = owner->id;
                renewTimeSlice();
                pushPendingInvocations(*owner);
            }
        }

        GuestThread *running = currentThread();
        assert(running != nullptr);
        if (running->resumeCompletion)
        {
            auto completion = std::move(running->resumeCompletion);
            running->resumeCompletion = {};
            try
            {
                completion(running->activeContext());
            }
            catch (const EeDispatcherTransfer &)
            {
            }
            if (m_currentThreadId == 0)
            {
                continue;
            }
        }
        R5900Context &context = running->activeContext();
        if (m_debugPublishCountdown == 0u)
        {
            copyMainContextToRuntime();
            publishSnapshot();
            m_debugPublishCountdown = kDebugPublishDispatchInterval - 1u;
        }
        else
        {
            --m_debugPublishCountdown;
        }

        m_runtime.m_debugPc.store(context.pc, std::memory_order_relaxed);
        m_runtime.m_debugRa.store(getRegU32(&context, 31), std::memory_order_relaxed);
        m_runtime.m_debugSp.store(getRegU32(&context, 29), std::memory_order_relaxed);
        m_runtime.m_debugGp.store(getRegU32(&context, 28), std::memory_order_relaxed);

#if AGRESSIVE_LOGS
        // --- TEMP watchdog (revert via EeScheduler.cpp.bak) ---
        // Generated code writes ctx->pc before every instruction, so sampling the
        // live context from another thread shows exactly where a non-yielding
        // guest is stuck - which dispatch-point probes cannot see.
        ps2x_wd_live.store(&context, std::memory_order_release);
        // Only this thread writes it and the watchdog only compares successive readings, so a
        // plain relaxed increment will do - a `lock xadd` per dispatch was measurable (session 16).
        ps2x_wd_dispatches.store(ps2x_wd_dispatches.load(std::memory_order_relaxed) + 1u,
                                 std::memory_order_relaxed);
        ps2x_wd_start();
    ps2x_watch_start();
    ps2x_peek_start();
    ps2x_findobj_start();
#endif


        if (context.pc == 0u)
        {
            if (!running->invocations.empty())
            {
                GuestInvocation completed = std::move(running->invocations.back());
                running->invocations.pop_back();
                if (completed.onComplete)
                {
                    try
                    {
                        completed.onComplete(completed.context, running->activeContext());
                    }
                    catch (const EeDispatcherTransfer &)
                    {
                    }
                }
                continue;
            }
            makeDormant(*running);
            m_currentThreadId = 0;
            continue;
        }

        if (!m_pendingInvocations.empty())
        {
            pushPendingInvocations(*running);
            continue;
        }

        if (!m_runtime.hasFunction(context.pc))
        {
            if (!running->invocations.empty())
            {
                context.pc = 0u;
            }
            else
            {
                m_runtime.reportMissingFunction(m_rdram,
                                                &context,
                                                context.pc,
                                                context.pc,
                                                PS2Runtime::GuestBranchKind::DirectJump,
                                                "EE scheduler");
                makeDormant(*running);
                m_currentThreadId = 0;
            }
            continue;
        }
        PS2Runtime::RecompiledFunction function = m_runtime.lookupFunction(context.pc);

        if (checkpointDue(kGuestDispatchCycles))
        {
            continue;
        }

        try
        {
            m_insideInterrupt = !running->invocations.empty() && running->invocations.back().kind == GuestInvocationKind::Interrupt;
            m_guestExecuting.store(true, std::memory_order_release);
            function(m_rdram, &context, &m_runtime);
            m_guestExecuting.store(false, std::memory_order_release);
            m_insideInterrupt = false;
        }
        catch (const EeDispatcherTransfer &)
        {
            m_guestExecuting.store(false, std::memory_order_release);
            m_insideInterrupt = false;
        }
        catch (...)
        {
            m_guestExecuting.store(false, std::memory_order_release);
            m_running.store(false, std::memory_order_release);
            publishSnapshot();
            throw;
        }

        processPendingEvents();
        if (m_rescheduleRequested && m_currentThreadId != 0)
        {
            GuestThread *preempted = currentThread();
            assert(preempted != nullptr);
            enqueueReady(*preempted, !m_timeSliceExpired);
            m_currentThreadId = 0;
            m_rescheduleRequested = false;
            m_timeSliceExpired = false;
        }
    }

    m_guestExecuting.store(false, std::memory_order_release);
    m_running.store(false, std::memory_order_release);
    copyMainContextToRuntime();
    publishSnapshot();
}

void EeScheduler::requestStop()
{
    m_stopRequested.store(true, std::memory_order_release);
    m_checkpointPending.store(true, std::memory_order_release);
    m_eventCv.notify_all();
}

void EeScheduler::postEvent(EeEvent event)
{
    if (event.type == EeEventType::Stop)
    {
        requestStop();
        return;
    }

    {
        std::lock_guard lock(m_eventMutex);
        m_events.push_back(event);
        m_checkpointPending.store(true, std::memory_order_release);
    }
    m_eventCv.notify_one();
}

// checkpointDue's out-of-line half: the cycles are already accounted.
bool EeScheduler::checkpointDueSlow() noexcept
{
    if (m_pendingEeTimerInterrupts != 0u)
    {
        m_checkpointPending.store(true, std::memory_order_release);
    }

    if (m_checkpointPending.load(std::memory_order_acquire) ||
        m_stopRequested.load(std::memory_order_acquire))
    {
        return true;
    }

    const uint64_t nextEventCycle = m_nextDeadlineCycle.load(std::memory_order_acquire);
    if (nextEventCycle != 0u && m_eeCycle >= nextEventCycle)
    {
        m_checkpointPending.store(true, std::memory_order_release);
        return true;
    }

    if (m_eeCycle < m_sliceEndCycle)
    {
        return false;
    }

    const GuestThread *running = currentThread();
    if (running != nullptr && hasReadyAtOrAbovePriority(running->currentPriority))
    {
        m_rescheduleRequested = true;
        m_timeSliceExpired = true;
        return true;
    }

    renewTimeSlice();
    return false;
}

// PS2Runtime::eeSpinCheckpoint, for a pass through a proven spin-wait: nothing it does can change
// until something else runs, so advance the clock straight to the next point where something can -
// the earliest deadline (a VBlank, an alarm, a scheduled DMA completion), EE timer interrupt, or the
// end of the time slice (another ready thread) - instead of 32 cycles per pass. The checkpoint that
// follows then finds it due. Without this an uncapped run spent ~14% of the EE thread spinning off
// Amplitude's vsync wait (0x211348) one pass at a time, which is guest time, not work.
void EeScheduler::skipSpinCycles() noexcept
{
    uint64_t target = m_sliceEndCycle;
    const uint64_t nextEventCycle = m_nextDeadlineCycle.load(std::memory_order_acquire);
    if (nextEventCycle != 0u)
        target = std::min(target, nextEventCycle);
    const uint64_t timerCycles = m_runtime.memory().cyclesUntilNextEeTimerInterrupt();
    if (timerCycles != std::numeric_limits<uint64_t>::max())
        target = std::min(target, m_eeCycle + timerCycles);
    if (target <= m_eeCycle + kGeneratedCheckpointCycles)
        return;
    uint64_t remaining = target - m_eeCycle - kGeneratedCheckpointCycles; // the checkpoint adds the rest
    while (remaining > 0u)
    {
        const uint32_t step = static_cast<uint32_t>(std::min<uint64_t>(remaining, 0x7FFFFFFFu));
        accountCycles(step);
        remaining -= step;
    }
}

void EeScheduler::accountCycles(uint32_t cycles) noexcept
{
    const uint64_t elapsed = std::max<uint64_t>(1u, cycles);
    m_eeCycle += elapsed;
    m_pendingEeTimerInterrupts |= m_runtime.memory().advanceEeTimers(elapsed);
    if (m_pendingEeTimerInterrupts != 0u)
    {
        m_checkpointPending.store(true, std::memory_order_release);
    }
}

bool EeScheduler::isExecutingGuest() const noexcept
{
    return m_guestExecuting.load(std::memory_order_acquire);
}

void EeScheduler::setupCurrentThread(uint32_t stack, uint32_t stackSize, uint32_t gp)
{
    assertExecutor();
    GuestThread *target = currentThread();
    if (!target)
    {
        return;
    }

    target->stack = stack;
    target->stackSize = stackSize;
    target->gp = gp;
    publishSnapshot();
}

int EeScheduler::createThread(const EeThreadCreateParams &params)
{
    assertExecutor();
    if (params.priority < 1 || params.priority >= kPriorityCount)
    {
        return KE_ILLEGAL_PRIORITY;
    }

    const int id = allocateThreadId();
    if (id == 0)
    {
        return KE_ERROR;
    }

    GuestThread thread{};
    thread.id = id;
    thread.entry = params.entry;
    thread.stack = params.stack;
    thread.stackSize = params.stackSize;
    thread.gp = params.gp;
    thread.attr = params.attr;
    thread.option = params.option;
    thread.initialPriority = params.priority;
    thread.currentPriority = params.priority;
    thread.status = EeThreadStatus::Dormant;
    m_threads.emplace(id, std::move(thread));
    publishSnapshot();
    return id;
}

int EeScheduler::deleteThread(int id, uint32_t &ownedStack)
{
    assertExecutor();
    ownedStack = 0;
    if (id <= kMainThreadId)
    {
        return KE_ILLEGAL_THID;
    }
    auto it = m_threads.find(id);
    if (it == m_threads.end())
    {
        return KE_UNKNOWN_THID;
    }
    if (it->second.status != EeThreadStatus::Dormant)
    {
        return KE_NOT_DORMANT;
    }
    if (it->second.ownsStack)
    {
        ownedStack = it->second.stack;
    }
    m_threads.erase(it);
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::startThread(int id, uint32_t arg, const R5900Context &caller, bool interruptSafe)
{
    assertExecutor();
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status != EeThreadStatus::Dormant)
    {
        return KE_NOT_DORMANT;
    }

    target->context = R5900Context{};
    target->context.pc = target->entry;
    target->arg = arg;
    target->suspendCount = 0;
    target->wakeupCount = 0;
    target->wait = {};
    SET_GPR_U32(&target->context, 4, arg);
    SET_GPR_U32(&target->context, 28, target->gp != 0u ? target->gp : getRegU32(&caller, 28));
    const uint32_t stackTop = target->stack != 0u
                                  ? (target->stack + target->stackSize) & ~0xFu
                                  : getRegU32(&caller, 29);
    SET_GPR_U32(&target->context, 29, stackTop);
    SET_GPR_U32(&target->context, 31, 0u);
    enqueueReady(*target);
    requestPreemptionIfHigher(*target, interruptSafe);
    publishSnapshot();
    return KE_OK;
}

[[noreturn]] void EeScheduler::exitCurrent(bool deleteThreadRecord)
{
    assertExecutor();
    GuestThread *exiting = currentThread();
    assert(exiting != nullptr);
    const int id = exiting->id;
    const uint32_t ownedStack = deleteThreadRecord && exiting->ownsStack ? exiting->stack : 0u;
    makeDormant(*exiting);
    m_currentThreadId = 0;
    if (deleteThreadRecord && id != kMainThreadId)
    {
        m_threads.erase(id);
    }
    if (ownedStack != 0u)
    {
        m_runtime.guestFree(ownedStack);
    }
    publishSnapshot();
    throw EeDispatcherTransfer{};
}

int EeScheduler::terminateThread(int id, uint32_t &ownedStack, bool interruptSafe)
{
    assertExecutor();
    ownedStack = 0;
    if (id == 0 || id == m_currentThreadId)
    {
        return KE_ILLEGAL_THID;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status == EeThreadStatus::Dormant)
    {
        return KE_DORMANT;
    }
    if (target->ownsStack)
    {
        ownedStack = target->stack;
        target->ownsStack = false;
    }
    makeDormant(*target);
    (void)interruptSafe;
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::suspendThread(int id, bool interruptSafe)
{
    assertExecutor();
    if (id == 0)
    {
        id = m_currentThreadId;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status == EeThreadStatus::Dormant)
    {
        return KE_DORMANT;
    }

    ++target->suspendCount;
    switch (target->status)
    {
    case EeThreadStatus::Running:
        target->status = EeThreadStatus::Suspended;
        m_currentThreadId = 0;
        m_rescheduleRequested = true;
        break;
    case EeThreadStatus::Ready:
        removeReady(*target);
        target->status = EeThreadStatus::Suspended;
        break;
    case EeThreadStatus::Waiting:
        target->status = EeThreadStatus::WaitingSuspended;
        break;
    case EeThreadStatus::WaitingSuspended:
    case EeThreadStatus::Suspended:
        break;
    case EeThreadStatus::Dormant:
        break;
    }
    if (interruptSafe && m_insideInterrupt)
    {
        m_rescheduleRequested = true;
    }
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::resumeThread(int id, bool interruptSafe)
{
    assertExecutor();
    if (id == 0)
    {
        return KE_ILLEGAL_THID;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->suspendCount == 0)
    {
        return KE_NOT_SUSPEND;
    }
    --target->suspendCount;
    if (target->suspendCount != 0)
    {
        return KE_OK;
    }
    if (target->status == EeThreadStatus::WaitingSuspended)
    {
        target->status = EeThreadStatus::Waiting;
    }
    else if (target->status == EeThreadStatus::Suspended)
    {
        enqueueReady(*target);
        requestPreemptionIfHigher(*target, interruptSafe);
    }
    publishSnapshot();
    return KE_OK;
}

void EeScheduler::sleepCurrent()
{
    assertExecutor();
    GuestThread *self = currentThread();
    assert(self != nullptr);
    if (self->wakeupCount != 0u)
    {
        --self->wakeupCount;
        setReturnS32(&self->activeContext(), KE_OK);
        return;
    }
    blockCurrent(EeWaitState{EeWaitReason::Sleep, std::monostate{}});
}

int EeScheduler::wakeupThread(int id, bool interruptSafe)
{
    assertExecutor();
    if (id == 0 || id == m_currentThreadId)
    {
        return KE_ILLEGAL_THID;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status == EeThreadStatus::Dormant)
    {
        return KE_DORMANT;
    }
    if ((target->status == EeThreadStatus::Waiting || target->status == EeThreadStatus::WaitingSuspended) &&
        target->wait.reason == EeWaitReason::Sleep)
    {
        makeReady(*target, KE_OK, interruptSafe);
    }
    else
    {
        ++target->wakeupCount;
    }
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::cancelWakeup(int id)
{
    assertExecutor();
    if (id == 0)
    {
        id = m_currentThreadId;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    const int old = static_cast<int>(target->wakeupCount);
    target->wakeupCount = 0;
    publishSnapshot();
    return old;
}

int EeScheduler::changePriority(int id, int priority, bool interruptSafe, int &oldPriority)
{
    assertExecutor();
    if (priority < 1 || priority >= kPriorityCount)
    {
        return KE_ILLEGAL_PRIORITY;
    }
    if (id == 0)
    {
        id = m_currentThreadId;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    oldPriority = target->currentPriority;
    if (target->status == EeThreadStatus::Ready)
    {
        removeReady(*target);
        target->currentPriority = priority;
        enqueueReady(*target);
        requestPreemptionIfHigher(*target, interruptSafe);
    }
    else
    {
        target->currentPriority = priority;
        if (target->status == EeThreadStatus::Running)
        {
            for (int p = 0; p < target->currentPriority; ++p)
            {
                if (!m_readyQueues[p].empty())
                {
                    m_rescheduleRequested = true;
                    break;
                }
            }
        }
    }
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::rotateReadyQueue(int priority, bool interruptSafe)
{
    assertExecutor();
    if (priority == 0)
    {
        const GuestThread *self = currentThread();
        priority = self ? self->currentPriority : 0;
    }
    if (priority < 0 || priority >= kPriorityCount)
    {
        return KE_ILLEGAL_PRIORITY;
    }

    GuestThread *self = currentThread();
    if (self && self->currentPriority == priority)
    {
        enqueueReady(*self);
        m_currentThreadId = 0;
        m_rescheduleRequested = true;
    }
    else
    {
        auto &queue = m_readyQueues[priority];
        if (queue.size() > 1u)
        {
            const int head = queue.front();
            queue.pop_front();
            queue.push_back(head);
        }
    }
    (void)interruptSafe;
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::releaseWait(int id, bool interruptSafe)
{
    assertExecutor();
    if (id == 0)
    {
        return KE_ILLEGAL_THID;
    }
    GuestThread *target = thread(id);
    if (!target)
    {
        return KE_UNKNOWN_THID;
    }
    if (target->status != EeThreadStatus::Waiting && target->status != EeThreadStatus::WaitingSuspended)
    {
        return KE_NOT_WAIT;
    }
    removeFromWaitObject(*target);
    makeReady(*target, KE_RELEASE_WAIT, interruptSafe);
    publishSnapshot();
    return KE_OK;
}

void EeScheduler::transferIfRequested(bool interruptSafe)
{
    assertExecutor();
    if (interruptSafe || m_insideInterrupt || !m_rescheduleRequested)
    {
        return;
    }
    if (m_currentThreadId != 0)
    {
        GuestThread *self = currentThread();
        assert(self != nullptr);
        enqueueReady(*self, true);
        m_currentThreadId = 0;
    }
    m_rescheduleRequested = false;
    m_timeSliceExpired = false;
    publishSnapshot();
    throw EeDispatcherTransfer{};
}

int EeScheduler::createSemaphore(int initCount, int maxCount, uint32_t attr, uint32_t option)
{
    assertExecutor();
    if (maxCount <= 0 || initCount < 0 || initCount > maxCount)
    {
        return KE_ERROR;
    }
    const int id = allocatePositiveId(m_nextSemaphoreId, m_semaphores);
    if (id == 0)
    {
        return KE_ERROR;
    }
    EeSemaphore semaphore{};
    semaphore.id = id;
    semaphore.count = initCount;
    semaphore.maxCount = maxCount;
    semaphore.initCount = initCount;
    semaphore.attr = attr;
    semaphore.option = option;
    m_semaphores.emplace(id, std::move(semaphore));
    publishSnapshot();
    return id;
}

int EeScheduler::deleteSemaphore(int id, bool interruptSafe)
{
    assertExecutor();
    auto it = m_semaphores.find(id);
    if (it == m_semaphores.end())
    {
        return KE_UNKNOWN_SEMID;
    }
    std::deque<int> waiters = std::move(it->second.waiters);
    m_semaphores.erase(it);
    for (const int threadId : waiters)
    {
        if (GuestThread *waiter = thread(threadId))
        {
            makeReady(*waiter, KE_WAIT_DELETE, interruptSafe);
        }
    }
    publishSnapshot();
    return id;
}

int EeScheduler::signalSemaphore(int id, bool interruptSafe)
{
    assertExecutor();
    EeSemaphore *object = semaphore(id);
    if (!object)
    {
        return KE_UNKNOWN_SEMID;
    }
    if (!object->waiters.empty())
    {
        const int waiterId = object->waiters.front();
        object->waiters.pop_front();
        GuestThread *waiter = thread(waiterId);
        assert(waiter != nullptr);
        makeReady(*waiter, id, interruptSafe);
        publishSnapshot();
        return id;
    }
    if (object->count == object->maxCount)
    {
        return KE_SEMA_OVF;
    }
    ++object->count;
    publishSnapshot();
    return id;
}

int EeScheduler::pollSemaphore(int id)
{
    assertExecutor();
    EeSemaphore *object = semaphore(id);
    if (!object)
    {
        return KE_UNKNOWN_SEMID;
    }
    if (object->count == 0)
    {
        return KE_SEMA_ZERO;
    }
    --object->count;
    publishSnapshot();
    return id;
}

void EeScheduler::waitSemaphore(int id)
{
    assertExecutor();
    EeSemaphore *object = semaphore(id);
    if (!object)
    {
        GuestThread *self = currentThread();
        assert(self != nullptr);
        setReturnS32(&self->activeContext(), KE_UNKNOWN_SEMID);
        return;
    }
    if (object->count != 0)
    {
        --object->count;
        GuestThread *self = currentThread();
        assert(self != nullptr);
        setReturnS32(&self->activeContext(), id);
        publishSnapshot();
        return;
    }
    GuestThread *self = currentThread();
    assert(self != nullptr);
    object->waiters.push_back(self->id);
    blockCurrent(EeWaitState{EeWaitReason::Semaphore, EeSemaphoreWait{id}});
}

int EeScheduler::createEventFlag(uint32_t initialBits, uint32_t attr, uint32_t option)
{
    assertExecutor();
    const int id = allocatePositiveId(m_nextEventFlagId, m_eventFlags);
    if (id == 0)
    {
        return KE_ERROR;
    }
    EeEventFlag flag{};
    flag.id = id;
    flag.attr = attr;
    flag.option = option;
    flag.initBits = initialBits;
    flag.bits = initialBits;
    m_eventFlags.emplace(id, std::move(flag));
    publishSnapshot();
    return id;
}

int EeScheduler::deleteEventFlag(int id, bool interruptSafe)
{
    assertExecutor();
    auto it = m_eventFlags.find(id);
    if (it == m_eventFlags.end())
    {
        return KE_UNKNOWN_EVFID;
    }
    std::deque<int> waiters = std::move(it->second.waiters);
    m_eventFlags.erase(it);
    for (const int threadId : waiters)
    {
        if (GuestThread *waiter = thread(threadId))
        {
            makeReady(*waiter, KE_WAIT_DELETE, interruptSafe);
        }
    }
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::setEventFlag(int id, uint32_t bits, bool interruptSafe)
{
    assertExecutor();
    EeEventFlag *flag = eventFlag(id);
    if (!flag)
    {
        return KE_UNKNOWN_EVFID;
    }
    flag->bits |= bits;
    finishEventWaiters(*flag, interruptSafe);
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::clearEventFlag(int id, uint32_t mask)
{
    assertExecutor();
    EeEventFlag *flag = eventFlag(id);
    if (!flag)
    {
        return KE_UNKNOWN_EVFID;
    }
    flag->bits &= mask;
    publishSnapshot();
    return KE_OK;
}

int EeScheduler::pollEventFlag(int id, uint32_t bits, uint32_t mode, uint32_t &observedBits)
{
    assertExecutor();
    EeEventFlag *flag = eventFlag(id);
    if (!flag)
    {
        return KE_UNKNOWN_EVFID;
    }
    if (!eventCondition(flag->bits, bits, mode))
    {
        return KE_EVF_COND;
    }
    observedBits = flag->bits;
    if ((mode & WEF_CLEAR_ALL) != 0u)
    {
        flag->bits = 0;
    }
    else if ((mode & WEF_CLEAR) != 0u)
    {
        flag->bits &= ~bits;
    }
    publishSnapshot();
    return KE_OK;
}

void EeScheduler::waitEventFlag(int id, uint32_t bits, uint32_t mode, uint32_t resultAddress)
{
    assertExecutor();
    EeEventFlag *flag = eventFlag(id);
    GuestThread *self = currentThread();
    assert(self != nullptr);
    if (!flag)
    {
        setReturnS32(&self->activeContext(), KE_UNKNOWN_EVFID);
        return;
    }
    if (eventCondition(flag->bits, bits, mode))
    {
        const uint32_t observed = flag->bits;
        writeGuestU32(resultAddress, observed);
        if ((mode & WEF_CLEAR_ALL) != 0u)
        {
            flag->bits = 0;
        }
        else if ((mode & WEF_CLEAR) != 0u)
        {
            flag->bits &= ~bits;
        }
        setReturnS32(&self->activeContext(), KE_OK);
        publishSnapshot();
        return;
    }
    flag->waiters.push_back(self->id);
    blockCurrent(EeWaitState{EeWaitReason::EventFlag,
                             EeEventFlagWait{id, bits, mode, resultAddress}});
}

int EeScheduler::setAlarm(uint16_t ticks,
                          uint32_t handler,
                          uint32_t argument,
                          uint32_t gp,
                          uint32_t sp)
{
    assertExecutor();
    if (handler == 0u || !m_runtime.hasFunction(handler))
    {
        return KE_ERROR;
    }
    const int id = allocatePositiveId(m_nextAlarmId, m_alarms);
    if (id == 0)
    {
        return KE_ERROR;
    }
    m_alarms.emplace(id, EeAlarm{id, ticks, handler, argument, gp, sp});
    const uint64_t tickCount = ticks == 0u ? 1u : static_cast<uint64_t>(ticks);
    scheduleEvent(m_eeCycle + tickCount * kAlarmTickCycles,
                  turbo() ? std::chrono::steady_clock::time_point{} + std::chrono::nanoseconds(1)
                          : std::chrono::steady_clock::now() + std::chrono::microseconds(tickCount * kAlarmTickMicroseconds),
                  EeEvent{EeEventType::Alarm, static_cast<uint32_t>(id), 0});
    return id;
}

int EeScheduler::cancelAlarm(int id)
{
    assertExecutor();
    if (m_alarms.erase(id) == 0u)
    {
        return KE_ERROR;
    }
    {
        std::lock_guard lock(m_eventMutex);
        std::erase_if(m_deadlines, [id](const ScheduledEvent &scheduled)
                      { return scheduled.event.type == EeEventType::Alarm &&
                               scheduled.event.id == static_cast<uint32_t>(id); });
        updateNextDeadline();
    }
    return KE_OK;
}

void EeScheduler::queueInvocation(GuestInvocation invocation)
{
    assertExecutor();
    invocation.sequence = ++m_invocationSequence;
    m_pendingInvocations.push_back(std::move(invocation));
    m_checkpointPending.store(true, std::memory_order_release);
}

[[noreturn]] void EeScheduler::invokeCurrent(GuestInvocation invocation)
{
    assertExecutor();
    GuestThread *owner = currentThread();
    assert(owner != nullptr);
    if (getRegU32(&invocation.context, 29) == 0u)
    {
        SET_GPR_U32(&invocation.context, 29, invocationStackTop());
    }
    invocation.sequence = ++m_invocationSequence;
    owner->invocations.push_back(std::move(invocation));
    publishSnapshot();
    throw EeDispatcherTransfer{};
}

[[noreturn]] void EeScheduler::invokeCurrentSequence(std::vector<GuestInvocation> invocations)
{
    assertExecutor();
    GuestThread *owner = currentThread();
    assert(owner != nullptr);
    assert(!invocations.empty());
    for (auto it = invocations.rbegin(); it != invocations.rend(); ++it)
    {
        if (getRegU32(&it->context, 29) == 0u)
        {
            SET_GPR_U32(&it->context, 29, invocationStackTop());
        }
        it->sequence = ++m_invocationSequence;
        owner->invocations.push_back(std::move(*it));
    }
    publishSnapshot();
    throw EeDispatcherTransfer{};
}

bool EeScheduler::hasInvocation(GuestInvocationKind kind, uint64_t tag) const
{
    const GuestThread *owner = currentThread();
    if (!owner)
    {
        return false;
    }
    return std::any_of(owner->invocations.begin(), owner->invocations.end(),
                       [kind, tag](const GuestInvocation &invocation)
                       {
                           return invocation.kind == kind && invocation.tag == tag;
                       });
}

// Queued invocations run nested on the current thread, the one on top first. Pushing them one per
// dispatch - the old way - put each new one above the last, so a batch ran last-queued-first. That
// reversed the order of the intro movie's audio packets (MPEG stream callbacks, queued by
// sceMpegDemuxPssRing), whose lengths are odd, so every reordering shifted the PCM by a byte and
// came out as static (4 #154). The whole queue is pushed last-first, so it runs in queue order.
void EeScheduler::pushPendingInvocations(GuestThread &owner)
{
    std::vector<GuestInvocation> batch(std::make_move_iterator(m_pendingInvocations.begin()),
                                       std::make_move_iterator(m_pendingInvocations.end()));
    m_pendingInvocations.clear();
    {
        // PS2X_EE_SWITCH_TRACE (TEMP diag, session 20): queued invocations pushed in the range too.
        static const std::pair<uint64_t, uint64_t> s_range = []()
        {
            const char *value = std::getenv("PS2X_EE_SWITCH_TRACE");
            if (value == nullptr)
                return std::pair<uint64_t, uint64_t>{1u, 0u};
            const char *dash = std::strchr(value, '-');
            return std::pair<uint64_t, uint64_t>{std::strtoull(value, nullptr, 10),
                                                 dash ? std::strtoull(dash + 1, nullptr, 10) : ~0ull};
        }();
        if (m_vsyncTick >= s_range.first && m_vsyncTick <= s_range.second)
        {
            const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                      std::chrono::steady_clock::now().time_since_epoch()).count();
            for (const GuestInvocation &inv : batch)
                std::fprintf(stderr, "[ee-invoke] tick=%llu line=%.1f pc=0x%08X\n", (unsigned long long)m_vsyncTick,
                             std::fmod(ps2VideoTimelineLines(nowNs), 525.0), inv.context.pc);
        }
    }
    for (auto it = batch.rbegin(); it != batch.rend(); ++it)
    {
        if (getRegU32(&it->context, 29) == 0u)
        {
            SET_GPR_U32(&it->context, 29, invocationStackTop());
        }
        owner.invocations.push_back(std::move(*it));
    }
}

uint32_t EeScheduler::invocationStackTop()
{
    assertExecutor();
    const GuestThread *owner = currentThread();
    if (!owner)
    {
        throw std::logic_error("EE invocation stack requested without a current guest context");
    }
    const size_t depth = owner ? owner->invocations.size() : 0u;
    const uint64_t key = (static_cast<uint64_t>(static_cast<uint32_t>(owner->id)) << 32u) |
                         static_cast<uint32_t>(depth);
    const auto existing = m_invocationStackTops.find(key);
    if (existing != m_invocationStackTops.end())
    {
        return existing->second;
    }
    constexpr uint32_t kInvocationStackSize = 0x4000u;
    const uint32_t top = m_runtime.reserveAsyncCallbackStack(kInvocationStackSize, 16u);
    if (top == 0u)
    {
        std::fprintf(stderr, "[invstack] exhausted: %zu stacks reserved, requester id=%d depth=%zu\n",
                     m_invocationStackTops.size(), owner->id, depth);
        for (const auto &[id, thread] : m_threads)
        {
            if (!thread.invocations.empty() || id < 0)
            {
                std::fprintf(stderr, "[invstack]   thread %d status=%d depth=%zu kinds=", id,
                             static_cast<int>(thread.status), thread.invocations.size());
                for (const GuestInvocation &inv : thread.invocations)
                    std::fprintf(stderr, "%d/%08x ", static_cast<int>(inv.kind), inv.context.pc);
                std::fprintf(stderr, "\n");
            }
        }
        throw std::runtime_error("EE invocation stack space exhausted");
    }
    m_invocationStackTops.emplace(key, top);
    return top;
}

int EeScheduler::addIrqHandler(bool dmac,
                               uint32_t cause,
                               uint32_t handler,
                               bool append,
                               uint32_t argument,
                               uint32_t gp,
                               uint32_t sp)
{
    assertExecutor();
    auto &handlers = dmac ? m_dmacHandlers : m_intcHandlers;
    int &nextId = dmac ? m_nextDmacHandlerId : m_nextIntcHandlerId;
    const int id = allocatePositiveId(nextId, handlers);
    if (id == 0)
    {
        return KE_ERROR;
    }
    int &head = dmac ? m_dmacHeadOrder : m_intcHeadOrder;
    int &tail = dmac ? m_dmacTailOrder : m_intcTailOrder;
    handlers.emplace(id,
                     EeIrqHandler{id,
                                  cause,
                                  handler,
                                  argument,
                                  gp,
                                  sp,
                                  true,
                                  append ? ++tail : --head});
    return id;
}

int EeScheduler::removeIrqHandler(bool dmac, uint32_t cause, int id)
{
    assertExecutor();
    auto &handlers = dmac ? m_dmacHandlers : m_intcHandlers;
    auto it = handlers.find(id);
    if (it != handlers.end() && it->second.cause == cause)
    {
        handlers.erase(it);
    }
    return KE_OK;
}

int EeScheduler::setIrqHandlerEnabled(bool dmac, int id, bool enabled)
{
    assertExecutor();
    auto &handlers = dmac ? m_dmacHandlers : m_intcHandlers;
    auto it = handlers.find(id);
    if (it != handlers.end())
    {
        it->second.enabled = enabled;
    }
    return KE_OK;
}

int EeScheduler::setIrqCauseEnabled(bool dmac, uint32_t cause, bool enabled)
{
    assertExecutor();
    if (cause < 32u)
    {
        uint32_t &mask = dmac ? m_enabledDmacMask : m_enabledIntcMask;
        if (enabled)
        {
            mask |= 1u << cause;
            // A DMAC channel's status bit stays set while its interrupt is masked, so the
            // completion is delivered once the cause is enabled again.
            if (dmac && (m_pendingDmacMask & (1u << cause)) != 0u)
            {
                m_pendingDmacMask &= ~(1u << cause);
                dispatchIrq(true, cause);
            }
        }
        else
        {
            mask &= ~(1u << cause);
        }
    }
    return KE_OK;
}

void EeScheduler::dispatchIrq(bool dmac, uint32_t cause)
{
    assertExecutor();
    const uint32_t mask = dmac ? m_enabledDmacMask : m_enabledIntcMask;
    if (cause < 32u && (mask & (1u << cause)) == 0u)
    {
        if (dmac)
        {
            m_pendingDmacMask |= 1u << cause;
        }
        return;
    }
    const auto &handlers = dmac ? m_dmacHandlers : m_intcHandlers;
    std::vector<EeIrqHandler> matching;
    for (const auto &[id, handler] : handlers)
    {
        (void)id;
        if (handler.enabled && handler.cause == cause && handler.handler != 0u &&
            m_runtime.hasFunction(handler.handler))
        {
            matching.push_back(handler);
        }
    }
    std::sort(matching.begin(), matching.end(), [](const EeIrqHandler &left, const EeIrqHandler &right)
              { return left.order < right.order; });
    for (const EeIrqHandler &handler : matching)
    {
        GuestInvocation invocation{};
        invocation.kind = GuestInvocationKind::Interrupt;
        invocation.context.pc = handler.handler;
        SET_GPR_U32(&invocation.context, 4, cause);
        SET_GPR_U32(&invocation.context, 5, handler.argument);
        SET_GPR_U32(&invocation.context, 28, handler.gp);
        SET_GPR_U32(&invocation.context, 29, handler.sp);
        SET_GPR_U32(&invocation.context, 31, 0u);
        queueInvocation(std::move(invocation));
    }
}

void EeScheduler::setVSyncFlag(uint32_t flagAddress, uint32_t tickAddress)
{
    assertExecutor();
    m_vsyncFlagAddress = flagAddress;
    m_vsyncTickAddress = tickAddress;
    writeGuestU32(flagAddress, 0u);
    if (tickAddress != 0u)
    {
        const uint32_t physical = tickAddress & 0x1FFFFFFFu;
        if (m_rdram && physical <= PS2_RAM_SIZE - sizeof(uint64_t))
        {
            const uint64_t zero = 0u;
            std::memcpy(m_rdram + physical, &zero, sizeof(zero));
        }
    }
}

uint64_t EeScheduler::currentVSyncTick() const noexcept
{
    return m_vsyncTick;
}

uint32_t EeScheduler::setGsVSyncCallback(uint32_t callback, uint32_t gp, uint32_t sp)
{
    assertExecutor();
    (void)sp;
    const uint32_t previous = m_gsVSyncCallback;
    m_gsVSyncCallback = callback;
    m_gsVSyncCallbackGp = gp;
    m_gsVSyncCallbackSp = 0u;
    return previous;
}

[[noreturn]] void EeScheduler::waitVSync(uint64_t afterTick, int fixedResult, std::function<void(R5900Context &)> completion)
{
    blockCurrent(EeWaitState{
        EeWaitReason::VSync,
        EeVSyncWait{afterTick, fixedResult},
        std::move(completion)});
}

void EeScheduler::completeVSync(uint64_t tick)
{
    assertExecutor();
    std::vector<int> completed;
    for (const auto &[id, candidate] : m_threads)
    {
        if ((candidate.status == EeThreadStatus::Waiting || candidate.status == EeThreadStatus::WaitingSuspended) &&
            candidate.wait.reason == EeWaitReason::VSync &&
            std::get<EeVSyncWait>(candidate.wait.payload).afterTick < tick)
        {
            completed.push_back(id);
        }
    }
    std::sort(completed.begin(), completed.end());
    for (const int id : completed)
    {
        GuestThread *waiter = thread(id);
        assert(waiter != nullptr);
        const EeVSyncWait wait = std::get<EeVSyncWait>(waiter->wait.payload);
        const int result = wait.fixedResult >= 0
                               ? wait.fixedResult
                               : static_cast<int>((tick - 1u) & 1u);
        makeReady(*waiter, result, false);
    }
    publishSnapshot();
}

void EeScheduler::completeExternalWait(uint32_t type, uint64_t token, int result)
{
    assertExecutor();
    std::vector<int> completed;
    for (const auto &[id, candidate] : m_threads)
    {
        if ((candidate.status != EeThreadStatus::Waiting && candidate.status != EeThreadStatus::WaitingSuspended) ||
            (candidate.wait.reason != EeWaitReason::External &&
             candidate.wait.reason != EeWaitReason::Mpeg))
        {
            continue;
        }
        const auto &external = std::get<EeExternalWait>(candidate.wait.payload);
        if (external.type == type && external.token == token)
        {
            completed.push_back(id);
        }
    }
    std::sort(completed.begin(), completed.end());
    for (const int id : completed)
    {
        GuestThread *waiter = thread(id);
        assert(waiter != nullptr);
        makeReady(*waiter, result, false);
    }
    publishSnapshot();
}

[[noreturn]] void EeScheduler::waitExternal(EeWaitReason reason,
                                            uint32_t type,
                                            uint64_t token,
                                            std::function<void(R5900Context &)> completion)
{
    EeWaitState wait{reason, EeExternalWait{type, token}, std::move(completion)};
    blockCurrent(std::move(wait));
}

GuestThread *EeScheduler::thread(int id)
{
    auto it = m_threads.find(id);
    return it == m_threads.end() ? nullptr : &it->second;
}

const GuestThread *EeScheduler::thread(int id) const
{
    auto it = m_threads.find(id);
    return it == m_threads.end() ? nullptr : &it->second;
}

EeSemaphore *EeScheduler::semaphore(int id)
{
    auto it = m_semaphores.find(id);
    return it == m_semaphores.end() ? nullptr : &it->second;
}

const EeSemaphore *EeScheduler::semaphore(int id) const
{
    auto it = m_semaphores.find(id);
    return it == m_semaphores.end() ? nullptr : &it->second;
}

EeEventFlag *EeScheduler::eventFlag(int id)
{
    auto it = m_eventFlags.find(id);
    return it == m_eventFlags.end() ? nullptr : &it->second;
}

const EeEventFlag *EeScheduler::eventFlag(int id) const
{
    auto it = m_eventFlags.find(id);
    return it == m_eventFlags.end() ? nullptr : &it->second;
}

GuestThread *EeScheduler::currentThread()
{
    return thread(m_currentThreadId);
}

const GuestThread *EeScheduler::currentThread() const
{
    return thread(m_currentThreadId);
}

int EeScheduler::currentThreadId() const noexcept
{
    return m_currentThreadId;
}

R5900Context *EeScheduler::currentContext()
{
    GuestThread *self = currentThread();
    return self ? &self->activeContext() : nullptr;
}

uint8_t *EeScheduler::rdram() const noexcept
{
    return m_rdram;
}

void EeScheduler::bindMainContextForSyscall(R5900Context &ctx, uint8_t *rdram)
{
    if (m_executorThread == std::thread::id{})
    {
        reset(rdram, ctx);
        GuestThread *main = selectReady();
        assert(main != nullptr);
        makeRunning(*main);
        return;
    }
    assertExecutor();
    m_rdram = rdram;
    if (m_currentThreadId == 0)
    {
        GuestThread *main = thread(kMainThreadId);
        assert(main != nullptr);
        assert(main->status == EeThreadStatus::Ready);
        removeReady(*main);
        makeRunning(*main);
    }
}

EeKernelSnapshot EeScheduler::snapshot() const
{
    std::lock_guard lock(m_snapshotMutex);
    return m_snapshot;
}

void EeScheduler::publishSnapshot()
{
    EeKernelSnapshot next{};
    next.sequence = ++m_snapshotSequence;
    next.eeCycle = m_eeCycle;
    next.sliceEndCycle = m_sliceEndCycle;
    next.nextEventCycle = m_nextDeadlineCycle.load(std::memory_order_acquire);
    next.runningThreadId = m_currentThreadId;
    next.threads.reserve(m_threads.size());
    for (const auto &[id, item] : m_threads)
    {
        if (id < 0)
        {
            continue;
        }
        EeThreadSnapshot snapshot{};
        snapshot.id = id;
        snapshot.pc = item.activeContext().pc;
        snapshot.entry = item.entry;
        snapshot.stack = item.stack;
        snapshot.stackSize = item.stackSize;
        snapshot.gp = item.gp;
        snapshot.initialPriority = item.initialPriority;
        snapshot.currentPriority = item.currentPriority;
        snapshot.status = item.status;
        snapshot.waitReason = item.wait.reason;
        snapshot.waitId = waitObjectId(item.wait);
        snapshot.suspendCount = item.suspendCount;
        snapshot.wakeupCount = item.wakeupCount;
        next.threads.push_back(snapshot);
    }
    std::sort(next.threads.begin(), next.threads.end(), [](const auto &left, const auto &right)
              { return left.id < right.id; });
    next.semaphores.reserve(m_semaphores.size());
    for (const auto &[id, item] : m_semaphores)
    {
        next.semaphores.push_back(EeSemaphoreSnapshot{id,
                                                      item.count,
                                                      item.maxCount,
                                                      static_cast<uint32_t>(item.waiters.size())});
    }
    std::sort(next.semaphores.begin(), next.semaphores.end(), [](const auto &left, const auto &right)
              { return left.id < right.id; });
    next.eventFlags.reserve(m_eventFlags.size());
    for (const auto &[id, item] : m_eventFlags)
    {
        next.eventFlags.push_back(EeEventFlagSnapshot{id,
                                                      item.bits,
                                                      item.initBits,
                                                      item.attr,
                                                      static_cast<uint32_t>(item.waiters.size())});
    }
    std::sort(next.eventFlags.begin(), next.eventFlags.end(), [](const auto &left, const auto &right)
              { return left.id < right.id; });
    {
        std::lock_guard lock(m_snapshotMutex);
        m_snapshot = std::move(next);
    }
}

void EeScheduler::assertExecutor() const
{
    assert(m_executorThread == std::this_thread::get_id());
}

int EeScheduler::allocateThreadId()
{
    for (int attempts = 0; attempts <= kLastThreadId - kFirstThreadId; ++attempts)
    {
        const int candidate = m_nextThreadId;
        m_nextThreadId = candidate == kLastThreadId ? kFirstThreadId : candidate + 1;
        if (!m_threads.contains(candidate))
        {
            return candidate;
        }
    }
    return 0;
}

GuestThread &EeScheduler::acquireInvocationThread()
{
    for (auto &[id, candidate] : m_threads)
    {
        if (id < 0 && candidate.status == EeThreadStatus::Dormant && candidate.invocations.empty())
        {
            return candidate;
        }
    }

    GuestThread dispatcher{};
    dispatcher.id = m_nextInvocationThreadId--;
    dispatcher.initialPriority = 0;
    dispatcher.currentPriority = 0;
    dispatcher.status = EeThreadStatus::Dormant;
    return m_threads.emplace(dispatcher.id, std::move(dispatcher)).first->second;
}

void EeScheduler::enqueueReady(GuestThread &item, bool front)
{
    assert(item.currentPriority >= 0 && item.currentPriority < kPriorityCount);
    item.status = EeThreadStatus::Ready;
    auto &queue = m_readyQueues[item.currentPriority];
    if (front)
    {
        queue.push_front(item.id);
    }
    else
    {
        queue.push_back(item.id);
    }
}

void EeScheduler::removeReady(GuestThread &item)
{
    if (item.status != EeThreadStatus::Ready)
    {
        return;
    }
    auto &queue = m_readyQueues[item.currentPriority];
    auto it = std::find(queue.begin(), queue.end(), item.id);
    assert(it != queue.end());
    queue.erase(it);
}

GuestThread *EeScheduler::selectReady()
{
    for (auto &queue : m_readyQueues)
    {
        if (queue.empty())
        {
            continue;
        }
        const int id = queue.front();
        queue.pop_front();
        GuestThread *selected = thread(id);
        assert(selected != nullptr);
        assert(selected->status == EeThreadStatus::Ready);
        return selected;
    }
    return nullptr;
}

void EeScheduler::makeRunning(GuestThread &item)
{
    assert(m_currentThreadId == 0);
    assert(item.status == EeThreadStatus::Ready);
    item.status = EeThreadStatus::Running;
    m_currentThreadId = item.id;
    renewTimeSlice();
}

void EeScheduler::makeDormant(GuestThread &item)
{
    removeReady(item);
    removeFromWaitObject(item);
    item.status = EeThreadStatus::Dormant;
    item.wait = {};
    item.resumeCompletion = {};
    item.suspendCount = 0;
    item.wakeupCount = 0;
    item.invocations.clear();
}

void EeScheduler::removeFromWaitObject(GuestThread &item)
{
    const int id = item.id;
    if (item.wait.reason == EeWaitReason::Semaphore)
    {
        const int objectId = std::get<EeSemaphoreWait>(item.wait.payload).id;
        if (EeSemaphore *object = semaphore(objectId))
        {
            auto it = std::find(object->waiters.begin(), object->waiters.end(), id);
            if (it != object->waiters.end())
            {
                object->waiters.erase(it);
            }
        }
    }
    else if (item.wait.reason == EeWaitReason::EventFlag)
    {
        const int objectId = std::get<EeEventFlagWait>(item.wait.payload).id;
        if (EeEventFlag *object = eventFlag(objectId))
        {
            auto it = std::find(object->waiters.begin(), object->waiters.end(), id);
            if (it != object->waiters.end())
            {
                object->waiters.erase(it);
            }
        }
    }
    item.wait = {};
}

void EeScheduler::blockCurrent(EeWaitState wait)
{
    GuestThread *self = currentThread();
    assert(self != nullptr);
    self->wait = std::move(wait);
    self->status = self->suspendCount == 0 ? EeThreadStatus::Waiting : EeThreadStatus::WaitingSuspended;
    m_currentThreadId = 0;
    publishSnapshot();
    throw EeDispatcherTransfer{};
}

void EeScheduler::makeReady(GuestThread &item, int result, bool interruptSafe)
{
    auto completion = std::move(item.wait.completion);
    item.wait = {};
    setReturnS32(&item.activeContext(), result);
    item.resumeCompletion = std::move(completion);
    if (item.suspendCount != 0)
    {
        item.status = EeThreadStatus::Suspended;
        return;
    }
    enqueueReady(item);
    requestPreemptionIfHigher(item, interruptSafe);
}

void EeScheduler::requestPreemptionIfHigher(const GuestThread &readyThread, bool interruptSafe)
{
    const GuestThread *running = currentThread();
    if (!running || readyThread.currentPriority >= running->currentPriority)
    {
        return;
    }
    m_rescheduleRequested = true;
    if (interruptSafe || m_insideInterrupt)
    {
        m_checkpointPending.store(true, std::memory_order_release);
    }
}

void EeScheduler::applyPendingPreemption()
{
    if (!m_rescheduleRequested)
    {
        return;
    }
    if (m_currentThreadId == 0)
    {
        m_rescheduleRequested = false;
        m_timeSliceExpired = false;
        return;
    }
    GuestThread *self = currentThread();
    assert(self != nullptr);
    enqueueReady(*self, !m_timeSliceExpired);
    m_currentThreadId = 0;
    m_rescheduleRequested = false;
    m_timeSliceExpired = false;
}

void EeScheduler::processPendingEvents()
{
    assertExecutor();
    processDueDeadlines();
    const uint32_t timerInterrupts = m_pendingEeTimerInterrupts;
    m_pendingEeTimerInterrupts = 0u;
    for (uint32_t timer = 0u; timer < 4u; ++timer)
    {
        if ((timerInterrupts & (1u << timer)) != 0u)
        {
            dispatchIrq(false, 9u + timer);
        }
    }
    std::deque<EeEvent> pending;
    {
        std::lock_guard lock(m_eventMutex);
        pending.swap(m_events);
    }
    for (const EeEvent &event : pending)
    {
        processEvent(event);
    }

    {
        std::lock_guard lock(m_eventMutex);
        const uint64_t nextEventCycle = m_nextDeadlineCycle.load(std::memory_order_acquire);
        const bool cycleEventDue = nextEventCycle != 0u && m_eeCycle >= nextEventCycle;
        const bool pendingWork = !m_events.empty() || cycleEventDue || m_stopRequested.load(std::memory_order_acquire);
        m_checkpointPending.store(pendingWork, std::memory_order_release);
    }
    applyPendingPreemption();
}

void EeScheduler::processDueDeadlines()
{
    bool caughtUp = false;
    for (;;)
    {
        std::vector<ScheduledEvent> due;
        std::chrono::steady_clock::time_point pacingDeadline{};
        {
            std::unique_lock lock(m_eventMutex);
            const auto now = std::chrono::steady_clock::now();
            // Real-time VBlank (session 16, 4 #152): a PS2's VBlank interrupt fires on the wall
            // clock whatever the EE is doing. Ours also waits for the EE's cycle count, which heavy
            // guest work (a load step: decompression, data setup) under-counts - so the game's
            // frame clock fell up to ~100 ms behind during loads and then caught up in a burst
            // ("slows down, then speeds up"). A VBlankStart whose host deadline passed more than
            // kVBlankLagTolerance ago is delivered now, with the cycle count advanced to it.
            // PS2X_VBLANK_STRICT=1 keeps the pure cycle gate (deterministic runs).
            // One at a time, and only once the previous VBlank's handlers have run: after a long
            // stall every missed VBlank is already overdue, and catching them all up in this loop
            // queued dozens of vsync callbacks that the dispatcher then nested on one thread until
            // the invocation stacks ran out. Missed VBlanks are still all delivered, back to back.
            const GuestThread *running = currentThread();
            const bool inInvocation = running != nullptr && !running->invocations.empty();
            if (realtimeVBlank() && !caughtUp && !inInvocation && m_pendingInvocations.empty())
            {
                uint64_t catchUp = 0u;
                for (const ScheduledEvent &item : m_deadlines)
                {
                    if (item.event.type != EeEventType::VBlankStart || item.deadlineCycle <= m_eeCycle)
                        continue;
                    if (item.hostDeadline + kVBlankLagTolerance <= now)
                    {
                        catchUp = std::max(catchUp, item.deadlineCycle);
                        continue;
                    }
                    // Between VBlanks too (4 #154): the cycle count may not trail the wall clock -
                    // measured back from this VBlank's host deadline - by more than kEeLagTolerance.
                    // The EE timers run off it, and a guest spin on them ("demux until T0 reaches
                    // 500", 0.87 ms on the hardware) took ~20 ms of host time in Amplitude's movie
                    // player, so every frame missed its field and the intro played at ~17 fps.
                    if (item.hostDeadline > now)
                    {
                        const auto ahead = std::chrono::duration_cast<std::chrono::nanoseconds>(item.hostDeadline - now);
                        const uint64_t aheadCycles = static_cast<uint64_t>(ahead.count()) * kEeClockHz / 1000000000ull;
                        if (aheadCycles < item.deadlineCycle)
                        {
                            const uint64_t floorCycle = item.deadlineCycle - aheadCycles;
                            if (floorCycle > m_eeCycle + kEeLagToleranceCycles)
                                catchUp = std::max(catchUp, floorCycle);
                        }
                    }
                }
                if (catchUp > m_eeCycle)
                {
                    lock.unlock();
                    uint64_t remaining = catchUp - m_eeCycle;
                    while (remaining > 0u)
                    {
                        const uint32_t step = static_cast<uint32_t>(std::min<uint64_t>(remaining, 0x7FFFFFFFu));
                        accountCycles(step);
                        remaining -= step;
                    }
                    ++m_vblankCatchUps;
                    caughtUp = true;
                    lock.lock();
                }
            }
            for (const ScheduledEvent &item : m_deadlines)
            {
                if (item.deadlineCycle <= m_eeCycle &&
                    (pacingDeadline == std::chrono::steady_clock::time_point{} ||
                     item.hostDeadline < pacingDeadline))
                {
                    pacingDeadline = item.hostDeadline;
                }
            }

            if (pacingDeadline == std::chrono::steady_clock::time_point{})
            {
                updateNextDeadline();
                return;
            }

            if (now < pacingDeadline)
            {
                {
                    // PS2X_EE_SWITCH_TRACE (TEMP diag, session 20): pacing waits in the range.
                    static const std::pair<uint64_t, uint64_t> s_range = []()
                    {
                        const char *value = std::getenv("PS2X_EE_SWITCH_TRACE");
                        if (value == nullptr)
                            return std::pair<uint64_t, uint64_t>{1u, 0u};
                        const char *dash = std::strchr(value, '-');
                        return std::pair<uint64_t, uint64_t>{std::strtoull(value, nullptr, 10),
                                                             dash ? std::strtoull(dash + 1, nullptr, 10) : ~0ull};
                    }();
                    if (m_vsyncTick >= s_range.first && m_vsyncTick <= s_range.second)
                    {
                        int type = -1;
                        uint32_t id = 0u;
                        for (const ScheduledEvent &item : m_deadlines)
                            if (item.hostDeadline == pacingDeadline)
                            {
                                type = static_cast<int>(item.event.type);
                                id = static_cast<uint32_t>(item.event.id);
                            }
                        const int64_t nowNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                  now.time_since_epoch()).count();
                        std::fprintf(stderr, "[ee-pace] tick=%llu line=%.1f wait=%.2fms event type=%d id=%u\n",
                                     (unsigned long long)m_vsyncTick, std::fmod(ps2VideoTimelineLines(nowNs), 525.0),
                                     std::chrono::duration<double, std::milli>(pacingDeadline - now).count(), type, id);
                    }
                }
                m_eventCv.wait_until(lock, pacingDeadline, [this]()
                                     { return !m_events.empty() ||
                                              m_stopRequested.load(std::memory_order_acquire); });
                if (!m_events.empty() || m_stopRequested.load(std::memory_order_acquire))
                {
                    updateNextDeadline();
                    return;
                }
            }

            const auto pacedNow = std::chrono::steady_clock::now();
            auto firstFuture = std::partition(m_deadlines.begin(), m_deadlines.end(),
                                              [this, pacedNow](const ScheduledEvent &item)
                                              { return item.deadlineCycle <= m_eeCycle &&
                                                       item.hostDeadline <= pacedNow; });
            due.insert(due.end(),
                       std::make_move_iterator(m_deadlines.begin()),
                       std::make_move_iterator(firstFuture));
            m_deadlines.erase(m_deadlines.begin(), firstFuture);
            updateNextDeadline();
        }

        std::sort(due.begin(), due.end(), [](const ScheduledEvent &left, const ScheduledEvent &right)
                  {
                      if (left.deadlineCycle != right.deadlineCycle)
                      {
                          return left.deadlineCycle < right.deadlineCycle;
                      }
                      if (left.event.type != right.event.type)
                      {
                          return left.event.type < right.event.type;
                      }
                      if (left.event.id != right.event.id)
                      {
                          return left.event.id < right.event.id;
                      }
                      return left.sequence < right.sequence; });

        if (due.empty())
        {
            return;
        }

        for (ScheduledEvent &scheduled : due)
        {
            if (scheduled.event.type == EeEventType::VBlankStart)
            {
                if (vblankStatsOn())
                {
                    noteVBlank(scheduled.hostDeadline);
                    static uint32_t s_clockVBlanks = 0u;
                    if (++s_clockVBlanks % 120u == 0u)
                    {
                        const double hostMs = std::chrono::duration<double, std::milli>(
                                                  std::chrono::steady_clock::now() - g_eeStartWall).count();
                        const double guestMs = static_cast<double>(m_eeCycle) * 1000.0 / static_cast<double>(kEeClockHz);
                        std::fprintf(stderr, "[clock] guest %.3fs host %.3fs drift %+.1fms | vblank %llu (%+.1fms vs %.3fms each)\n",
                                     guestMs / 1000.0, hostMs / 1000.0, guestMs - hostMs,
                                     static_cast<unsigned long long>(m_vsyncTick),
                                     static_cast<double>(g_guestTimeNs.load(std::memory_order_relaxed)) * 1e-6 - hostMs,
                                     static_cast<double>(hostGuestFramePeriodNs()) * 1e-6);
                        perfreport::addClockDrift(guestMs - hostMs);
                    }
                }
                ps2GameHooksOnVBlank();
                ps2CheatsOnVBlank(m_rdram); // the menu's cheat switches (session 23)
                ps2LauncherOnVBlank(m_rdram); // the launcher holds the title's attract demo (session 23)
                ps2FpuApplyGuestMode(); // in case host code on this thread reset MXCSR (4 #168)
                // Session 24: the boot's turbo just ended (the title is up) - real time from now on:
                // the ladder restarts here, and the [clock] line's reference moves with it.
                auto previousHost = scheduled.hostDeadline;
                if (g_turboEnded.exchange(false, std::memory_order_acq_rel))
                {
                    const auto now = std::chrono::steady_clock::now();
                    previousHost = now;
                    const double guestS = static_cast<double>(m_eeCycle) / static_cast<double>(kEeClockHz);
                    const double wallS = std::chrono::duration<double>(now - g_eeStartWall).count();
                    std::fprintf(stderr, "[boot] fast start over: %.1f s of the game's time in %.1f s\n", guestS, wallS);
                    g_eeStartWall = now - std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                              std::chrono::duration<double>(guestS));
                }
                scheduleEvent(scheduled.deadlineCycle + kVBlankDurationCycles,
                              vblankHostDeadline(previousHost, kVBlankDuration),
                              EeEvent{EeEventType::VBlankEnd, 0, m_vsyncTick + 1u});
                // With vsync on and a lockable display, the next VBlank lands on the display's own
                // refresh grid (hostDisplayLockedDeadline, session 18) instead of 16.667 ms on.
                const int64_t periodNs = hostGuestFramePeriodNs();
                auto nextStart = vblankHostDeadline(previousHost, std::chrono::nanoseconds(periodNs));
                if (!g_uncapped && !turbo() && hostDisplayLocked())
                {
                    const int64_t previousNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                   previousHost.time_since_epoch()).count();
                    const int64_t nominalNs = periodNs;
                    nextStart = std::chrono::steady_clock::time_point(std::chrono::duration_cast<
                        std::chrono::steady_clock::duration>(std::chrono::nanoseconds(
                        hostDisplayLockedDeadline(previousNs, nominalNs))));
                }
                scheduleEvent(scheduled.deadlineCycle + vblankPeriodCycles(periodNs), nextStart,
                              EeEvent{EeEventType::VBlankStart, 0, 0});
                // The field this VBlank starts, for HBLANK-clocked EE timers (ps2_video_timeline.h).
                if (!g_uncapped && !turbo())
                {
                    const auto toNs = [](std::chrono::steady_clock::time_point t)
                    {
                        return std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count();
                    };
                    ps2VideoTimelineField(m_vsyncTick + 1u, toNs(std::chrono::steady_clock::now()), toNs(nextStart));
                }
            }
            processEvent(scheduled.event);
            if (scheduled.event.type == EeEventType::VBlankStart)
                latency::vblank(m_vsyncTick); // PS2X_LATENCY_STATS (session 23)
        }
    }
}

// PS2X_VSYNC_PEEK=<spec>[,<spec>...] (+ PS2X_VSYNC_PEEK_FROM / _TO, vsync ticks): the same
// pointer-chasing spec as PS2X_PEEK, but sampled SYNCHRONOUSLY at every VBlankStart on the guest
// thread and printed as floats. PS2X_PEEK is a polling thread on a 2 s period, which cannot see a
// value that jumps and holds within one musical bar (about 120 vsyncs) - the user-reported note
// track behaviour this exists to measure (AMPLITUDE_RECOMP.md 4 #132). Sampling here also means
// the EE is between instructions, so a multi-word object is never read half-updated.
//
// A spec ending in 'x' (e.g. "43B020:8x") prints hex instead - for pointers and flags.
namespace
{
    struct VsyncPeekRange
    {
        unsigned int address;
        std::vector<unsigned int> hops;
        unsigned int words;
        bool hex;
    };

    struct VsyncPeekConfig
    {
        std::vector<VsyncPeekRange> ranges;
        unsigned long long from = 0ull;
        unsigned long long to = ~0ull;
    };

    const VsyncPeekConfig &vsyncPeekConfig()
    {
        static const VsyncPeekConfig s_config = []()
        {
            VsyncPeekConfig config;
            const char *env = std::getenv("PS2X_VSYNC_PEEK");
            if (!env || !*env)
                return config;
            for (const char *cursor = env; *cursor;)
            {
                char *stop = nullptr;
                const unsigned long address = std::strtoul(cursor, &stop, 16);
                if (stop == cursor)
                    break;
                VsyncPeekRange range{(unsigned int)(address & 0x01FFFFFFu), {}, 1u, false};
                while (*stop == '/')
                    range.hops.push_back((unsigned int)std::strtoul(stop + 1, &stop, 16));
                if (*stop == ':')
                {
                    unsigned long words = std::strtoul(stop + 1, &stop, 10);
                    range.words = (unsigned int)((words == 0ul) ? 1ul : (words > 64ul ? 64ul : words));
                }
                if (*stop == 'x')
                {
                    range.hex = true;
                    ++stop;
                }
                config.ranges.push_back(std::move(range));
                while (*stop == ',' || *stop == ' ')
                    ++stop;
                cursor = stop;
            }
            if (const char *from = std::getenv("PS2X_VSYNC_PEEK_FROM"))
                config.from = std::strtoull(from, nullptr, 10);
            if (const char *to = std::getenv("PS2X_VSYNC_PEEK_TO"))
                config.to = std::strtoull(to, nullptr, 10);
            return config;
        }();
        return s_config;
    }

    const bool g_vsyncPeekEnabled = []()
    {
        const char *env = std::getenv("PS2X_VSYNC_PEEK");
        return env != nullptr && *env != 0;
    }();

    void vsyncPeek(unsigned long long tick, const uint8_t *rdram)
    {
        const VsyncPeekConfig &config = vsyncPeekConfig();
        if (!rdram || config.ranges.empty() || tick < config.from || tick > config.to)
            return;
        std::string line = "[vpeek] tick=" + std::to_string(tick);
        char field[48];
        for (const VsyncPeekRange &range : config.ranges)
        {
            unsigned int start = range.address;
            bool broken = false;
            for (const unsigned int hop : range.hops)
            {
                unsigned int pointer = 0u;
                std::memcpy(&pointer, rdram + (start & 0x01FFFFFFu), sizeof(pointer));
                if ((pointer & 0x01FFFFFFu) == 0u)
                {
                    broken = true;
                    break;
                }
                start = ((pointer & 0x01FFFFFFu) + hop) & 0x01FFFFFFu;
            }
            line += " |";
            if (broken)
            {
                line += " <null>";
                continue;
            }
            for (unsigned int i = 0; i < range.words; ++i)
            {
                const unsigned int at = (start + i * 4u) & 0x01FFFFFFu;
                if (range.hex)
                {
                    unsigned int word = 0u;
                    std::memcpy(&word, rdram + at, sizeof(word));
                    std::snprintf(field, sizeof(field), " %08X", word);
                }
                else
                {
                    float value = 0.0f;
                    std::memcpy(&value, rdram + at, sizeof(value));
                    std::snprintf(field, sizeof(field), " %.7g", value);
                }
                line += field;
            }
        }
        std::fprintf(stderr, "%s\n", line.c_str());
    }
}

void EeScheduler::processEvent(const EeEvent &event)
{
    switch (event.type)
    {
    case EeEventType::Stop:
        requestStop();
        break;
    case EeEventType::VBlankStart:
        ++m_vsyncTick;
        g_guestTimeNs.fetch_add(static_cast<uint64_t>(hostGuestFramePeriodNs()), std::memory_order_relaxed);
        m_runtime.memory().gs().vsyncTick.store(m_vsyncTick, std::memory_order_release);
        if (g_vsyncPeekEnabled)
            vsyncPeek(m_vsyncTick, m_rdram);
        if ((m_vsyncTick & 1u) != 0u)
        {
            m_runtime.memory().gs().csr.fetch_or(0x2000ull, std::memory_order_acq_rel);
        }
        else
        {
            m_runtime.memory().gs().csr.fetch_and(~0x2000ull, std::memory_order_acq_rel);
        }
        writeGuestU32(m_vsyncFlagAddress, 1u);
        if (m_vsyncTickAddress != 0u)
        {
            const uint32_t physical = m_vsyncTickAddress & 0x1FFFFFFFu;
            if (m_rdram && physical <= PS2_RAM_SIZE - sizeof(uint64_t))
            {
                std::memcpy(m_rdram + physical, &m_vsyncTick, sizeof(m_vsyncTick));
            }
        }
        m_vsyncFlagAddress = 0u;
        m_vsyncTickAddress = 0u;
        completeVSync(m_vsyncTick);
        if (m_gsVSyncCallback != 0u && m_runtime.hasFunction(m_gsVSyncCallback))
        {
            GuestInvocation invocation{};
            invocation.kind = GuestInvocationKind::GsCallback;
            invocation.context.pc = m_gsVSyncCallback;
            SET_GPR_U32(&invocation.context, 4, static_cast<uint32_t>(m_vsyncTick));
            SET_GPR_U32(&invocation.context, 28, m_gsVSyncCallbackGp);
            SET_GPR_U32(&invocation.context, 29, m_gsVSyncCallbackSp);
            SET_GPR_U32(&invocation.context, 31, 0u);
            queueInvocation(std::move(invocation));
        }
        dispatchIrq(false, 2u);
        break;
    case EeEventType::ExternalWake:
        completeExternalWait(event.id, event.value, KE_OK);
        break;
    case EeEventType::VBlankEnd:
        dispatchIrq(false, 3u);
        break;
    case EeEventType::Dmac:
        break;
    case EeEventType::Alarm:
    {
        auto it = m_alarms.find(static_cast<int>(event.id));
        if (it == m_alarms.end())
        {
            break;
        }
        const EeAlarm alarm = it->second;
        m_alarms.erase(it);
        GuestInvocation invocation{};
        invocation.kind = GuestInvocationKind::Alarm;
        invocation.context.pc = alarm.handler;
        SET_GPR_U32(&invocation.context, 4, static_cast<uint32_t>(alarm.id));
        SET_GPR_U32(&invocation.context, 5, static_cast<uint32_t>(alarm.ticks));
        SET_GPR_U32(&invocation.context, 6, alarm.argument);
        SET_GPR_U32(&invocation.context, 28, alarm.gp);
        SET_GPR_U32(&invocation.context, 29, alarm.sp);
        SET_GPR_U32(&invocation.context, 31, 0u);
        queueInvocation(std::move(invocation));
        break;
    }
    }
}

void EeScheduler::finishEventWaiters(EeEventFlag &flag, bool interruptSafe)
{
    for (auto it = flag.waiters.begin(); it != flag.waiters.end();)
    {
        GuestThread *waiter = thread(*it);
        assert(waiter != nullptr);
        const EeEventFlagWait wait = std::get<EeEventFlagWait>(waiter->wait.payload);
        if (!eventCondition(flag.bits, wait.bits, wait.mode))
        {
            ++it;
            continue;
        }
        const uint32_t observed = flag.bits;
        writeGuestU32(wait.resultAddress, observed);
        if ((wait.mode & WEF_CLEAR_ALL) != 0u)
        {
            flag.bits = 0;
        }
        else if ((wait.mode & WEF_CLEAR) != 0u)
        {
            flag.bits &= ~wait.bits;
        }
        it = flag.waiters.erase(it);
        makeReady(*waiter, KE_OK, interruptSafe);
    }
}

bool EeScheduler::eventCondition(uint32_t current, uint32_t requested, uint32_t mode)
{
    return (mode & WEF_OR) != 0u ? (current & requested) != 0u
                                 : (current & requested) == requested;
}

int EeScheduler::waitObjectId(const EeWaitState &wait)
{
    switch (wait.reason)
    {
    case EeWaitReason::Semaphore:
        return std::get<EeSemaphoreWait>(wait.payload).id;
    case EeWaitReason::EventFlag:
        return std::get<EeEventFlagWait>(wait.payload).id;
    default:
        return 0;
    }
}

void EeScheduler::writeGuestU32(uint32_t address, uint32_t value)
{
    if (address == 0u)
    {
        return;
    }
    const uint32_t physical = address & 0x1FFFFFFFu;
    if (!m_rdram || physical > PS2_RAM_SIZE - sizeof(value))
    {
        return;
    }
    std::memcpy(m_rdram + physical, &value, sizeof(value));
}

namespace
{
    // PS2X_EE_WAIT=1: how much of the guest thread's wall clock is spent in waitForEvent, i.e.
    // idle because no guest thread is ready and the next scheduled deadline has not arrived.
    // An ETW profile cannot tell this apart from a raster-pool wait or a GS-mutex wait - all
    // three are ZwWaitForAlertByThreadId at the innermost frame - and nothing has ever measured
    // it, so it was not even on session 13's candidate list for the 27.6 ms of blocking.
    const bool g_eeWaitStatsEnabled = []()
    {
        const char *value = std::getenv("PS2X_EE_WAIT");
        return value != nullptr && *value != 0 && *value != '0';
    }();

    void recordEeWait(std::chrono::steady_clock::time_point start, bool signaled)
    {
        static std::chrono::steady_clock::time_point s_windowStart{};
        static uint64_t s_nanos = 0u;
        static uint64_t s_calls = 0u;
        static uint64_t s_timedOut = 0u;

        const auto now = std::chrono::steady_clock::now();
        s_nanos += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(now - start).count());
        ++s_calls;
        if (!signaled)
            ++s_timedOut;
        if (s_windowStart.time_since_epoch().count() == 0)
        {
            s_windowStart = now;
            return;
        }
        const double windowMs = std::chrono::duration<double, std::milli>(now - s_windowStart).count();
        if (windowMs < 2000.0)
            return;
        std::fprintf(stderr, "[eewait] window=%.0fms waitMs=%.1f (%.1f%%) calls=%llu timedOut=%llu\n",
                     windowMs, static_cast<double>(s_nanos) / 1.0e6,
                     100.0 * (static_cast<double>(s_nanos) / 1.0e6) / windowMs,
                     (unsigned long long)s_calls, (unsigned long long)s_timedOut);
        std::fflush(stderr);
        s_windowStart = now;
        s_nanos = 0u;
        s_calls = 0u;
        s_timedOut = 0u;
    }
}

void EeScheduler::waitForEvent()
{
    const std::chrono::steady_clock::time_point waitStart =
        g_eeWaitStatsEnabled ? std::chrono::steady_clock::now()
                             : std::chrono::steady_clock::time_point{};
    std::unique_lock lock(m_eventMutex);
    if (!m_events.empty() || m_stopRequested.load(std::memory_order_acquire))
    {
        if (g_eeWaitStatsEnabled)
            recordEeWait(waitStart, true);
        return;
    }
    const uint64_t timerCycles = m_runtime.memory().cyclesUntilNextEeTimerInterrupt();
    const bool hasTimerDeadline = timerCycles != std::numeric_limits<uint64_t>::max();
    if (m_deadlines.empty() && !hasTimerDeadline)
    {
        m_eventCv.wait(lock, [this]()
                       { return !m_events.empty() || m_stopRequested.load(std::memory_order_acquire); });
        if (g_eeWaitStatsEnabled)
            recordEeWait(waitStart, true);
        return;
    }

    uint64_t deadlineCycle = 0u;
    auto hostDeadline = std::chrono::steady_clock::time_point::max();
    if (!m_deadlines.empty())
    {
        const auto next = std::min_element(m_deadlines.begin(), m_deadlines.end(),
                                           [](const ScheduledEvent &left, const ScheduledEvent &right)
                                           {
                                               if (left.deadlineCycle != right.deadlineCycle)
                                               {
                                                   return left.deadlineCycle < right.deadlineCycle;
                                               }
                                               return left.sequence < right.sequence;
                                           });
        deadlineCycle = next->deadlineCycle;
        hostDeadline = next->hostDeadline;
    }
    if (hasTimerDeadline)
    {
        const auto timerHostDeadline = std::chrono::steady_clock::now() + eeCyclesToHostDuration(timerCycles);
        if (timerHostDeadline < hostDeadline)
        {
            deadlineCycle = m_eeCycle + timerCycles;
            hostDeadline = timerHostDeadline;
        }
    }

    const bool signaled = m_eventCv.wait_until(lock, hostDeadline, [this]()
                                               { return !m_events.empty() ||
                                                        m_stopRequested.load(std::memory_order_acquire); });
    if (g_eeWaitStatsEnabled)
        recordEeWait(waitStart, signaled);
    if (!signaled)
    {
        const uint64_t elapsed = deadlineCycle > m_eeCycle ? deadlineCycle - m_eeCycle : 0u;
        lock.unlock();
        uint64_t remaining = elapsed;
        while (remaining > 0u)
        {
            const uint32_t step = static_cast<uint32_t>(std::min<uint64_t>(remaining, std::numeric_limits<uint32_t>::max()));
            accountCycles(step);
            remaining -= step;
        }
        m_checkpointPending.store(true, std::memory_order_release);
    }
}

void EeScheduler::scheduleEvent(uint64_t deadlineCycle,
                                std::chrono::steady_clock::time_point hostDeadline,
                                EeEvent event)
{
    {
        std::lock_guard lock(m_eventMutex);
        m_deadlines.push_back(ScheduledEvent{deadlineCycle, hostDeadline, event, ++m_eventSequence});
        updateNextDeadline();
    }
    if (event.type == EeEventType::VBlankStart)
        m_vblankHostDeadlineNs.store(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                         hostDeadline.time_since_epoch()).count(),
                                     std::memory_order_release);
    m_eventCv.notify_one();
}

// The real-time VBlank "interrupt" (4 #152). Sleeps until the pending VBlankStart's host deadline
// plus the tolerance; if that VBlank is still pending (the EE is busy in guest work its cycle count
// under-counts), raises m_checkpointPending so the EE's next checkpoint delivers it.
void EeScheduler::vblankPacerLoop()
{
    capture::nameThisThread("VBlankPacer");
    while (!m_stopRequested.load(std::memory_order_acquire))
    {
        const int64_t deadline = m_vblankHostDeadlineNs.load(std::memory_order_acquire);
        if (deadline == 0 || turbo()) // the boot's turbo: no wall-clock VBlank to keep up with
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            continue;
        }
        // A checkpoint every millisecond, so processDueDeadlines can hold the cycle count to the
        // wall clock between VBlanks as well as deliver a late one.
        // Session 32: a VBlank already overdue (the EE behind - all the time on a slow CPU) left
        // `wake` in the past, so sleep_until returned at once and this loop SPUN until the EE got to
        // a checkpoint: 17% of a core on a 2-core Celeron (up to 52% on a 4-core laptop), taken from
        // the very thread it was waiting for. Overdue = the flag is already up: look again in 1 ms.
        // PS2X_PACER_OLD=1: the spinning loop (the A/B).
        static const bool s_oldPacer = []()
        {
            const char *value = std::getenv("PS2X_PACER_OLD");
            return value != nullptr && *value == '1';
        }();
        const auto now = std::chrono::steady_clock::now();
        const auto wake = std::chrono::steady_clock::time_point(std::chrono::nanoseconds(deadline)) +
                          kVBlankLagTolerance + std::chrono::microseconds(250);
        std::this_thread::sleep_until(wake > now || s_oldPacer ? std::min(wake, now + std::chrono::milliseconds(1))
                                                               : now + std::chrono::milliseconds(1));
        if (!m_stopRequested.load(std::memory_order_acquire))
            m_checkpointPending.store(true, std::memory_order_release);
    }
}

void EeScheduler::updateNextDeadline()
{
    if (m_deadlines.empty())
    {
        m_nextDeadlineCycle.store(0u, std::memory_order_release);
        return;
    }
    const auto it = std::min_element(m_deadlines.begin(), m_deadlines.end(),
                                     [](const ScheduledEvent &left, const ScheduledEvent &right)
                                     {
                                         if (left.deadlineCycle != right.deadlineCycle)
                                         {
                                             return left.deadlineCycle < right.deadlineCycle;
                                         }
                                         return left.sequence < right.sequence;
                                     });
    m_nextDeadlineCycle.store(it->deadlineCycle, std::memory_order_release);
}

bool EeScheduler::hasReadyAtOrAbovePriority(int priority) const
{
    const int last = std::clamp(priority, 0, kPriorityCount - 1);
    for (int p = 0; p <= last; ++p)
    {
        if (!m_readyQueues[static_cast<size_t>(p)].empty())
        {
            return true;
        }
    }
    return false;
}

void EeScheduler::renewTimeSlice()
{
    m_sliceEndCycle = m_eeCycle + kDefaultTimeSliceCycles;
    m_timeSliceExpired = false;
}

void EeScheduler::copyMainContextToRuntime()
{
    const GuestThread *main = thread(kMainThreadId);
    if (main)
    {
        m_runtime.m_cpuContext = main->context;
    }
}

uint64_t ps2GuestTimeMicroseconds()
{
    return g_guestTimeNs.load(std::memory_order_relaxed) / 1000u;
}
