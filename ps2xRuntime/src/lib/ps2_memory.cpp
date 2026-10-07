#include "runtime/ps2_memory.h"
#include "runtime/ps2_gfx_census.h"
#include "runtime/ps2_perf_report.h"
#include "runtime/ps2_latency.h"
#include "runtime/ps2_audio_mixer.h" // TEMP diag
#include "runtime/ps2_harmonix_synth.h"
#include "runtime/ps2_address.h"
#include "runtime/ps2_ipu.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/gs_gpu_backend.h"
#include "ps2_log.h"
#include <atomic>
#include <chrono>
#include <set>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <algorithm>
#include <string>
#include <vector>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <iostream>
#include <thread>
#include "runtime/ps2_host_settings.h"
#include <condition_variable>
#include <deque>
#include "ThreadNaming.h"
#include "runtime/ps2_video_timeline.h"
#if defined(_MSC_VER)
#include <intrin.h> // _ReturnAddress, for PS2X_VIF1_ASYNC_STATS (TEMP diag)
#endif
#if defined(_WIN32)
extern "C" __declspec(dllimport) unsigned long __stdcall GetCurrentProcessorNumber(void); // TEMP diag
#endif

namespace
{
    constexpr uint32_t kDmacSpr0Channel = 0x1000D000u;      // SPR0: scratchpad -> memory
    constexpr uint32_t kDmacSpr1Channel = 0x1000D400u;      // SPR1: memory -> scratchpad
    constexpr uint32_t kDmacIpuFromChannel = 0x1000B000u;   // D3: IPU -> memory
    constexpr uint32_t kDmacIpuToChannel = 0x1000B400u;     // D4: memory -> IPU
    constexpr uint32_t kDmacStat = 0x1000E010u;
    constexpr uint32_t kDmacRingBufferSize = 0x1000E040u;   // D_RBSR (ring mask)
    constexpr uint32_t kDmacRingBufferOffset = 0x1000E050u; // D_RBOR (ring base)
    constexpr uint32_t kDmacMfdVif1 = 2u;
    constexpr uint32_t kDmacMfdGif = 3u;

    // The game wrote DISPFB1/2 - its flip (session 23). Session 33: where it waits while the GPU
    // is too far behind (GSGpuBackendNoteGuestFlip).
    void dispfbWritten()
    {
        const uint64_t before = latency::flipCount();
        latency::dispfbWrite();
        const uint64_t after = latency::flipCount();
        if (after != before)
            GSGpuBackendNoteGuestFlip(after);
    }

    inline void inRange(uint32_t offset, size_t bytes, size_t regionSize, const char *op, uint32_t address)
    {
        if (static_cast<uint64_t>(offset) + static_cast<uint64_t>(bytes) > static_cast<uint64_t>(regionSize))
        {
            throw std::runtime_error(std::string(op) + " out-of-bounds at address: 0x" + std::to_string(address));
        }
    }

    template <typename T>
    inline T loadScalar(const uint8_t *base, uint32_t offset, size_t regionSize, const char *op, uint32_t address)
    {
        inRange(offset, sizeof(T), regionSize, op, address);
        T value{};
        std::memcpy(&value, base + offset, sizeof(T));
        return value;
    }

    template <typename T>
    inline void storeScalar(uint8_t *base, uint32_t offset, size_t regionSize, T value, const char *op, uint32_t address)
    {
        inRange(offset, sizeof(T), regionSize, op, address);
        std::memcpy(base + offset, &value, sizeof(T));
    }

    inline bool isGsPrivReg(uint32_t addr)
    {
        return Ps2AddressInRange(addr, PS2_GS_PRIV_REG_BASE, PS2_GS_PRIV_REG_SIZE);
    }

    inline bool isIoRegister(uint32_t addr)
    {
        return Ps2AddressInRange(addr, PS2_IO_BASE, PS2_IO_SIZE);
    }

    inline uint64_t *gsRegPtr(GSRegisters &gs, uint32_t addr)
    {
        // Support both 64-bit base offsets and +4 dword aliases.
        uint32_t off = (addr - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        switch (off)
        {
        case 0x0000:
            return &gs.pmode;
        case 0x0010:
            return &gs.smode1;
        case 0x0020:
            return &gs.smode2;
        case 0x0030:
            return &gs.srfsh;
        case 0x0040:
            return &gs.synch1;
        case 0x0050:
            return &gs.synch2;
        case 0x0060:
            return &gs.syncv;
        case 0x0070:
            return &gs.dispfb1;
        case 0x0080:
            return &gs.display1;
        case 0x0090:
            return &gs.dispfb2;
        case 0x00A0:
            return &gs.display2;
        case 0x00B0:
            return &gs.extbuf;
        case 0x00C0:
            return &gs.extdata;
        case 0x00D0:
            return &gs.extwrite;
        case 0x00E0:
            return &gs.bgcolor;
        // CSR (offset 0x1000) is intentionally not handled here: it is
        // std::atomic<uint64_t> and no longer converts to uint64_t*. Callers must
        // check for offset 0x1000 themselves and go through writeCsrHalf/
        // writeCsrFull/gs.csr.load() instead of gsRegPtr().
        case 0x1010:
            return &gs.imr;
        case 0x1040:
            return &gs.busdir;
        case 0x1080:
            return &gs.siglblid;
        default:
            return nullptr;
        }
    }

    constexpr uint32_t kGsCsrRegOffset = 0x1000u;

    // Atomically apply a 32-bit write to one half (off=0 low dword, off=4 high
    // dword) of the GS CSR register. Bits 0..1 of the low dword (SIGNAL/FINISH) are
    // write-one-to-clear; everything else is a plain merge. Uses compare_exchange
    // so the whole read-modify-write is a single atomic step -- this register is
    // also touched by the vsync worker (FIELD bit) and the GIF (SIGNAL/FINISH) on
    // other threads, so a load-then-store here would race with them.
    inline void writeCsrHalf(std::atomic<uint64_t> &csr, uint32_t off, uint32_t value)
    {
        constexpr uint32_t kW1cMask = 0x3u;
        uint64_t expected = csr.load();
        uint64_t desired;
        do
        {
            if (off == 0u)
            {
                uint32_t oldLow = static_cast<uint32_t>(expected & 0xFFFFFFFFull);
                uint32_t mergedLow = (oldLow & kW1cMask) | (value & ~kW1cMask);
                desired = (expected & 0xFFFFFFFF00000000ull) | static_cast<uint64_t>(mergedLow);
                desired &= ~static_cast<uint64_t>(value & kW1cMask);
            }
            else
            {
                uint64_t mask = 0xFFFFFFFFull << (off * 8u);
                desired = (expected & ~mask) | (static_cast<uint64_t>(value) << (off * 8u));
            }
        } while (!csr.compare_exchange_weak(expected, desired));
    }

    // Same as writeCsrHalf but for a full 64-bit CSR write (bits 0..1 are still
    // write-one-to-clear against the current value).
    inline void writeCsrFull(std::atomic<uint64_t> &csr, uint64_t value)
    {
        constexpr uint64_t kW1cMask = 0x3ull;
        uint64_t expected = csr.load();
        uint64_t desired;
        do
        {
            desired = (expected & kW1cMask) | (value & ~kW1cMask);
            desired &= ~(value & kW1cMask);
        } while (!csr.compare_exchange_weak(expected, desired));
    }

    constexpr std::array<uint32_t, 4> kEeTimerBases = {
        0x10000000u,
        0x10000800u,
        0x10001000u,
        0x10001800u,
    };
    constexpr uint32_t kEeTimerCountOffset = 0x00u;
    constexpr uint32_t kEeTimerModeOffset = 0x10u;
    constexpr uint32_t kEeTimerCompareOffset = 0x20u;
    constexpr uint32_t kEeTimerHoldOffset = 0x30u;
    constexpr uint32_t kEeTimerModeClksMask = 0x3u;
    constexpr uint32_t kEeTimerModeConfigMask = 0x3FFu;
    constexpr uint32_t kEeTimerModeStatusMask = 0xC00u;
    constexpr uint32_t kEeTimerModeZret = 1u << 6;
    constexpr uint32_t kEeTimerModeCue = 1u << 7;
    constexpr uint32_t kEeTimerModeCmpe = 1u << 8;
    constexpr uint32_t kEeTimerModeOvfe = 1u << 9;
    constexpr uint32_t kEeTimerModeEquf = 1u << 10;
    constexpr uint32_t kEeTimerModeOvff = 1u << 11;
    constexpr uint64_t kEeClockHz = 294912000ull;

    // ---- The video timeline (runtime/ps2_video_timeline.h, session 20) ----------------------
    // Written and read on the EE thread only (VBlank delivery and timer register accesses).
    struct VideoTimeline
    {
        bool valid = false;
        uint64_t field = 0u;
        int64_t deliveredNs = 0, nextNs = 0;
    };
    VideoTimeline g_videoTimeline;
    // Per EE timer: counting on the timeline (HBLANK clock, no interrupt armed), from which count
    // at which line. One PS2Memory per process; unit tests never publish a timeline.
    struct VideoTimerBase
    {
        bool active = false;
        uint32_t count = 0u;
        double lines = 0.0;
    };
    std::array<VideoTimerBase, 4> g_videoTimers{};

    // PS2X_EE_TIMER_HBLANK=cycles: HBLANK timers count EE cycles as before (the A/B).
    bool videoTimelineTimersEnabled()
    {
        static const bool s_on = []()
        {
            const char *value = std::getenv("PS2X_EE_TIMER_HBLANK");
            return value == nullptr || std::strcmp(value, "cycles") != 0;
        }();
        return s_on;
    }

    int64_t steadyNowNs()
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    constexpr std::array<uint64_t, 4> kEeTimerClockHz = {
        147456000ull,
        9216000ull,
        576000ull,
        15734ull,
    };

    inline bool decodeEeTimerRegister(uint32_t address, size_t &timerIndex, uint32_t &offset)
    {
        for (size_t index = 0; index < kEeTimerBases.size(); ++index)
        {
            const uint32_t candidateOffset = address - kEeTimerBases[index];
            if (candidateOffset == kEeTimerCountOffset ||
                candidateOffset == kEeTimerModeOffset ||
                candidateOffset == kEeTimerCompareOffset ||
                (index < 2u && candidateOffset == kEeTimerHoldOffset))
            {
                timerIndex = index;
                offset = candidateOffset;
                return true;
            }
        }
        return false;
    }

    constexpr uint64_t ticksUntilMatch(uint32_t count, uint32_t target)
    {
        const uint32_t distance = (target - count) & 0xFFFFu;
        return distance == 0u ? 0x10000ull : static_cast<uint64_t>(distance);
    }

    struct DmaTagView
    {
        uint16_t qwc = 0;
        uint8_t id = 0;
        bool irq = false;
        uint32_t addr = 0;
        uint32_t upper = 0;
    };

    inline DmaTagView decodeDmaTag(uint64_t tag)
    {
        DmaTagView out{};
        out.qwc = static_cast<uint16_t>(tag & 0xFFFFu);
        out.id = static_cast<uint8_t>((tag >> 28u) & 0x7u);
        out.irq = ((tag >> 31u) & 0x1ull) != 0ull;
        out.addr = static_cast<uint32_t>((tag >> 32u) & 0x7FFFFFFFu);
        out.upper = static_cast<uint32_t>((tag >> 16u) & 0xFFFFu);
        return out;
    }

    inline uint32_t gifTagNloop(uint64_t tagLo)
    {
        return static_cast<uint32_t>(tagLo & 0x7FFFu);
    }

    inline uint8_t gifTagFlg(uint64_t tagLo)
    {
        return static_cast<uint8_t>((tagLo >> 58u) & 0x3u);
    }

    inline uint32_t gifTagNreg(uint64_t tagLo)
    {
        uint32_t nreg = static_cast<uint32_t>((tagLo >> 60u) & 0xFu);
        return nreg == 0u ? 16u : nreg;
    }

}

// Helpers for GS VRAM addressing (PSMCT32 path).
static inline uint32_t gs_vram_offset(uint32_t basePage, uint32_t x, uint32_t y, uint32_t fbw)
{
    // basePage is in 2048-byte units; fbw is in blocks of 64 pixels.
    uint32_t strideBytes = fbw * 64 * 4;
    return basePage * 2048 + y * strideBytes + x * 4;
}

PS2Memory::PS2Memory()
    : m_rdram(nullptr), m_scratchpad(nullptr), iop_ram(nullptr), m_seenGifCopy(false), m_gsVRAM(nullptr)
{
    ps2SetScratchpadHostPtr(nullptr);
}

// ---- VIF1 alongside the EE (session 16) -------------------------------------------------------
// See the comment on PS2Memory::vif1Sync. The worker only ever runs processVIF1Data (and the GIF
// arbiter's drain after it); everything else - chain walks, register updates, completion
// interrupts - stays on the EE thread. Correctness rests on the EE waiting at every place it
// could observe the worker's effects, and on this being checkable: with the switch off the same
// jobs run inline, so an A/B of frame hashes at matched vsync ticks must come out identical.

namespace
{
    // Default ON since the end of session 16 (4 #143: frame dumps identical to the synchronous path
    // within the harness's own noise, VU verify clean on the worker). PS2X_VIF1_ASYNC=0 runs every
    // job inline on the EE thread - the reference for any A/B.
    // Session 32: on a PC with few logical processors the worker threads (VIF1 + GIF, beside the EE
    // and the main thread) fight over them - a one-CPU test drew 24 game frames a second with them
    // and 49 without, and inline is less CPU in all (no hand-offs). So: the setting cpu_threads
    // (0 automatic, 1 fewer, 2 more), automatic = inline when hostCpuThreadsFewer(); the variable
    // still overrides both. Decided at first use - main() has set the settings up by then.
    bool vif1AsyncWanted()
    {
        static const bool s_async = []()
        {
            const char *value = std::getenv("PS2X_VIF1_ASYNC");
            bool async = true;
            const char *why = "PS2X_VIF1_ASYNC";
            if (value != nullptr && *value != 0)
                async = *value != '0';
            else if (hostSettings().cpuThreads == 1 || hostSettings().cpuThreads == 2)
            {
                async = hostSettings().cpuThreads == 2;
                why = "the CPU threads setting";
            }
            else
            {
                async = !hostCpuThreadsFewer();
                why = "automatic";
            }
            std::fprintf(stderr, "[threads] VIF1/VU1 and GS packets %s (%s; %u logical processors)\n",
                         async ? "on their own threads" : "on the game thread", why, std::thread::hardware_concurrency());
            return async;
        }();
        return s_async;
    }
    // ...and only inside the game runner: see ps2EnableVif1Async.
    std::atomic<bool> g_vif1AsyncRuntime{false};

    // TEMP diag (session 16): PS2X_VIF1_ASYNC_STATS=1 prints, every ~2 s, how busy the worker was
    // and how long the EE thread waited for it - broken down by the CALL SITE that waited
    // (_ReturnAddress, as an RVA in ps2EntryRunner.exe; resolve with
    // `cdb -z ps2EntryRunner.exe -c "ln ps2EntryRunner+0x<rva>; q"`). The sync calls are inline in
    // headers, so a reason argument would have meant a full rebuild; the return address names the
    // function the inline call landed in (read32, the gs() accessor's caller, ...).
    const bool g_vif1AsyncStats = []()
    {
        const char *value = std::getenv("PS2X_VIF1_ASYNC_STATS");
        return value != nullptr && *value != 0 && *value != '0';
    }();

    struct Vif1AsyncStats
    {
        std::chrono::steady_clock::time_point windowStart = std::chrono::steady_clock::now();
        uint64_t waits = 0;
        double waitMs = 0.0;
        std::unordered_map<uintptr_t, std::pair<uint64_t, double>> sites; // rva -> (waits, ms)
        std::unordered_map<uint32_t, uint64_t> addresses; // guest address -> accesses while pending
        std::atomic<uint64_t> busyNs{0};  // written by the worker
        std::atomic<uint64_t> jobs{0};    // written by the worker
        std::atomic<uint32_t> workerCpu{0xFFFFFFFFu}; // logical CPU of the worker's last job
    };

#if defined(_WIN32)
    uint32_t currentCpu() { return static_cast<uint32_t>(::GetCurrentProcessorNumber()); }
#else
    uint32_t currentCpu() { return 0xFFFFFFFFu; }
#endif
    Vif1AsyncStats g_vif1Stats;

    void vif1AsyncReport() // EE (client) thread only
    {
        const auto now = std::chrono::steady_clock::now();
        const double windowMs = std::chrono::duration<double, std::milli>(now - g_vif1Stats.windowStart).count();
        if (windowMs < 2000.0)
            return;
        std::vector<std::pair<uintptr_t, std::pair<uint64_t, double>>> top(g_vif1Stats.sites.begin(),
                                                                          g_vif1Stats.sites.end());
        std::sort(top.begin(), top.end(), [](const auto &a, const auto &b)
                  { return a.second.second > b.second.second; });
        const uint64_t busyNs = g_vif1Stats.busyNs.exchange(0u, std::memory_order_relaxed);
        const uint64_t jobs = g_vif1Stats.jobs.exchange(0u, std::memory_order_relaxed);
        std::fprintf(stderr, "[vif1async] window %.0fms jobs=%llu busy=%.0fms waits=%llu wait=%.0fms cpu ee=%u worker=%u | sites:",
                     windowMs, (unsigned long long)jobs, busyNs / 1.0e6, (unsigned long long)g_vif1Stats.waits,
                     g_vif1Stats.waitMs, currentCpu(), g_vif1Stats.workerCpu.load(std::memory_order_relaxed));
        for (size_t i = 0; i < top.size() && i < 8u; ++i)
            std::fprintf(stderr, " +0x%llx=%llu/%.1fms", (unsigned long long)top[i].first,
                         (unsigned long long)top[i].second.first, top[i].second.second);
        std::vector<std::pair<uint32_t, uint64_t>> addrs(g_vif1Stats.addresses.begin(), g_vif1Stats.addresses.end());
        std::sort(addrs.begin(), addrs.end(), [](const auto &a, const auto &b)
                  { return a.second > b.second; });
        std::fprintf(stderr, " | addrs:");
        for (size_t i = 0; i < addrs.size() && i < 10u; ++i)
            std::fprintf(stderr, " %08X=%llu", addrs[i].first, (unsigned long long)addrs[i].second);
        std::fprintf(stderr, "\n");
        g_vif1Stats.windowStart = now;
        g_vif1Stats.waits = 0;
        g_vif1Stats.waitMs = 0.0;
        g_vif1Stats.sites.clear();
        g_vif1Stats.addresses.clear();
    }

    // Called ahead of vif1SyncForAddress on the EE thread (TEMP diag): which observed address
    // made the EE sync while the worker had work.
    inline void vif1StatAddress(bool pending, bool observed, uint32_t address)
    {
        if (g_vif1AsyncStats && pending && observed)
            ++g_vif1Stats.addresses[address];
    }
}

namespace
{
    // Recycled VIF1 job buffers (session 17). Each chain walk gathered into a fresh vector that grew
    // by doubling and was freed on the worker: with ~275 kicks a frame, that allocation churn plus
    // per-qword inserts for MFIFO ring data was ~7% of the EE thread for only ~2 MB a frame of
    // copying. The worker now hands each buffer back, so steady state allocates nothing.
    std::mutex g_jobBufferMutex;
    std::vector<std::vector<uint8_t>> g_jobBuffers;
    size_t g_jobBufferBytes = 0u; // capacity held by g_jobBuffers
    constexpr size_t kJobBufferPoolBytes = 64u << 20;

    std::vector<uint8_t> acquireJobBuffer()
    {
        std::vector<uint8_t> buffer;
        {
            std::lock_guard<std::mutex> lock(g_jobBufferMutex);
            if (!g_jobBuffers.empty())
            {
                buffer = std::move(g_jobBuffers.back());
                g_jobBuffers.pop_back();
                g_jobBufferBytes -= buffer.capacity();
            }
        }
        buffer.clear();
        if (buffer.capacity() < 16u * 1024u)
            buffer.reserve(16u * 1024u);
        return buffer;
    }

    void releaseJobBuffer(std::vector<uint8_t> &&buffer)
    {
        const size_t capacity = buffer.capacity();
        if (capacity == 0u)
            return;
        std::lock_guard<std::mutex> lock(g_jobBufferMutex);
        if (g_jobBufferBytes + capacity <= kJobBufferPoolBytes && g_jobBuffers.size() < 1024u)
        {
            g_jobBufferBytes += capacity;
            g_jobBuffers.push_back(std::move(buffer));
        }
    }
}

struct Vif1AsyncWorker
{
    struct Job
    {
        std::vector<uint8_t> data;
        uint32_t fbrst = 0;
        const char *kind = "";
    };

    PS2Memory *owner = nullptr;
    std::thread thread;
    std::thread::id workerId;
    std::thread::id clientId; // the thread that queues jobs - the only one allowed to wait
    std::mutex mutex;
    std::condition_variable workCv;
    std::condition_variable idleCv;
    std::deque<Job> jobs;
    bool busy = false;
    bool stop = false;
    uint64_t syncs = 0;      // TEMP diag: vif1Sync calls that had to wait
    uint64_t jobsDone = 0;   // TEMP diag

    void run()
    {
        ThreadNaming::SetCurrentThreadName("Vif1Worker");
        hostPlaceHotThread("Vif1Worker");
        for (;;)
        {
            Job job;
            {
                std::unique_lock<std::mutex> lock(mutex);
                workCv.wait(lock, [&]() { return stop || !jobs.empty(); });
                if (jobs.empty())
                    return; // stop requested and nothing left
                job = std::move(jobs.front());
                jobs.pop_front();
                busy = true;
            }
            const auto jobStart = g_vif1AsyncStats ? std::chrono::steady_clock::now()
                                                   : std::chrono::steady_clock::time_point{};
            owner->m_vif1JobFbrst = job.fbrst;
            ps2xgfx::g_vif1PacketBase = job.data.data(); // TEMP diag, as the inline path sets it
            ps2xgfx::g_vif1PacketPhys = 0u;
            ps2xgfx::g_vif1PacketKind = job.kind;
            owner->processVIF1Data(job.data.data(), static_cast<uint32_t>(job.data.size()));
            ps2xgfx::g_vif1PacketBase = nullptr;
            if (owner->m_gifArbiter)
            {
                // This thread's drains accumulate one GIF batch (GifArbiter::setBatchingThread);
                // it is handed on no later than the end of the last queued job, before this job
                // counts out of m_vif1Pending - so an unflushed batch only ever exists while
                // m_vif1Pending is non-zero, and every vif1Sync still covers it.
                owner->m_gifArbiter->drain();
                bool moreQueued = false;
                {
                    std::lock_guard<std::mutex> lock(mutex);
                    moreQueued = !jobs.empty();
                }
                if (!moreQueued)
                    owner->m_gifArbiter->flush();
            }
            releaseJobBuffer(std::move(job.data));
            if (g_vif1AsyncStats)
            {
                const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - jobStart).count();
                g_vif1Stats.busyNs.fetch_add(static_cast<uint64_t>(ns), std::memory_order_relaxed);
                g_vif1Stats.jobs.fetch_add(1u, std::memory_order_relaxed);
                g_vif1Stats.workerCpu.store(currentCpu(), std::memory_order_relaxed);
            }
            {
                std::lock_guard<std::mutex> lock(mutex);
                busy = false;
                ++jobsDone;
                // Release: everything the job wrote happens-before an acquire load that sees
                // the count drop, which is what vif1SyncIfPending's fast path relies on.
                owner->m_vif1Pending.fetch_sub(1u, std::memory_order_acq_rel);
            }
            idleCv.notify_all();
        }
    }
};

// The worker is for the game runner only. PS2Runtime::initialize() - the path that opens the window
// and runs a game - calls this. Unit tests that build a PS2Memory, or call syncCoreSubsystems()
// directly, keep every VIF1 transfer synchronous: they assert on VU memory and GIF callbacks right
// after processPendingTransfers, which is exactly what the worker defers.
void ps2EnableVif1Async()
{
    g_vif1AsyncRuntime.store(true, std::memory_order_relaxed);
}

bool PS2Memory::onVif1Worker() const
{
    return m_vif1Worker && std::this_thread::get_id() == m_vif1Worker->workerId;
}

void PS2Memory::vif1Sync()
{
    Vif1AsyncWorker *worker = m_vif1Worker.get();
    if (!worker || std::this_thread::get_id() != worker->clientId)
        return; // the worker itself, the main thread, a host helper: never wait (see header)
    std::unique_lock<std::mutex> lock(worker->mutex);
    if (worker->jobs.empty() && !worker->busy)
    {
        lock.unlock();
        if (m_gifArbiter)
            m_gifArbiter->waitIdle(); // GS batches the worker already handed on (session 17)
        return;
    }
    ++worker->syncs;
    if (!g_vif1AsyncStats)
    {
        worker->idleCv.wait(lock, [&]() { return worker->jobs.empty() && !worker->busy; });
        lock.unlock();
        if (m_gifArbiter)
            m_gifArbiter->waitIdle(); // the worker is idle, so no more batches are coming
        return;
    }
    const auto waitStart = std::chrono::steady_clock::now();
    worker->idleCv.wait(lock, [&]() { return worker->jobs.empty() && !worker->busy; });
    lock.unlock();
    if (m_gifArbiter)
        m_gifArbiter->waitIdle();
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - waitStart).count();
#if defined(_MSC_VER)
    const uintptr_t rva = reinterpret_cast<uintptr_t>(_ReturnAddress()) -
                          reinterpret_cast<uintptr_t>(::GetModuleHandleW(nullptr));
#else
    const uintptr_t rva = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
#endif
    auto &site = g_vif1Stats.sites[rva];
    ++site.first;
    site.second += ms;
    ++g_vif1Stats.waits;
    g_vif1Stats.waitMs += ms;
    vif1AsyncReport();
}

void PS2Memory::enqueueVif1Job(std::vector<uint8_t> &&data, const char *kind)
{
    if (!m_vif1Worker)
    {
        m_vif1Worker = std::make_unique<Vif1AsyncWorker>();
        m_vif1Worker->owner = this;
        m_vif1Worker->clientId = std::this_thread::get_id();
        m_vif1Worker->thread = std::thread([w = m_vif1Worker.get()]() { w->run(); });
        m_vif1Worker->workerId = m_vif1Worker->thread.get_id();
        // GS processing moves off the worker onto its own thread with it (session 17); its batches
        // count in m_vif1Pending, so every vif1Sync covers them. PS2X_GIF_ASYNC=0 keeps it inline.
        static const bool s_gifAsync = []()
        {
            const char *value = std::getenv("PS2X_GIF_ASYNC");
            return value == nullptr || *value == 0 || *value != '0';
        }();
        if (s_gifAsync && m_gifArbiter)
        {
            m_gifArbiter->enableAsync(&m_vif1Pending);
            m_gifArbiter->setBatchingThread(m_vif1Worker->workerId);
        }
    }
    Vif1AsyncWorker::Job job;
    job.data = std::move(data);
    job.fbrst = m_fbrstProvider ? m_fbrstProvider() : 0u;
    job.kind = kind;
    {
        std::lock_guard<std::mutex> lock(m_vif1Worker->mutex);
        m_vif1Worker->jobs.push_back(std::move(job));
        m_vif1Pending.fetch_add(1u, std::memory_order_acq_rel);
    }
    m_vif1Worker->workCv.notify_one();
    if (g_vif1AsyncStats)
        vif1AsyncReport();
}

// Addresses whose contents the worker can change or depend on. The worker touches only vif1_regs,
// VU1 memory, the GIF arbiter and GS state - never m_ioRegisters and never a DMA channel register.
// D1_* (0x10009000), D2_* (0x1000A000) and D_STAT are deliberately NOT here: chain walks, PATH3
// submission (which syncs by itself, processPendingTransfers) and completions all happen on the EE
// thread, and the MFIFO producer polls D1_TADR once per kick.
//
// Segments as translateAddress decodes them: 0x1xxxxxxx as-is, KSEG0/KSEG1 masked, and nothing else
// reaches a register. A plain `& 0x1FFFFFFF` made scratchpad 0x70003000 alias GIF_CTRL - that one
// scratchpad word was ~70% of all EE waits (PS2X_VIF1_ASYNC_STATS, session 16) - and would do the
// same for the 0x3xxxxxxx uncached-accelerated RAM mirror.
namespace
{
    // Session 16, 4 #155: a real IPU (ps2_ipu.cpp). PS2X_IPU=0 restores the old stopgap, which
    // completed IPU DMA at once with blank output.
    bool ipuEmulated()
    {
        static const bool s_on = []()
        {
            const char *value = std::getenv("PS2X_IPU");
            return value == nullptr || *value == 0 || *value != '0';
        }();
        return s_on;
    }

    std::unique_ptr<Ps2Ipu> g_ipu;
    const void *g_ipuOwner = nullptr;

    template <typename MakeBus>
    Ps2Ipu &ipuInstance(const void *owner, MakeBus makeBus)
    {
        if (!g_ipu || g_ipuOwner != owner)
        {
            g_ipu = std::make_unique<Ps2Ipu>(makeBus());
            g_ipuOwner = owner;
        }
        return *g_ipu;
    }
}

// Expanded inside PS2Memory member functions only.
#define PS2_IPU()                                                                                     \
    ipuInstance(this, [this]()                                                                        \
    {                                                                                                 \
        Ps2Ipu::Bus bus;                                                                              \
        bus.readDmaReg = [this](uint32_t a) -> uint32_t                                               \
        {                                                                                             \
            const auto it = m_ioRegisters.find(a);                                                    \
            return it == m_ioRegisters.end() ? 0u : it->second;                                       \
        };                                                                                            \
        bus.writeDmaReg = [this](uint32_t a, uint32_t v) { m_ioRegisters[a] = v; };                   \
        bus.readQword = [this](uint32_t a, void *out) -> bool                                         \
        {                                                                                             \
            if ((a & 0x80000000u) != 0u || isScratchpad(a))                                           \
            {                                                                                         \
                std::memcpy(out, m_scratchpad + (a & (PS2_SCRATCHPAD_SIZE - 16u)), 16u);              \
                return true;                                                                          \
            }                                                                                         \
            const uint32_t phys = a & PS2_RAM_MASK & ~15u;                                            \
            if (!m_rdram || phys + 16u > PS2_RAM_SIZE)                                                \
                return false;                                                                         \
            std::memcpy(out, m_rdram + phys, 16u);                                                    \
            return true;                                                                              \
        };                                                                                            \
        bus.writeQword = [this](uint32_t a, const void *in) -> bool                                   \
        {                                                                                             \
            if ((a & 0x80000000u) != 0u || isScratchpad(a))                                           \
            {                                                                                         \
                std::memcpy(m_scratchpad + (a & (PS2_SCRATCHPAD_SIZE - 16u)), in, 16u);               \
                return true;                                                                          \
            }                                                                                         \
            const uint32_t phys = a & PS2_RAM_MASK & ~15u;                                            \
            if (!m_rdram || phys + 16u > PS2_RAM_SIZE)                                                \
                return false;                                                                         \
            markModified(phys, 16u);                                                                  \
            std::memcpy(m_rdram + phys, in, 16u);                                                     \
            return true;                                                                              \
        };                                                                                            \
        bus.completeChannel = [this](uint32_t channel)                                                \
        {                                                                                             \
            uint32_t dstat = m_ioRegisters[kDmacStat] | (1u << channel);                              \
            if (((dstat & 0x3FFu) & ((dstat >> 16) & 0x3FFu)) != 0u)                                  \
                dstat |= (1u << 31);                                                                  \
            m_ioRegisters[kDmacStat] = dstat;                                                         \
            queueCompletedDmacCause(channel);                                                         \
        };                                                                                            \
        return bus;                                                                                   \
    })

bool PS2Memory::vif1ObservedAddress(uint32_t address) const
{
    const uint32_t segment = address >> 28;
    if (segment != 0x1u && (segment < 0x8u || segment > 0xBu))
        return false;
    const uint32_t a = address & 0x1FFFFFFFu;
    return (a >= 0x10003000u && a < 0x10004000u) ||   // GIF, VIF0, VIF1 registers
           (a >= 0x10005000u && a < 0x10007000u) ||   // VIF1 and GIF FIFOs
           (a >= 0x11008000u && a < 0x11010000u) ||   // VU1 code and data
           (a >= 0x12000000u && a < 0x12002000u);     // GS privileged registers
}

PS2Memory::~PS2Memory()
{
    if (m_vif1Worker)
    {
        {
            std::lock_guard<std::mutex> lock(m_vif1Worker->mutex);
            m_vif1Worker->stop = true;
        }
        m_vif1Worker->workCv.notify_all();
        if (m_vif1Worker->thread.joinable())
            m_vif1Worker->thread.join();
        m_vif1Worker.reset();
    }
    if (m_rdram)
    {
        delete[] m_rdram;
        m_rdram = nullptr;
    }

    if (m_scratchpad)
    {
        ps2SetScratchpadHostPtr(nullptr);
        delete[] m_scratchpad;
        m_scratchpad = nullptr;
    }

    if (m_gsVRAM)
    {
        delete[] m_gsVRAM;
        m_gsVRAM = nullptr;
    }

    if (m_vu1Code)
    {
        delete[] m_vu1Code;
        m_vu1Code = nullptr;
    }
    if (m_vu1Data)
    {
        delete[] m_vu1Data;
        m_vu1Data = nullptr;
    }
    if (m_vu0Code)
    {
        delete[] m_vu0Code;
        m_vu0Code = nullptr;
    }
    if (m_vu0Data)
    {
        delete[] m_vu0Data;
        m_vu0Data = nullptr;
    }

    if (iop_ram)
    {
        delete[] iop_ram;
        iop_ram = nullptr;
    }
}

bool PS2Memory::initialize(size_t ramSize)
{
    auto cleanup = [this]()
    {
        delete[] m_rdram;
        delete[] m_scratchpad;
        delete[] iop_ram;
        delete[] m_gsVRAM;
        delete[] m_vu0Code;
        delete[] m_vu0Data;
        delete[] m_vu1Code;
        delete[] m_vu1Data;
        m_rdram = nullptr;
        m_scratchpad = nullptr;
        ps2SetScratchpadHostPtr(nullptr);
        iop_ram = nullptr;
        m_gsVRAM = nullptr;
        m_vu0Code = nullptr;
        m_vu0Data = nullptr;
        m_vu1Code = nullptr;
        m_vu1Data = nullptr;
    };

    cleanup();
    m_seenGifCopy = false;
    m_dmaStartCount.store(0, std::memory_order_relaxed);
    m_gifCopyCount.store(0, std::memory_order_relaxed);
    m_mfifoDrainWaiting = false;
    m_gsWriteCount.store(0, std::memory_order_relaxed);
    m_vifWriteCount.store(0, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(m_completedDmacMutex);
        m_completedDmacCauses.clear();
        m_completedDmacPending.store(false, std::memory_order_relaxed);
    }
    m_codeRegions.clear();
    m_path3Masked = false;
    m_path3MaskedFifo.clear();
    m_vif1PendingPath2ImageQwc = 0u;
    m_vif1PendingPath2DirectHl = false;
    resetEeTimers();

    try
    {
        // Allocate main RAM
        m_rdram = new uint8_t[ramSize];
        ps2xgfx::g_scanRdram = m_rdram;
        ps2xgfx::g_scanVsyncTick = &gs_regs.vsyncTick;
        std::memset(m_rdram, 0, ramSize);

        // Allocate scratchpad
        m_scratchpad = new uint8_t[PS2_SCRATCHPAD_SIZE];
        std::memset(m_scratchpad, 0, PS2_SCRATCHPAD_SIZE);
        ps2SetScratchpadHostPtr(m_scratchpad);

        // Initialize EE TLB entries (R5900 has 48 entries).
        m_tlbEntries.assign(48, TLBEntry{0, 0, 0, false});

        // Allocate IOP RAM
        iop_ram = new uint8_t[2 * 1024 * 1024]; // 2MB

        // Initialize IOP RAM with zeros
        std::memset(iop_ram, 0, 2 * 1024 * 1024);

        // Initialize I/O registers
        m_ioRegisters.clear();

        // Initialize GS registers
        memset(&gs_regs, 0, sizeof(gs_regs));
        // memset zero-fills std::atomic<uint64_t>::csr's bytes, which is not itself
        // a guaranteed-valid atomic store; make the zero-initialization explicit.
        gs_regs.csr.store(0);
        gs_regs.dispfb1 = (0ULL << 0) | (10ULL << 9) | (0ULL << 15) | (0ULL << 32) | (0ULL << 43);
        gs_regs.display1 = (0ULL << 0) | (0ULL << 12) | (0ULL << 23) | (0ULL << 27) | (639ULL << 32) | (447ULL << 44);
        gs_regs.dispfb2 = gs_regs.dispfb1;
        gs_regs.display2 = gs_regs.display1;

        // Allocate GS VRAM (4MB)
        m_gsVRAM = new uint8_t[PS2_GS_VRAM_SIZE];
        ps2xgfx::g_scanVram = m_gsVRAM;
        std::memset(m_gsVRAM, 0, PS2_GS_VRAM_SIZE);

        m_vu0Code = new uint8_t[PS2_VU0_CODE_SIZE];
        m_vu0Data = new uint8_t[PS2_VU0_DATA_SIZE];
        std::memset(m_vu0Code, 0, PS2_VU0_CODE_SIZE);
        std::memset(m_vu0Data, 0, PS2_VU0_DATA_SIZE);

        m_vu1Code = new uint8_t[PS2_VU1_CODE_SIZE];
        m_vu1Data = new uint8_t[PS2_VU1_DATA_SIZE];
        std::memset(m_vu1Code, 0, PS2_VU1_CODE_SIZE);
        std::memset(m_vu1Data, 0, PS2_VU1_DATA_SIZE);
        ps2xgfx::g_scanVu1Code = m_vu1Code;
        ps2xgfx::g_scanVu1Data = m_vu1Data;
        markVU0CodeModified();
        markVU1CodeModified();

        // Initialize VIF registers
        memset(&vif0_regs, 0, sizeof(vif0_regs));
        memset(&vif1_regs, 0, sizeof(vif1_regs));

        // Initialize DMA registers
        memset(dma_regs, 0, sizeof(dma_regs));

        return true;
    }
    catch (const std::exception &e)
    {
        std::cerr << "Error initializing PS2 memory: " << e.what() << std::endl;
        cleanup();
        return false;
    }
}

void ps2VideoTimelineField(uint64_t field, int64_t deliveredNs, int64_t nextDeadlineNs)
{
    if (nextDeadlineNs <= deliveredNs)
    {
        g_videoTimeline.valid = false;
        return;
    }
    g_videoTimeline.valid = true;
    g_videoTimeline.field = field;
    g_videoTimeline.deliveredNs = deliveredNs;
    g_videoTimeline.nextNs = nextDeadlineNs;
}

void ps2VideoTimelineReset()
{
    g_videoTimeline = VideoTimeline{};
    g_videoTimers = {};
}

double ps2VideoTimelineLines(int64_t nowNs)
{
    if (!g_videoTimeline.valid)
        return -1.0;
    double frac = static_cast<double>(nowNs - g_videoTimeline.deliveredNs) /
                  static_cast<double>(g_videoTimeline.nextNs - g_videoTimeline.deliveredNs);
    // Before the next VBlank arrives the field never completes: a late VBlank holds the count at
    // the field's last line, as the GS's line counter would be held by a stretched frame.
    frac = std::clamp(frac, 0.0, 0.9999);
    return (static_cast<double>(g_videoTimeline.field) + frac) * 262.5;
}

namespace
{
    bool timerOnVideoTimeline(uint32_t mode)
    {
        return videoTimelineTimersEnabled() && g_videoTimeline.valid && (mode & kEeTimerModeClksMask) == 3u &&
               (mode & kEeTimerModeCue) != 0u && (mode & (kEeTimerModeCmpe | kEeTimerModeOvfe)) == 0u;
    }

    uint32_t videoTimerCount(size_t index)
    {
        const VideoTimerBase &base = g_videoTimers[index];
        const double lines = ps2VideoTimelineLines(steadyNowNs());
        const double elapsed = lines > base.lines ? lines - base.lines : 0.0;
        return (base.count + static_cast<uint32_t>(elapsed)) & 0xFFFFu;
    }
}

void PS2Memory::resetEeTimers() noexcept
{
    m_eeTimers = {};
    g_videoTimers = {};
    m_eeTimerPendingCycles = 0u;
    m_eeTimerLateMask = 0u;
    m_eeTimerQuietCycles = eeTimerCyclesToNextInterrupt();
}

// The lazy EE timers (see advanceEeTimers in the header). Invariant between calls: fewer than
// m_eeTimerQuietCycles cycles are pending, so applying them cannot raise an interrupt - except when a
// register access flush did (m_eeTimerLateMask), and then quiet is 0 so the next advance reports it.
uint32_t PS2Memory::advanceEeTimersSlow() noexcept
{
    const uint32_t mask = m_eeTimerLateMask | flushEeTimers();
    m_eeTimerLateMask = 0u;
    return mask;
}

uint32_t PS2Memory::flushEeTimers() noexcept
{
    // PS2X_EE_TIMER_LAZY=0: step the timers on every advance, as before session 17 (A/B switch).
    static const bool s_lazy = []()
    {
        const char *value = std::getenv("PS2X_EE_TIMER_LAZY");
        return value == nullptr || *value == 0 || *value != '0';
    }();
    const uint64_t cycles = m_eeTimerPendingCycles;
    m_eeTimerPendingCycles = 0u;
    const uint32_t mask = cycles != 0u ? applyEeTimerCycles(cycles) : 0u;
    m_eeTimerQuietCycles = s_lazy ? eeTimerCyclesToNextInterrupt() : 0u;
    return mask;
}

void PS2Memory::flushEeTimersForAccess() noexcept
{
    m_eeTimerLateMask |= flushEeTimers();
    if (m_eeTimerLateMask != 0u)
        m_eeTimerQuietCycles = 0u;
}

uint64_t PS2Memory::cyclesUntilNextEeTimerInterrupt() const noexcept
{
    if (m_eeTimerLateMask != 0u)
        return 1u;
    // Quiet is 0 only when stepping eagerly (PS2X_EE_TIMER_LAZY=0): then nothing is pending and the
    // state is current.
    const uint64_t next = m_eeTimerQuietCycles != 0u ? m_eeTimerQuietCycles : eeTimerCyclesToNextInterrupt();
    if (next == std::numeric_limits<uint64_t>::max())
        return next;
    return next > m_eeTimerPendingCycles ? next - m_eeTimerPendingCycles : 1u;
}

uint32_t PS2Memory::applyEeTimerCycles(uint64_t eeCycles) noexcept
{
    if (eeCycles == 0u)
    {
        return 0u;
    }

    uint32_t interruptMask = 0u;
    for (size_t index = 0; index < m_eeTimers.size(); ++index)
    {
        EeTimer &timer = m_eeTimers[index];
        if ((timer.mode & kEeTimerModeCue) == 0u || g_videoTimers[index].active)
        {
            continue;
        }

        const uint64_t clockHz = kEeTimerClockHz[timer.mode & kEeTimerModeClksMask];
        const uint64_t wholeSeconds = eeCycles / kEeClockHz;
        const uint64_t remainingCycles = eeCycles % kEeClockHz;
        const uint64_t scaled = remainingCycles * clockHz + timer.clockRemainder;
        const uint64_t ticks = wholeSeconds * clockHz + scaled / kEeClockHz;
        timer.clockRemainder = scaled % kEeClockHz;
        if (ticks == 0u)
        {
            continue;
        }

        const uint32_t oldCount = timer.count & 0xFFFFu;
        const uint32_t compare = timer.compare & 0xFFFFu;
        const uint64_t compareDistance = ticksUntilMatch(oldCount, compare);
        const uint64_t overflowDistance = 0x10000ull - oldCount;
        const bool zeroReturn = (timer.mode & kEeTimerModeZret) != 0u;
        const bool compareReached = ticks >= compareDistance;
        bool overflowReached = false;

        if (zeroReturn)
        {
            overflowReached = ticks >= overflowDistance && overflowDistance <= compareDistance;
            if (compareReached)
            {
                const uint64_t remaining = ticks - compareDistance;
                timer.count = compare == 0u
                                  ? static_cast<uint32_t>(remaining & 0xFFFFu)
                                  : static_cast<uint32_t>(remaining % compare);
            }
            else
            {
                timer.count = static_cast<uint32_t>((oldCount + ticks) & 0xFFFFu);
            }
        }
        else
        {
            overflowReached = ticks >= overflowDistance;
            timer.count = static_cast<uint32_t>((oldCount + ticks) & 0xFFFFu);
        }

        if (compareReached && (timer.mode & kEeTimerModeCmpe) != 0u && (timer.mode & kEeTimerModeEquf) == 0u)
        {
            timer.mode |= kEeTimerModeEquf;
            interruptMask |= 1u << index;
        }
        if (overflowReached && (timer.mode & kEeTimerModeOvfe) != 0u && (timer.mode & kEeTimerModeOvff) == 0u)
        {
            timer.mode |= kEeTimerModeOvff;
            interruptMask |= 1u << index;
        }
    }
    return interruptMask;
}

uint64_t PS2Memory::eeTimerCyclesToNextInterrupt() const noexcept
{
    uint64_t nearest = std::numeric_limits<uint64_t>::max();
    for (const EeTimer &timer : m_eeTimers)
    {
        if ((timer.mode & kEeTimerModeCue) == 0u)
        {
            continue;
        }

        const uint32_t count = timer.count & 0xFFFFu;
        const uint32_t compare = timer.compare & 0xFFFFu;
        const uint64_t compareDistance = ticksUntilMatch(count, compare);
        const uint64_t overflowDistance = 0x10000ull - count;
        uint64_t eventTicks = std::numeric_limits<uint64_t>::max();

        if ((timer.mode & kEeTimerModeCmpe) != 0u &&
            (timer.mode & kEeTimerModeEquf) == 0u)
        {
            eventTicks = compareDistance;
        }
        const bool overflowCanOccur = (timer.mode & kEeTimerModeZret) == 0u ||
                                      overflowDistance <= compareDistance;
        if (overflowCanOccur &&
            (timer.mode & kEeTimerModeOvfe) != 0u &&
            (timer.mode & kEeTimerModeOvff) == 0u)
        {
            eventTicks = std::min(eventTicks, overflowDistance);
        }
        if (eventTicks == std::numeric_limits<uint64_t>::max())
        {
            continue;
        }

        const uint64_t clockHz = kEeTimerClockHz[timer.mode & kEeTimerModeClksMask];
        const uint64_t numerator = eventTicks * kEeClockHz - timer.clockRemainder;
        const uint64_t cycles = (numerator + clockHz - 1u) / clockHz;
        nearest = std::min(nearest, std::max<uint64_t>(1u, cycles));
    }
    return nearest;
}

bool PS2Memory::isScratchpad(uint32_t address) const
{
    return ps2IsScratchpadAddress(address);
}

uint8_t *PS2Memory::mapVuMemory(uint32_t physAddr, uint32_t size, uint32_t &offset, uint32_t &limit)
{
    return const_cast<uint8_t *>(static_cast<const PS2Memory *>(this)->mapVuMemory(physAddr, size, offset, limit));
}

const uint8_t *PS2Memory::mapVuMemory(uint32_t physAddr, uint32_t size, uint32_t &offset, uint32_t &limit) const
{
    auto mapRange = [&](uint32_t base, uint32_t rangeSize, const uint8_t *ptr) -> const uint8_t *
    {
        if (!ptr || physAddr < base)
        {
            return nullptr;
        }
        const uint32_t local = physAddr - base;
        if (local >= rangeSize || size > (rangeSize - local))
        {
            return nullptr;
        }
        offset = local;
        limit = rangeSize;
        return ptr;
    };

    if (const uint8_t *ptr = mapRange(PS2_VU0_CODE_BASE, PS2_VU0_CODE_SIZE, m_vu0Code))
    {
        return ptr;
    }
    if (const uint8_t *ptr = mapRange(PS2_VU0_DATA_BASE, PS2_VU0_DATA_SIZE, m_vu0Data))
    {
        return ptr;
    }
    if (const uint8_t *ptr = mapRange(PS2_VU1_CODE_BASE, PS2_VU1_CODE_SIZE, m_vu1Code))
    {
        return ptr;
    }
    return mapRange(PS2_VU1_DATA_BASE, PS2_VU1_DATA_SIZE, m_vu1Data);
}

uint32_t PS2Memory::translateAddress(uint32_t virtualAddress)
{
    if (isScratchpad(virtualAddress))
    {
        return ps2ScratchpadOffset(virtualAddress);
    }

    // EE uncached aliases of main RAM (per PS2 memory map):
    //   0x20000000-0x3FFFFFFF -> 32MB mirror of RDRAM
    // This includes the accelerated window rooted at 0x30100000.
    if (Ps2IsUncachedRamMirrorAddress(virtualAddress))
    {
        return virtualAddress & PS2_RAM_MASK;
    }

    // KSEG0/KSEG1 direct-mapped window.
    if (Ps2IsKseg01Address(virtualAddress))
    {
        return Ps2DirectMappedPhysicalAddress(virtualAddress);
    }

    // In this runtime, low segments are treated as physical-style addresses already.
    if (virtualAddress < 0x80000000)
    {
        return virtualAddress;
    }

    // KSEG2/KSEG3 are TLB mapped.
    if (Ps2IsKseg23Address(virtualAddress))
    {
        for (const auto &entry : m_tlbEntries)
        {
            if (entry.valid)
            {
                // PageMask uses bits [24:13]. Build an address-level mask (plus 4KB base page bits).
                const uint32_t mask = entry.mask & 0x01FFE000u;
                const uint32_t compareMask = ~(mask | 0xFFFu);
                if ((virtualAddress & compareMask) == (entry.vpn & compareMask))
                {
                    // TLB hit
                    const uint32_t pageOffsetMask = mask | 0xFFFu;
                    const uint32_t physBase = entry.pfn << 12;
                    return physBase | (virtualAddress & pageOffsetMask);
                }
            }
        }
        throw std::runtime_error("TLB miss for address: 0x" + std::to_string(virtualAddress));
    }

    return virtualAddress;
}

bool PS2Memory::tlbRead(uint32_t index, uint32_t &vpn, uint32_t &pfn, uint32_t &mask, bool &valid) const
{
    if (index >= m_tlbEntries.size())
    {
        return false;
    }

    const TLBEntry &entry = m_tlbEntries[index];
    vpn = entry.vpn;
    pfn = entry.pfn;
    mask = entry.mask;
    valid = entry.valid;
    return true;
}

bool PS2Memory::tlbWrite(uint32_t index, uint32_t vpn, uint32_t pfn, uint32_t mask, bool valid)
{
    if (index >= m_tlbEntries.size())
    {
        return false;
    }

    TLBEntry &entry = m_tlbEntries[index];
    entry.vpn = vpn & 0xFFFFF000u;
    entry.pfn = pfn & 0x000FFFFFu;
    entry.mask = mask & 0x01FFE000u;
    entry.valid = valid;
    return true;
}

int32_t PS2Memory::tlbProbe(uint32_t vpn) const
{
    const uint32_t normalizedVpn = vpn & 0xFFFFF000u;
    for (uint32_t i = 0; i < static_cast<uint32_t>(m_tlbEntries.size()); ++i)
    {
        const TLBEntry &entry = m_tlbEntries[i];
        if (!entry.valid)
        {
            continue;
        }

        const uint32_t mask = entry.mask & 0x01FFE000u;
        const uint32_t compareMask = ~(mask | 0xFFFu);
        if ((normalizedVpn & compareMask) == (entry.vpn & compareMask))
        {
            return static_cast<int32_t>(i);
        }
    }

    return -1;
}

uint8_t PS2Memory::read8(uint32_t address)
{
    vif1SyncForAddress(address); // the VIF1 worker's effects, if any are pending (session 16)
    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return m_scratchpad[physAddr];
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return m_rdram[physAddr];
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint8_t), vuOffset, vuLimit))
    {
        (void)vuLimit;
        return vuMem[vuOffset];
    }
    else if (isIoRegister(physAddr))
    {
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t value = readIORegister(regAddr);
        uint32_t shift = (physAddr & 3) * 8;
        return static_cast<uint8_t>((value >> shift) & 0xFF);
    }

    return 0;
}

uint16_t PS2Memory::read16(uint32_t address)
{
    vif1SyncForAddress(address); // the VIF1 worker's effects, if any are pending (session 16)
    if (address & 1)
    {
        throw std::runtime_error("Unaligned 16-bit read at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return loadScalar<uint16_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, "read16 scratchpad", address);
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return loadScalar<uint16_t>(m_rdram, physAddr, PS2_RAM_SIZE, "read16 rdram", address);
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint16_t), vuOffset, vuLimit))
    {
        return loadScalar<uint16_t>(vuMem, vuOffset, vuLimit, "read16 vu", address);
    }
    else if (isIoRegister(physAddr))
    {
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t value = readIORegister(regAddr);
        uint32_t shift = (physAddr & 2) * 8;
        return static_cast<uint16_t>((value >> shift) & 0xFFFF);
    }

    return 0;
}

uint32_t PS2Memory::read32(uint32_t address)
{
    if (g_vif1AsyncStats) // TEMP diag
        vif1StatAddress(m_vif1Pending.load(std::memory_order_acquire) != 0u, vif1ObservedAddress(address), address);
    vif1SyncForAddress(address); // the VIF1 worker's effects, if any are pending (session 16)
    if (address & 3)
    {
        throw std::runtime_error("Unaligned 32-bit read at address: 0x" + std::to_string(address));
    }

    // EE hardware registers: nothing below can claim 0x10000000-0x1000FFFF (not GS, scratchpad, a
    // RAM mirror, KSEG, RAM or VU memory), and the game polls them constantly - classifying the
    // address cost more than reading the register (session 18).
    if (address - PS2_IO_BASE < PS2_IO_SIZE)
        return readIORegister(address);

    if (isGsPrivReg(address))
    {
        uint32_t off = address & 7;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            uint64_t val = gs_regs.csr.load();
            return (uint32_t)(val >> (off * 8));
        }
        uint64_t *reg = gsRegPtr(gs_regs, address);
        if (!reg)
            return 0;
        uint64_t val = *reg;
        return (uint32_t)(val >> (off * 8));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return loadScalar<uint32_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, "read32 scratchpad", address);
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return loadScalar<uint32_t>(m_rdram, physAddr, PS2_RAM_SIZE, "read32 rdram", address);
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint32_t), vuOffset, vuLimit))
    {
        return loadScalar<uint32_t>(vuMem, vuOffset, vuLimit, "read32 vu", address);
    }
    else if (isIoRegister(physAddr))
    {
        return readIORegister(physAddr);
    }

    return 0;
}

uint64_t PS2Memory::read64(uint32_t address)
{
    vif1SyncForAddress(address); // the VIF1 worker's effects, if any are pending (session 16)
    if (address & 7)
    {
        throw std::runtime_error("Unaligned 64-bit read at address: 0x" + std::to_string(address));
    }

    if (isGsPrivReg(address))
    {
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            return gs_regs.csr.load();
        }
        uint64_t *reg = gsRegPtr(gs_regs, address);
        return reg ? *reg : 0;
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        return loadScalar<uint64_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, "read64 scratchpad", address);
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        return loadScalar<uint64_t>(m_rdram, physAddr, PS2_RAM_SIZE, "read64 rdram", address);
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint64_t), vuOffset, vuLimit))
    {
        return loadScalar<uint64_t>(vuMem, vuOffset, vuLimit, "read64 vu", address);
    }

    // 64-bit IO read: compose from the two adjacent 32-bit IO register slots
    // to avoid any side-effects from read32 handlers.
    if (isIoRegister(address))
    {
        uint32_t lo = m_ioRegisters.count(address) ? m_ioRegisters[address] : 0u;
        uint32_t hi = m_ioRegisters.count(address + 4) ? m_ioRegisters[address + 4] : 0u;
        return static_cast<uint64_t>(lo) | (static_cast<uint64_t>(hi) << 32);
    }
    return (uint64_t)read32(address) | ((uint64_t)read32(address + 4) << 32);
}

__m128i PS2Memory::read128(uint32_t address)
{
    vif1SyncForAddress(address); // the VIF1 worker's effects, if any are pending (session 16)
    if (address & 15)
    {
        throw std::runtime_error("Unaligned 128-bit read at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        inRange(physAddr, sizeof(__m128i), PS2_SCRATCHPAD_SIZE, "read128 scratchpad", address);
        return _mm_loadu_si128(reinterpret_cast<__m128i *>(&m_scratchpad[physAddr]));
    }
    if (physAddr < PS2_RAM_SIZE)
    {
        inRange(physAddr, sizeof(__m128i), PS2_RAM_SIZE, "read128 rdram", address);
        return _mm_loadu_si128(reinterpret_cast<__m128i *>(&m_rdram[physAddr]));
    }
    uint32_t vuOffset = 0;
    uint32_t vuLimit = 0;
    if (const uint8_t *vuMem = mapVuMemory(physAddr, sizeof(__m128i), vuOffset, vuLimit))
    {
        inRange(vuOffset, sizeof(__m128i), vuLimit, "read128 vu", address);
        return _mm_loadu_si128(reinterpret_cast<const __m128i *>(vuMem + vuOffset));
    }

    if (physAddr == 0x10007000u && ipuEmulated())
    {
        alignas(16) uint8_t qword[16] = {};
        PS2_IPU().readOutFifo(qword);
        return _mm_load_si128(reinterpret_cast<const __m128i *>(qword));
    }

    // 128-bit reads are primarily for quad-word loads in the EE, which are only valid for RAM areas
    // Return zeroes for unsupported areas
    return _mm_setzero_si128();
}

void PS2Memory::write8(uint32_t address, uint8_t value)
{
    vif1SyncForAddress(address); // the VIF1 worker's effects, if any are pending (session 16)
    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        m_scratchpad[physAddr] = value;
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        m_rdram[physAddr] = value;
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint8_t), vuOffset, vuLimit))
        {
            (void)vuLimit;
            vuMem[vuOffset] = value;
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        // IO registers - handle byte writes by modifying the appropriate byte in the word
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t shift = (physAddr & 3) * 8;
        uint32_t mask = ~(0xFF << shift);
        uint32_t newValue = (m_ioRegisters[regAddr] & mask) | ((uint32_t)value << shift);
        writeIORegister(regAddr, newValue);
    }
}

void PS2Memory::write16(uint32_t address, uint16_t value)
{
    vif1SyncForAddress(address); // the VIF1 worker's effects, if any are pending (session 16)
    if (address & 1)
    {
        throw std::runtime_error("Unaligned 16-bit write at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        storeScalar<uint16_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, value, "write16 scratchpad", address);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        storeScalar<uint16_t>(m_rdram, physAddr, PS2_RAM_SIZE, value, "write16 rdram", address);
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint16_t), vuOffset, vuLimit))
        {
            storeScalar<uint16_t>(vuMem, vuOffset, vuLimit, value, "write16 vu", address);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        uint32_t regAddr = physAddr & ~0x3;
        uint32_t shift = (physAddr & 2) * 8;
        uint32_t mask = ~(0xFFFF << shift);
        uint32_t newValue = (m_ioRegisters[regAddr] & mask) | ((uint32_t)value << shift);
        writeIORegister(regAddr, newValue);
    }
}






// ---- PS2X_FPU_CVT_TRACE (session 15): which CVT.W.S sites did round-to-nearest get wrong? ------
namespace
{
    struct CvtSiteStats
    {
        uint64_t total = 0;
        uint64_t differ = 0;
        float lastValue = 0.0f;
        int32_t lastTrunc = 0;
        int32_t lastRound = 0;
    };
    std::unordered_map<uint32_t, CvtSiteStats> g_cvtSites;
    std::chrono::steady_clock::time_point g_cvtLastReport{};
}

void Ps2FpuCvtTraceRecord(uint32_t pc, float value, int32_t truncated, int32_t rounded)
{
    CvtSiteStats &site = g_cvtSites[pc];
    ++site.total;
    if (truncated != rounded)
    {
        ++site.differ;
        site.lastValue = value;
        site.lastTrunc = truncated;
        site.lastRound = rounded;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - g_cvtLastReport < std::chrono::seconds(10))
        return;
    g_cvtLastReport = now;
    std::vector<std::pair<uint32_t, CvtSiteStats>> rows(g_cvtSites.begin(), g_cvtSites.end());
    std::sort(rows.begin(), rows.end(), [](const auto &l, const auto &r) { return l.second.differ > r.second.differ; });
    std::fprintf(stderr, "[cvtw] %zu sites seen; those where round-to-nearest != truncate:\n", rows.size());
    int shown = 0;
    for (const auto &row : rows)
    {
        if (row.second.differ == 0u || shown++ >= 40)
            break;
        std::fprintf(stderr, "[cvtw]   pc=0x%06X  differ=%llu of %llu  last %.6g -> trunc %d / round %d\n",
                     row.first, (unsigned long long)row.second.differ, (unsigned long long)row.second.total,
                     row.second.lastValue, row.second.lastTrunc, row.second.lastRound);
    }
    std::fflush(stderr);
}
// --- TEMP diag: per-window census of the display-list pipeline
namespace ps2xgfx
{
    Census g_census{};
    const unsigned char *g_scanRdram = nullptr; // TEMP diag
    const void *g_scanVsyncTick = nullptr;      // TEMP diag: &PS2Memory::gs().vsyncTick
    unsigned int g_lastMscalPc = 0u;            // TEMP diag
    unsigned int g_lastMscalTop = 0u;           // TEMP diag
    unsigned int g_path1Program = 0u;           // TEMP diag (session 15)
    unsigned int g_lastVuJalr = 0u;             // TEMP diag (session 15)
    unsigned int g_path1Routine = 0u;           // TEMP diag (session 15)
    unsigned char g_vuInputSnapshot[16384] = {}; // TEMP diag (session 15)
    unsigned int g_vuInputValid = 0u;            // TEMP diag (session 15)
    unsigned int g_vuInputTop = 0u;              // TEMP diag (session 15)
    unsigned char g_vuPreSnapshot[16384] = {};   // TEMP diag (session 15)
    unsigned int g_vuPreValid = 0u;              // TEMP diag (session 15)
    const unsigned char *g_vif1PacketBase = nullptr; // TEMP diag (session 15)
    unsigned int g_vif1PacketPhys = 0u;
    const char *g_vif1PacketKind = "?";

    // ---- TEMP diag (session 15): chain-buffer segment map ------------------------------------
    // The vertex explosion's bad ribbon node reaches VIF1 inside a chain buffer - a copy the DMA
    // chain walker assembles from several guest regions - so the VIF1 probe can only report an
    // offset into that copy. Recording where each appended segment came from turns the offset back
    // into the guest address the EE wrote, which is what IDA needs.
    //
    // Keyed by the buffer's data pointer: the buffer is std::move'd into a PendingTransfer and
    // then into a vector, and a vector move keeps its heap allocation, so the pointer the walker
    // saw is the pointer processVIF1Data later receives. Entries are dropped once the transfer is
    // processed, so a reused allocation cannot be looked up against stale segments.
    struct ChainSegmentRecord
    {
        unsigned int offset;
        unsigned int guestAddr;
        unsigned int bytes;
    };
    std::mutex g_chainSegMutex;
    std::unordered_map<const unsigned char *, std::vector<ChainSegmentRecord>> g_chainSegs;

    // Read once at load time, not through a function-local static: this is asked once per DMA
    // chain segment, and a local static is a guard check on every call (4 #51, #90).
    const bool g_chainSegmentsOn = []()
    {
        const char *value = std::getenv("PS2X_VIF1_WILD");
        const char *match = std::getenv("PS2X_VIF1_MATCH");
        return (value != nullptr && *value != 0 && *value != '0') ||
               (match != nullptr && *match != 0);
    }();

    bool chainSegmentsEnabled()
    {
        return g_chainSegmentsOn;
    }

    void commitChainSegments(const unsigned char *buffer, std::vector<ChainSegmentRecord> &&segments)
    {
        std::lock_guard<std::mutex> lock(g_chainSegMutex);
        g_chainSegs[buffer] = std::move(segments);
    }

    void forgetChainSegments(const unsigned char *buffer)
    {
        std::lock_guard<std::mutex> lock(g_chainSegMutex);
        g_chainSegs.erase(buffer);
    }

    unsigned int chainGuestAddress(const unsigned char *buffer, unsigned int offset)
    {
        std::lock_guard<std::mutex> lock(g_chainSegMutex);
        const auto it = g_chainSegs.find(buffer);
        if (it == g_chainSegs.end())
            return 0xFFFFFFFFu;
        for (const ChainSegmentRecord &seg : it->second)
            if (offset >= seg.offset && offset < seg.offset + seg.bytes)
                return seg.guestAddr + (offset - seg.offset);
        return 0xFFFFFFFFu;
    }
    unsigned int vuInputCaptureTbp()
    {
        static const unsigned int s_tbp = []() -> unsigned int
        {
            const char *value = std::getenv("PS2X_VU_INDUMP");
            if (value == nullptr || *value == 0 || *value == '0')
                return 0u;
            return static_cast<unsigned int>(std::strtoul(value, nullptr, 10));
        }();
        return s_tbp;
    }
    bool vuInputCaptureEnabled()
    {
        static const bool s_on = []()
        {
            const char *value = std::getenv("PS2X_VU_INDUMP");
            return value != nullptr && *value != 0 && *value != '0';
        }();
        return s_on;
    }
    unsigned int g_path1Source = 0u;            // TEMP diag (session 15)
    const unsigned char *g_scanVram = nullptr;  // TEMP diag
    const unsigned char *g_scanVu1Code = nullptr; // the F11 snapshot (session 29)
    const unsigned char *g_scanVu1Data = nullptr;


    namespace
    {
        FILE *g_gifDumpFile = nullptr;
        bool g_gifDumpTried = false;
        uint64_t g_gifDumpFlips = 0;
        uint64_t g_gifDumpAfter = 0;
        uint64_t g_gifDumpFrames = 3;
        double g_gifDumpAfterSeconds = 0.0;
        std::chrono::steady_clock::time_point g_gifDumpStart = std::chrono::steady_clock::now();
        uint64_t g_gifDumpFirstFrame = 0;
        bool g_gifDumpArmed = false;
        uint32_t g_gifDumpWhenAddress = 0u;
        uint32_t g_gifDumpWhenValue = 0u;
        bool g_gifDumpHasWhen = false;

        bool gifDumpReady()
        {
            if (!g_gifDumpTried)
            {
                g_gifDumpTried = true;
                const char *path = std::getenv("PS2X_GIF_DUMP");
                if (path && *path)
                {
                    g_gifDumpFile = std::fopen(path, "wb");
                    if (const char *after = std::getenv("PS2X_GIF_DUMP_AFTER"))
                        g_gifDumpAfter = std::strtoull(after, nullptr, 10);
                    if (const char *frames = std::getenv("PS2X_GIF_DUMP_FRAMES"))
                        g_gifDumpFrames = std::strtoull(frames, nullptr, 10);
                    if (const char *seconds = std::getenv("PS2X_GIF_DUMP_AFTER_SECONDS"))
                        g_gifDumpAfterSeconds = std::strtod(seconds, nullptr);
                    // PS2X_GIF_DUMP_WHEN=<hex addr>=<hex value>: start recording on the first frame
                    // the guest word at that address holds that value. Driving the front end takes
                    // several minutes and varies by a couple of them between runs, so arming the
                    // capture on a wall clock kept catching a menu instead of the screen wanted.
                    if (const char *when = std::getenv("PS2X_GIF_DUMP_WHEN"))
                    {
                        char *stop = nullptr;
                        const unsigned long address = std::strtoul(when, &stop, 16);
                        if (stop && *stop == '=')
                        {
                            g_gifDumpWhenAddress = (uint32_t)(address & 0x01FFFFFFu);
                            g_gifDumpWhenValue = (uint32_t)std::strtoul(stop + 1, nullptr, 16);
                            g_gifDumpHasWhen = true;
                        }
                    }
                }
            }
            if (!g_gifDumpFile)
                return false;
            if (g_gifDumpHasWhen)
            {
                if (!g_gifDumpArmed)
                {
                    if (!g_scanRdram)
                        return false;
                    uint32_t observed = 0u;
                    std::memcpy(&observed, g_scanRdram + g_gifDumpWhenAddress, sizeof(observed));
                    if (observed != g_gifDumpWhenValue)
                        return false;
                    g_gifDumpArmed = true;
                    g_gifDumpFirstFrame = g_gifDumpFlips;
                }
                return g_gifDumpFlips < g_gifDumpFirstFrame + g_gifDumpFrames;
            }
            if (g_gifDumpAfterSeconds > 0.0)
            {
                if (!g_gifDumpArmed)
                {
                    const std::chrono::duration<double> elapsed =
                        std::chrono::steady_clock::now() - g_gifDumpStart;
                    if (elapsed.count() < g_gifDumpAfterSeconds)
                        return false;
                    g_gifDumpArmed = true;
                    g_gifDumpFirstFrame = g_gifDumpFlips;
                }
                return g_gifDumpFlips < g_gifDumpFirstFrame + g_gifDumpFrames;
            }
            return g_gifDumpFlips >= g_gifDumpAfter &&
                   g_gifDumpFlips < g_gifDumpAfter + g_gifDumpFrames;
        }
    }

    namespace
    {
        // The bug snapshot (session 28): armed from the main thread, written by whichever thread
        // carries GIF packets and flips.
        std::mutex g_snapMutex;
        std::atomic<bool> g_snapActive{false};
        FILE *g_snapFile = nullptr;
        FILE *g_snapVif1File = nullptr; // session 29: the VIF1 packets of the same frames
        std::string g_snapBase;
        int g_snapFrames = 0;
        bool g_snapStarted = false;

        void writeWhole(const std::string &path, const unsigned char *a, size_t aSize,
                        const unsigned char *b = nullptr, size_t bSize = 0u)
        {
            if (a == nullptr)
                return;
            if (FILE *f = std::fopen(path.c_str(), "wb"))
            {
                std::fwrite(a, 1, aSize, f);
                if (b != nullptr)
                    std::fwrite(b, 1, bSize, f);
                std::fclose(f);
            }
        }

        void snapshotVif1(const unsigned char *data, unsigned int sizeBytes)
        {
            if (!g_snapActive.load(std::memory_order_acquire) || !data || sizeBytes == 0u)
                return;
            std::lock_guard<std::mutex> lock(g_snapMutex);
            if (g_snapVif1File == nullptr || !g_snapStarted)
                return;
            std::fwrite(&sizeBytes, 4, 1, g_snapVif1File);
            std::fwrite(data, 1, sizeBytes, g_snapVif1File);
        }

        void snapshotPacket(uint32_t pathId, const uint8_t *data, uint32_t sizeBytes)
        {
            if (!g_snapActive.load(std::memory_order_acquire) || !data || sizeBytes == 0u)
                return;
            std::lock_guard<std::mutex> lock(g_snapMutex);
            if (g_snapFile == nullptr || !g_snapStarted)
                return;
            const uint8_t kind = 0u;
            const uint8_t path = static_cast<uint8_t>(pathId);
            std::fwrite(&kind, 1, 1, g_snapFile);
            std::fwrite(&path, 1, 1, g_snapFile);
            std::fwrite(&sizeBytes, 4, 1, g_snapFile);
            std::fwrite(data, 1, sizeBytes, g_snapFile);
        }

        void snapshotFlip()
        {
            if (!g_snapActive.load(std::memory_order_acquire))
                return;
            std::lock_guard<std::mutex> lock(g_snapMutex);
            if (g_snapFile == nullptr)
                return;
            if (!g_snapStarted)
            {
                g_snapStarted = true;
                writeWhole(g_snapBase + ".vram", g_scanVram, 4u * 1024u * 1024u);
                // Session 29: the game's state too - main RAM (32 MB) and VU1 code + data memory
                // (16 KB each, in that order) - so a bug in what the game computes can be read off.
                writeWhole(g_snapBase + ".ram", g_scanRdram, 32u * 1024u * 1024u);
                writeWhole(g_snapBase + ".vu1", g_scanVu1Code, PS2_VU1_CODE_SIZE, g_scanVu1Data, PS2_VU1_DATA_SIZE);
                return;
            }
            const uint8_t kind = 1u;
            std::fwrite(&kind, 1, 1, g_snapFile);
            if (g_snapVif1File != nullptr)
            {
                const uint32_t flipMark = 0u; // a zero-size record = a flip
                std::fwrite(&flipMark, 4, 1, g_snapVif1File);
            }
            if (--g_snapFrames <= 0)
            {
                std::fclose(g_snapFile);
                g_snapFile = nullptr;
                if (g_snapVif1File != nullptr)
                {
                    std::fclose(g_snapVif1File);
                    g_snapVif1File = nullptr;
                }
                g_snapActive.store(false, std::memory_order_release);
                std::fprintf(stderr, "[snapshot] GS dump written: %s.gif / .vram\n", g_snapBase.c_str());
            }
        }
    }

    bool gifSnapshotArm(const std::string &base, int frames)
    {
        std::lock_guard<std::mutex> lock(g_snapMutex);
        if (g_snapFile != nullptr)
            return false;
        g_snapFile = std::fopen((base + ".gif").c_str(), "wb");
        if (g_snapFile == nullptr)
            return false;
        g_snapVif1File = std::fopen((base + ".vif1").c_str(), "wb");
        g_snapBase = base;
        g_snapFrames = std::max(1, frames);
        g_snapStarted = false;
        g_snapActive.store(true, std::memory_order_release);
        return true;
    }

    void gifDumpPacket(uint32_t pathId, const uint8_t *data, uint32_t sizeBytes)
    {
        snapshotPacket(pathId, data, sizeBytes);
        if (!gifDumpReady() || !data || sizeBytes == 0u)
            return;
        const uint8_t kind = 0u;
        const uint8_t path = static_cast<uint8_t>(pathId);
        std::fwrite(&kind, 1, 1, g_gifDumpFile);
        std::fwrite(&path, 1, 1, g_gifDumpFile);
        std::fwrite(&sizeBytes, 4, 1, g_gifDumpFile);
        std::fwrite(data, 1, sizeBytes, g_gifDumpFile);
    }

    void gifDumpFlip()
    {
        snapshotFlip();
        const bool wasDumping = gifDumpReady();
        if (wasDumping)
        {
            const uint8_t kind = 1u;
            std::fwrite(&kind, 1, 1, g_gifDumpFile);
        }
        ++g_gifDumpFlips;
        if (wasDumping && !gifDumpReady() && g_gifDumpFile)
        {
            std::fflush(g_gifDumpFile);
            std::fclose(g_gifDumpFile);
            g_gifDumpFile = nullptr;
        }
    }


    void clipSample(float x, float y, float z, float w, unsigned int flags)
    {
        static const long s_samples = []()
        {
            const char *value = std::getenv("PS2X_CLIP_SAMPLES");
            return value ? std::strtol(value, nullptr, 10) : 0;
        }();
        if (s_samples <= 0)
            return;
        static std::chrono::steady_clock::time_point s_last = std::chrono::steady_clock::now();
        static long s_left = 0;
        const auto now = std::chrono::steady_clock::now();
        if (now - s_last >= std::chrono::seconds(2))
        {
            s_last = now;
            s_left = s_samples;
        }
        if (s_left <= 0)
            return;
        --s_left;
        std::fprintf(stderr, "[clip] x=%g y=%g z=%g w=%g flags=0x%02X\n", x, y, z, w, flags);
    }


    void vu1Dump(const unsigned char *code, unsigned int codeSize,
                 const unsigned char *data, unsigned int dataSize, unsigned int startPc)
    {
        static const char *s_path = std::getenv("PS2X_VU1_DUMP");
        if (!s_path || !*s_path)
            return;
        static const double s_after = []()
        {
            const char *value = std::getenv("PS2X_VU1_DUMP_AFTER_SECONDS");
            return value ? std::strtod(value, nullptr) : 0.0;
        }();
        static const std::chrono::steady_clock::time_point s_start = std::chrono::steady_clock::now();
        const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - s_start;
        if (elapsed.count() < s_after)
            return;

        static std::set<unsigned int> s_entryPoints;
        static bool s_wroteMemory = false;
        s_entryPoints.insert(startPc);
        if (!s_wroteMemory)
        {
            s_wroteMemory = true;
            std::string base(s_path);
            if (FILE *f = std::fopen((base + ".code").c_str(), "wb"))
            {
                std::fwrite(code, 1, codeSize, f);
                std::fclose(f);
            }
            if (FILE *f = std::fopen((base + ".data").c_str(), "wb"))
            {
                std::fwrite(data, 1, dataSize, f);
                std::fclose(f);
            }
        }
        static std::chrono::steady_clock::time_point s_lastList = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        if (now - s_lastList >= std::chrono::seconds(2))
        {
            s_lastList = now;
            std::fprintf(stderr, "[vu1] entry points:");
            for (unsigned int pc : s_entryPoints)
                std::fprintf(stderr, " 0x%X", pc);
            std::fprintf(stderr, "\n");
        }
    }


    void vif1Dump(const unsigned char *data, unsigned int sizeBytes)
    {
        snapshotVif1(data, sizeBytes);
        static const char *s_path = std::getenv("PS2X_VIF1_DUMP");
        if (!s_path || !*s_path || !data || sizeBytes == 0u)
            return;
        static const double s_after = []()
        {
            const char *value = std::getenv("PS2X_VIF1_DUMP_AFTER_SECONDS");
            return value ? std::strtod(value, nullptr) : 0.0;
        }();
        static const long s_calls = []()
        {
            const char *value = std::getenv("PS2X_VIF1_DUMP_CALLS");
            return value ? std::strtol(value, nullptr, 10) : 200;
        }();
        static const std::chrono::steady_clock::time_point s_start = std::chrono::steady_clock::now();
        static FILE *s_file = nullptr;
        static long s_left = -1;
        if (s_left == 0)
            return;
        const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - s_start;
        if (elapsed.count() < s_after)
            return;
        if (!s_file)
        {
            s_file = std::fopen(s_path, "wb");
            if (!s_file)
            {
                s_left = 0;
                return;
            }
            s_left = s_calls;
        }
        std::fwrite(&sizeBytes, 4, 1, s_file);
        std::fwrite(data, 1, sizeBytes, s_file);
        if (--s_left == 0)
        {
            std::fflush(s_file);
            std::fclose(s_file);
            s_file = nullptr;
        }
    }


    // Checked at the call sites too: the call itself was 0.5% of the EE thread, once per VIF1
    // chain segment, for a diagnostic that is off (session 18).
    const bool g_findHeader = []()
    {
        const char *value = std::getenv("PS2X_FIND_HEADER");
        return value != nullptr && *value != '0' && *value != '\0';
    }();

    void headerScan(const unsigned char *data, unsigned int sizeBytes,
                    unsigned int guestBase, const char *space, const void *hostBase)
    {
        if (!g_findHeader || !data || sizeBytes < 4u)
            return;
        static int s_left = 12;
        if (s_left <= 0)
            return;
        const unsigned int kHeaderCode = 0x6C158000u; // UNPACK V4-32, num 21, address 0 + TOPS
        for (unsigned int i = 0; i + 4u <= sizeBytes; i += 4u)
        {
            unsigned int word = 0u;
            std::memcpy(&word, data + i, sizeof(word));
            if (word != kHeaderCode)
                continue;
            --s_left;
            // PS2X_FIND_HEADER=2: also look for the game's own copy of this matrix elsewhere in RAM.
            static const bool s_scanRam = []()
            {
                const char *value = std::getenv("PS2X_FIND_HEADER");
                return value != nullptr && value[0] == '2';
            }();
            if (s_scanRam && i + 4u + 5u * 16u <= sizeBytes && g_scanRdram)
            {
                const unsigned char *needle = data + i + 4u + 16u; // VF20: the first matrix column
                int found = 0;
                for (unsigned int a = 0; a + 16u <= 0x2000000u && found < 6; a += 16u)
                {
                    if (a >= 0x680000u && a < 0x700000u)
                        continue; // the display-list ring itself
                    if (std::memcmp(g_scanRdram + a, needle, 16) == 0)
                    {
                        std::fprintf(stderr, "[hdr:copy] matrix column also at guest 0x%08X\n", a);
                        ++found;
                    }
                }
                if (found == 0)
                    std::fprintf(stderr, "[hdr:copy] no copy of that matrix column elsewhere in RAM\n");
            }
            std::fprintf(stderr, "[hdr] %s guest=0x%08X host=%p (code at +0x%X of a %u-byte transfer)\n",
                         space, guestBase + i + 4u,
                         static_cast<const void *>(static_cast<const unsigned char *>(hostBase) + (guestBase + i + 4u)),
                         i, sizeBytes);
            break;
        }
    }

    // PS2X_DUMP_MATRICES=1: prints the renderer's camera/screen matrices (.bss globals) every window.
    void dumpMatrices()
    {
        // TEMP diag (PS2X_SONGPOS=1): the song clock and the two ship-intro ticks it is compared
        // against. Amplitude's intro camera ends when the tick passes ship_intro_end_tick, so a
        // frozen tick keeps the warp screen up for ever.
        {
            static const bool s_songPos = []()
            {
                const char *value = std::getenv("PS2X_SONGPOS");
                return value != nullptr && *value != '0' && *value != '\0';
            }();
            static std::chrono::steady_clock::time_point s_songLast = std::chrono::steady_clock::now();
            const auto songNow = std::chrono::steady_clock::now();
            if (s_songPos && g_scanRdram && songNow - s_songLast >= std::chrono::seconds(2))
            {
                s_songLast = songNow;
                uint32_t gameObject = 0;
                std::memcpy(&gameObject, g_scanRdram + 0x440D44u, sizeof(gameObject));
                float introEnd = 0.0f;
                float blendEnd = 0.0f;
                std::memcpy(&introEnd, g_scanRdram + 0x3AF9B8u, sizeof(introEnd));
                std::memcpy(&blendEnd, g_scanRdram + 0x3AF9BCu, sizeof(blendEnd));
                float tick = 0.0f;
                uint32_t mode = 0;
                const uint32_t object = gameObject & 0x01FFFFFFu;
                if (object != 0u && object + 0x160u < 0x02000000u)
                {
                    std::memcpy(&tick, g_scanRdram + object + 344u, sizeof(tick));
                    std::memcpy(&mode, g_scanRdram + object + 84u, sizeof(mode));
                }
                float worldScale = 0.0f;   // flt_43B064: the scale every tunnel/ship offset is multiplied by
                float shipScale = 0.0f;    // flt_3AF970
                float viewDistance = 0.0f; // flt_43B2B0
                std::memcpy(&worldScale, g_scanRdram + 0x43B064u, sizeof(worldScale));
                std::memcpy(&shipScale, g_scanRdram + 0x3AF970u, sizeof(shipScale));
                std::memcpy(&viewDistance, g_scanRdram + 0x43B2B0u, sizeof(viewDistance));
                std::fprintf(stderr, "[songpos] game=0x%08X tick=%.3f mode=%u introEnd=%.1f blendEnd=%.1f world=%g ship=%g viewdist=%g\n",
                             gameObject, tick, mode, introEnd, blendEnd, worldScale, shipScale, viewDistance);
            }
        }

        static const bool s_enabled = []()
        {
            const char *value = std::getenv("PS2X_DUMP_MATRICES");
            return value != nullptr && *value != '0' && *value != '\0';
        }();
        if (!s_enabled || !g_scanRdram)
            return;
        static std::chrono::steady_clock::time_point s_last = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        if (now - s_last < std::chrono::seconds(2))
            return;
        s_last = now;
        for (unsigned int a = 0x43C1A0u; a < 0x43C340u; a += 16u)
        {
            float f[4];
            std::memcpy(f, g_scanRdram + a, sizeof(f));
            std::fprintf(stderr, "[mtx] 0x%06X: %13.6g %13.6g %13.6g %13.6g\n", a, f[0], f[1], f[2], f[3]);
        }
    }

    // PS2X_CLOCK_TRACE=<hexPointerAddr>:<hexOffset> - for Amplitude, 440D44:158, the song
    // position. Prints it next to the vsync counter and the flip count from a single sample.
    // Correlating two separately-timed logs, and dividing by flips rather than by vsyncs, is what
    // made the first measurement of this unreliable (notes #77, #78).
    void clockTrace(unsigned long long flips)
    {
        static const char *s_spec = std::getenv("PS2X_CLOCK_TRACE");
        if (!s_spec || !*s_spec || !g_scanRdram || !g_scanVsyncTick)
            return;
        static unsigned int s_pointerAddr = 0u;
        static unsigned int s_offset = 0u;
        static const bool s_parsed = []()
        {
            const char *spec = std::getenv("PS2X_CLOCK_TRACE");
            char *end = nullptr;
            s_pointerAddr = static_cast<unsigned int>(std::strtoul(spec, &end, 16));
            if (end && *end == ':')
                s_offset = static_cast<unsigned int>(std::strtoul(end + 1, nullptr, 16));
            return true;
        }();
        (void)s_parsed;
        if (s_pointerAddr == 0u || s_pointerAddr + 4u > 0x02000000u)
            return;

        unsigned int object = 0u;
        std::memcpy(&object, g_scanRdram + s_pointerAddr, sizeof(object));
        object &= 0x01FFFFFFu;
        if (object == 0u || object + s_offset + 4u > 0x02000000u)
            return;
        float song = 0.0f;
        std::memcpy(&song, g_scanRdram + object + s_offset, sizeof(song));
        const unsigned long long vsync =
            static_cast<const std::atomic<uint64_t> *>(g_scanVsyncTick)->load(std::memory_order_relaxed);
        std::fprintf(stderr, "[clock] song=%.3f vsync=%llu flips=%llu\n", song, vsync, flips);
    }

    void censusTick()
    {
        static std::chrono::steady_clock::time_point s_last = std::chrono::steady_clock::now();
        const auto now = std::chrono::steady_clock::now();
        if (now - s_last < std::chrono::seconds(2))
            return;
        const double censusWindowMs = std::chrono::duration<double, std::milli>(now - s_last).count();
        s_last = now;
        dumpMatrices();
        { // PS2X_DUMP_RAM=<file> (+ PS2X_DUMP_RAM_AFTER_SECONDS): writes the 32 MB of main memory once.
            static const char *s_ramPath = std::getenv("PS2X_DUMP_RAM");
            static bool s_wroteRam = false;
            if (s_ramPath && *s_ramPath && !s_wroteRam && g_scanRdram)
            {
                static const double s_after = []() {
                    const char *value = std::getenv("PS2X_DUMP_RAM_AFTER_SECONDS");
                    return value ? std::strtod(value, nullptr) : 0.0;
                }();
                static const std::chrono::steady_clock::time_point s_start = std::chrono::steady_clock::now();
                const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - s_start;
                if (elapsed.count() >= s_after)
                {
                    s_wroteRam = true;
                    if (FILE *f = std::fopen(s_ramPath, "wb"))
                    {
                        std::fwrite(g_scanRdram, 1, 32u * 1024u * 1024u, f);
                        std::fclose(f);
                        std::fprintf(stderr, "[ram] wrote %s\n", s_ramPath);
                    }
                }
            }
        }
        { // PS2X_DUMP_VRAM_RAW=<file>: writes the 4 MB GS memory once, for offline texture checks.
            static const char *s_vramPath = std::getenv("PS2X_DUMP_VRAM_RAW");
            static bool s_wrote = false;
            if (s_vramPath && *s_vramPath && !s_wrote && g_scanVram)
            {
                static const double s_after = []() {
                    const char *value = std::getenv("PS2X_DUMP_VRAM_AFTER_SECONDS");
                    return value ? std::strtod(value, nullptr) : 0.0;
                }();
                static const std::chrono::steady_clock::time_point s_start = std::chrono::steady_clock::now();
                const std::chrono::duration<double> elapsed = std::chrono::steady_clock::now() - s_start;
                if (elapsed.count() >= s_after)
                {
                    s_wrote = true;
                    if (FILE *f = std::fopen(s_vramPath, "wb"))
                    {
                        std::fwrite(g_scanVram, 1, 4u * 1024u * 1024u, f);
                        std::fclose(f);
                        std::fprintf(stderr, "[vram] wrote %s\n", s_vramPath);
                    }
                }
            }
        }
        const Census c = g_census;
        g_census = Census{};
        clockTrace(static_cast<unsigned long long>(c.flips));
        perfreport::addFlips(censusWindowMs, c.flips); // --diagnostics: the game's own frame rate
        { // PS2X_AUDIO_STATS=1: is the audio thread actually pulling, and at what rate? Printed
          // here rather than from the callback, which must not do blocking I/O.
            static const bool s_on = []()
            {
                const char *value = std::getenv("PS2X_AUDIO_STATS");
                return value != nullptr && *value != 0 && *value != '0';
            }();
            if (s_on)
            {
                static uint64_t s_lastFrames = 0u;
                static std::chrono::steady_clock::time_point s_lastAt = std::chrono::steady_clock::now();
                const auto now = std::chrono::steady_clock::now();
                const PS2AudioMixer &mixer = ps2AudioMixer();
                const uint64_t frames = mixer.framesMixed();
                const double seconds = std::chrono::duration<double>(now - s_lastAt).count();
                const double rate = seconds > 0.0 ? static_cast<double>(frames - s_lastFrames) / seconds : 0.0;
                uint32_t core0 = 0u, core1 = 0u;
                ps2AudioMixer().takeCorePeaks(core0, core1);
                std::fprintf(stderr,
                             "[audio] pulled %.0f frames/s (want %u) callbacks=%llu voices=%u/%u cores=%u/%u of 24 dropped=%llu "
                             "stolen=%llu peak=%.0f clipped=%llu latency=%.2fms\n",
                             rate, mixer.sampleRate(), (unsigned long long)mixer.callbacks(),
                             mixer.activeVoices(), mixer.peakVoices(), core0, core1,
                             (unsigned long long)mixer.droppedCommands(), (unsigned long long)mixer.notesStolen(),
                             mixer.peakLevel(), (unsigned long long)mixer.clippedSamples(),
                             mixer.outputLatencyMs());
                const PS2AudioMixer::OutputTiming out = ps2AudioMixer().takeOutputTiming();
                std::fprintf(stderr,
                             "[audio-out] callback gap<=%.2fms mix<=%.3fms frames=%u-%u deficit=[%.2f, %.2f]ms "
                             "cmds<=%u pending<=%u segments<=%u\n",
                             out.maxGapMs, out.maxMixMs, out.minFrames, out.maxFrames, out.deficitMinMs,
                             out.deficitMaxMs, out.maxApplied, out.maxPending, out.maxSegments);
                if (mixer.effectsEnabled())
                    std::fprintf(stderr,
                                 "[audio-out] peaks: core0 dry %.0f wet %.0f | core1 dry %.0f wet %.0f | core0 out %.0f "
                                 "fx0 %.0f fx1 %.0f softfx %.0f | final %.0f\n",
                                 out.stagePeak[0], out.stagePeak[1], out.stagePeak[2], out.stagePeak[3], out.stagePeak[4],
                                 out.stagePeak[5], out.stagePeak[6], out.stagePeak[8], out.stagePeak[7]);
                const HarmonixSynth::Stats synth = ps2HarmonixSynth().stats();
                std::fprintf(stderr,
                             "[synth] banks=%u cmds=%llu midi=%llu on=%llu off=%llu voices=%llu "
                             "dropped=%llu offUnmatched=%llu spared=%llu upload=%lluKB decoded=%llu/%llufr maxDelay=%ums\n",
                             synth.banksActive, (unsigned long long)synth.commands,
                             (unsigned long long)synth.midiEvents, (unsigned long long)synth.notesOn,
                             (unsigned long long)synth.notesOff, (unsigned long long)synth.voicesStarted,
                             (unsigned long long)synth.notesDropped, (unsigned long long)synth.notesOffUnmatched,
                             (unsigned long long)synth.notesSpared,
                             (unsigned long long)(synth.uploadBytes / 1024u),
                             (unsigned long long)synth.samplesDecoded,
                             (unsigned long long)synth.decodedFrames, synth.maxDelayMs);
                static const bool s_describe = []()
                {
                    const char *value = std::getenv("PS2X_SYNTH_BANKS");
                    return value != nullptr && *value != 0 && *value != '0';
                }();
                if (s_describe)
                    std::fputs(ps2HarmonixSynth().describeBanks().c_str(), stderr);
                s_lastFrames = frames;
                s_lastAt = now;
            }
        }
        std::fprintf(stderr,
                     "[gfx] flips=%llu chains=%llu gif=%llu/%lluqw msk=%llu/%llu held=%llu flushed=%llu spr0=%llu/%lluB vif1=%llu/%lluB unpack=%llu/%lluB mscal=%llu mscnt=%llu mpg=%llu directQw=%llu vifUnk=%llu | vu runs=%llu capped=%llu early=%llu | xgkick s=%llu d=%llu drop=%llu ovf=%llu %lluB | clip=%llu/%llu kick=%llu/%llu | P1 %llu/%lluB P2 %llu/%lluB P3 %llu/%lluB | prims=%llu px=%llu/%llu texel=%llu vuinstr=%llu vucyc=%llu\n",
                     (unsigned long long)c.flips,
                     (unsigned long long)c.vif1ChainStarts,
                     (unsigned long long)c.gifStarts, (unsigned long long)c.gifQwc,
                     (unsigned long long)c.mskpath3On, (unsigned long long)c.mskpath3Off,
                     (unsigned long long)c.path3Held, (unsigned long long)c.path3Flushed,
                     (unsigned long long)c.spr0Fills, (unsigned long long)c.spr0Bytes,
                     (unsigned long long)c.vif1Calls, (unsigned long long)c.vif1Bytes,
                     (unsigned long long)c.vif1Unpacks, (unsigned long long)c.vif1UnpackBytes,
                     (unsigned long long)c.vif1Mscal, (unsigned long long)c.vif1Mscnt,
                     (unsigned long long)c.vif1Mpg, (unsigned long long)c.vif1DirectQw,
                     (unsigned long long)c.vif1Unknown,
                     (unsigned long long)c.vuRuns, (unsigned long long)c.vuCycleCapped,
                     (unsigned long long)c.vuStoppedEarly,
                     (unsigned long long)c.xgkickStart, (unsigned long long)c.xgkickDone,
                     (unsigned long long)c.xgkickRestartDrop, (unsigned long long)c.xgkickOverflow,
                     (unsigned long long)c.xgkickBytes,
                     (unsigned long long)c.clipOutside, (unsigned long long)c.clipTotal,
                     (unsigned long long)c.kickTagsZero, (unsigned long long)c.kickTagsNonZero,
                     (unsigned long long)c.pathPackets[1], (unsigned long long)c.pathBytes[1],
                     (unsigned long long)c.pathPackets[2], (unsigned long long)c.pathBytes[2],
                     (unsigned long long)c.pathPackets[3], (unsigned long long)c.pathBytes[3],
                     (unsigned long long)c.primsDrawn,
                     (unsigned long long)c.pixelsWritten, (unsigned long long)c.pixelsTried,
                     (unsigned long long)c.texelsSampled,
                     (unsigned long long)c.vuInstructions, (unsigned long long)c.vuCycles);
    }
}

void PS2Memory::write32(uint32_t address, uint32_t value)
{
    if (g_vif1AsyncStats) // TEMP diag
        vif1StatAddress(m_vif1Pending.load(std::memory_order_acquire) != 0u, vif1ObservedAddress(address), address);
    vif1SyncForAddress(address); // the VIF1 worker's effects, if any are pending (session 16)
    if (address & 3)
    {
        throw std::runtime_error("Unaligned 32-bit write at address: 0x" + std::to_string(address));
    }

    // EE hardware registers straight away, as in read32.
    if (address - PS2_IO_BASE < PS2_IO_SIZE)
    {
        writeIORegister(address, value);
        return;
    }

    if (isGsPrivReg(address))
    {
        uint32_t off = address & 7;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            // CSR: bits 0..1 of the low dword are write-one-to-clear status bits.
            // Done as a single atomic RMW -- see writeCsrHalf's comment.
            writeCsrHalf(gs_regs.csr, off, value);
        }
        else if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            uint64_t mask = 0xFFFFFFFFULL << (off * 8);
            uint64_t newVal = (*reg & ~mask) | ((uint64_t)value << (off * 8));
            *reg = newVal;
            if (regOff == 0x70u || regOff == 0x90u)
                dispfbWritten();
        }
        return;
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        storeScalar<uint32_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, value, "write32 scratchpad", address);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        // Check if this might be code modification
        markModified(address, 4);

        storeScalar<uint32_t>(m_rdram, physAddr, PS2_RAM_SIZE, value, "write32 rdram", address);
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint32_t), vuOffset, vuLimit))
        {
            storeScalar<uint32_t>(vuMem, vuOffset, vuLimit, value, "write32 vu", address);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        writeIORegister(physAddr, value);
    }
}

void PS2Memory::write64(uint32_t address, uint64_t value)
{
    vif1SyncForAddress(address); // the VIF1 worker's effects, if any are pending (session 16)
    if (address & 7)
    {
        throw std::runtime_error("Unaligned 64-bit write at address: 0x" + std::to_string(address));
    }

    if (isGsPrivReg(address))
    {
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            // CSR: bits 0..1 are write-one-to-clear status bits. Done as a single
            // atomic RMW -- see writeCsrFull's comment.
            writeCsrFull(gs_regs.csr, value);
        }
        else if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            *reg = value;
            if (regOff == 0x70u || regOff == 0x90u)
                dispfbWritten();
        }
        return;
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        storeScalar<uint64_t>(m_scratchpad, physAddr, PS2_SCRATCHPAD_SIZE, value, "write64 scratchpad", address);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        markModified(address, 8);
        storeScalar<uint64_t>(m_rdram, physAddr, PS2_RAM_SIZE, value, "write64 rdram", address);
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(uint64_t), vuOffset, vuLimit))
        {
            storeScalar<uint64_t>(vuMem, vuOffset, vuLimit, value, "write64 vu", address);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (isIoRegister(physAddr))
    {
        write32(address, (uint32_t)value);
        write32(address + 4, (uint32_t)(value >> 32));
    }
}

void PS2Memory::write128(uint32_t address, __m128i value)
{
    if (g_vif1AsyncStats) // TEMP diag
        vif1StatAddress(m_vif1Pending.load(std::memory_order_acquire) != 0u, vif1ObservedAddress(address), address);
    vif1SyncForAddress(address); // the VIF1 worker's effects, if any are pending (session 16)
    if (address & 15)
    {
        throw std::runtime_error("Unaligned 128-bit write at address: 0x" + std::to_string(address));
    }

    const bool scratch = isScratchpad(address);
    uint32_t physAddr = translateAddress(address);

    if (scratch)
    {
        inRange(physAddr, sizeof(__m128i), PS2_SCRATCHPAD_SIZE, "write128 scratchpad", address);
        _mm_storeu_si128(reinterpret_cast<__m128i *>(&m_scratchpad[physAddr]), value);
    }
    else if (physAddr < PS2_RAM_SIZE)
    {
        markModified(address, 16);
        inRange(physAddr, sizeof(__m128i), PS2_RAM_SIZE, "write128 rdram", address);
        _mm_storeu_si128(reinterpret_cast<__m128i *>(&m_rdram[physAddr]), value);
    }
    else
    {
        uint32_t vuOffset = 0;
        uint32_t vuLimit = 0;
        if (uint8_t *vuMem = mapVuMemory(physAddr, sizeof(__m128i), vuOffset, vuLimit))
        {
            inRange(vuOffset, sizeof(__m128i), vuLimit, "write128 vu", address);
            _mm_storeu_si128(reinterpret_cast<__m128i *>(vuMem + vuOffset), value);
            if (vuMem == m_vu0Code)
                markVU0CodeModified();
            else if (vuMem == m_vu1Code)
                markVU1CodeModified();
            return;
        }
    }
    if (physAddr == 0x10007010u && ipuEmulated())
    {
        alignas(16) uint8_t qword[16];
        _mm_store_si128(reinterpret_cast<__m128i *>(qword), value);
        PS2_IPU().writeInFifo(qword);
        return;
    }
    if (isIoRegister(physAddr))
    {
        // Non-RAM 128-bit stores are modeled as two 64-bit stores.
        uint64_t lo = _mm_extract_epi64(value, 0);
        uint64_t hi = _mm_extract_epi64(value, 1);

        write64(address, lo);
        write64(address + 8, hi);
    }
}


bool PS2Memory::writeIORegister(uint32_t address, uint32_t value)
{
    vif1SyncForAddress(address); // host stubs call this directly, bypassing write32 (session 16)
    size_t timerIndex = 0u;
    uint32_t timerOffset = 0u;
    if (decodeEeTimerRegister(address, timerIndex, timerOffset))
    {
        flushEeTimersForAccess();
        EeTimer &timer = m_eeTimers[timerIndex];
        switch (timerOffset)
        {
        case kEeTimerCountOffset:
            timer.count = value & 0xFFFFu;
            timer.clockRemainder = 0u;
            if (g_videoTimers[timerIndex].active)
            {
                g_videoTimers[timerIndex].count = timer.count;
                g_videoTimers[timerIndex].lines = ps2VideoTimelineLines(steadyNowNs());
            }
            break;
        case kEeTimerModeOffset:
        {
            const uint32_t previousMode = timer.mode;
            const uint32_t status = (previousMode & kEeTimerModeStatusMask) &~(value & kEeTimerModeStatusMask);
            VideoTimerBase &video = g_videoTimers[timerIndex];
            if (video.active)
                timer.count = videoTimerCount(timerIndex); // leave the timeline where it stands
            timer.mode = (value & kEeTimerModeConfigMask) | status;
            if (((previousMode ^ timer.mode) & (kEeTimerModeClksMask | kEeTimerModeCue)) != 0u)
            {
                timer.clockRemainder = 0u;
            }
            video.active = timerOnVideoTimeline(timer.mode);
            if (video.active)
            {
                video.count = timer.count;
                video.lines = ps2VideoTimelineLines(steadyNowNs());
            }
            break;
        }
        case kEeTimerCompareOffset:
            timer.compare = value & 0xFFFFu;
            break;
        case kEeTimerHoldOffset:
            timer.hold = value & 0xFFFFu;
            break;
        default:
            return false;
        }
        m_eeTimerQuietCycles = m_eeTimerLateMask != 0u ? 0u : eeTimerCyclesToNextInterrupt();
        return true;
    }

    if (isGsPrivReg(address))
    {
        // NB: unreachable from write8/16/32/64 today since those all funnel IO
        // register writes through addresses in PS2_IO_BASE's range, which is
        // disjoint from PS2_GS_PRIV_REG_BASE; kept correct for direct callers.
        m_ioRegisters[address] = value;
        const uint32_t off = address & 7u;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            writeCsrHalf(gs_regs.csr, off, value);
        }
        else if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            const uint64_t mask = 0xFFFFFFFFull << (off * 8u);
            *reg = (*reg & ~mask) | (static_cast<uint64_t>(value) << (off * 8u));
        }
        m_gsWriteCount.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    if (address >= 0x10002000 && address <= 0x10002030)
    {
        if (ipuEmulated())
        {
            PS2_IPU().writeRegister(address, value);
            return true;
        }
        if (address == 0x10002010)
        {
            m_ioRegisters[address] = value & ~(1u << 31);
            if (value & (1u << 30))
            {
                m_ioRegisters[0x10002000] = 0;
                m_ioRegisters[0x10002020] = 0;
                m_ioRegisters[0x10002030] = 0;
            }
        }
        else
        {
            m_ioRegisters[address] = value;
        }
        return true;
    }

    if (address == 0x1000E010u)
    {
        const uint32_t current = m_ioRegisters.count(address) ? m_ioRegisters[address] : 0u;
        uint32_t status = current & 0x3FFu;
        uint32_t mask = (current >> 16) & 0x3FFu;

        // D_STAT low bits are W1C status, high bits [16..25] toggle masks on write-one.
        status &= ~(value & 0x3FFu);
        mask ^= ((value >> 16) & 0x3FFu);

        uint32_t next = (current & ~((0x3FFu) | (0x3FFu << 16) | (1u << 31)));
        next |= status | (mask << 16);
        if ((status & mask) != 0u)
            next |= (1u << 31);
        m_ioRegisters[address] = next;
        return true;
    }

    m_ioRegisters[address] = value;

    if (address >= 0x10003C00u && address < 0x10003E00u)
    {
        m_vifWriteCount.fetch_add(1, std::memory_order_relaxed);

        switch (address)
        {
        case 0x10003C10u:     // VIF1_FBRST
            if (value & 0x1u) // RST
            {
                std::memset(&vif1_regs, 0, sizeof(vif1_regs));
                m_vif1PendingPath2ImageQwc = 0u;
                m_vif1PendingPath2DirectHl = false;
            }
            if (value & 0x8u) // STC
            {
                vif1_regs.stat &= ~((1u << 8) | (1u << 9) | (1u << 10) | (1u << 11) | (1u << 12) | (1u << 13));
            }
            break;
        case 0x10003C30u:
            vif1_regs.mark = value & 0xFFFFu;
            vif1_regs.stat &= ~(1u << 6); // clear MRK flag on CPU write
            break;
        case 0x10003C40u:
            vif1_regs.cycle = value & 0xFFFFu;
            break;
        case 0x10003C50u:
            vif1_regs.mode = value & 0x3u;
            break;
        case 0x10003C60u:
            vif1_regs.num = value & 0xFFu;
            break;
        case 0x10003C70u:
            vif1_regs.mask = value;
            break;
        case 0x10003C80u:
            vif1_regs.code = value;
            break;
        case 0x10003C90u:
            vif1_regs.itops = value & 0x3FFu;
            break;
        case 0x10003CA0u:
            vif1_regs.base = value & 0x3FFu;
            break;
        case 0x10003CB0u:
            vif1_regs.ofst = value & 0x3FFu;
            break;
        case 0x10003CC0u:
            vif1_regs.tops = value & 0x3FFu;
            break;
        case 0x10003CD0u:
            vif1_regs.itop = value & 0x3FFu;
            break;
        case 0x10003CE0u:
            vif1_regs.top = value & 0x3FFu;
            break;
        default:
            break;
        }

        return true;
    }

    if (address >= 0x10003800u && address < 0x10003A00u)
    {
        m_vifWriteCount.fetch_add(1, std::memory_order_relaxed);
        return true;
    }

    if (address == 0x10009030u) // TEMP diag: VIF1 TADR = one front-end frame
    {
        ++ps2xgfx::g_census.flips;
        ps2xgfx::gifDumpFlip();
    }

    if (address >= 0x10008000 && address < 0x1000F000)
    {
        if ((address == kDmacIpuFromChannel || address == kDmacIpuToChannel) && (value & 0x100) == 0u && ipuEmulated())
        {
            m_ioRegisters[address] = value;
            if (address == kDmacIpuFromChannel)
                PS2_IPU().fromChannelControl(value);
            else
                PS2_IPU().toChannelControl(value);
            return true;
        }
        if ((address & 0xFF) == 0x00 && (value & 0x100))
        {
            const auto dctrlIt = m_ioRegisters.find(0x1000E000u);
            const bool dmacEnabled = (dctrlIt == m_ioRegisters.end()) || ((dctrlIt->second & 0x1u) != 0u);
            if (!dmacEnabled)
            {
                return true;
            }

            const uint32_t channelBase = address & 0xFFFFFF00;
            const uint32_t madr = m_ioRegisters[channelBase + 0x10];
            const uint32_t qwc = m_ioRegisters[channelBase + 0x20];
            if (channelBase == 0x10009000u)
                ++ps2xgfx::g_census.vif1ChainStarts; // TEMP diag
            if (channelBase == 0x1000A000u)
            {
                ++ps2xgfx::g_census.gifStarts;
                ps2xgfx::g_census.gifQwc += qwc;
            }
            m_dmaStartCount.fetch_add(1, std::memory_order_relaxed);
            if (channelBase == kDmacSpr0Channel)
            {
                transferScratchpadToMemory(value);
                return true;
            }
            if (channelBase == kDmacSpr1Channel)
            {
                // SPR1 (toSPR) copies main memory into the scratchpad. Amplitude builds part of a
                // display list with stores and pulls prebuilt blocks in with this channel, then
                // advances its write pointer past them, so skipping the transfer leaves stale data
                // in the middle of the DMA chain it hands to VIF1.
                const uint32_t mode = (value >> 2) & 0x3u;
                uint32_t sadr = m_ioRegisters[kDmacSpr1Channel + 0x80u];
                if (mode != 0u)
                {
                    static bool s_reported = false;
                    if (!s_reported)
                    {
                        s_reported = true;
                        std::cerr << "[dmac] SPR1 mode " << mode << " transfers are not implemented; completing without copying" << std::endl;
                    }
                }
                else if (m_rdram && m_scratchpad)
                {
                    for (uint32_t i = 0; i < qwc; ++i)
                    {
                        const uint32_t src = (madr & PS2_RAM_MASK) + i * 16u;
                        const uint32_t dst = (sadr + i * 16u) & (PS2_SCRATCHPAD_SIZE - 1u);
                        if (src + 16u > PS2_RAM_SIZE || dst + 16u > PS2_SCRATCHPAD_SIZE)
                            break;
                        std::memcpy(m_scratchpad + dst, m_rdram + src, 16u);
                    }
                    m_ioRegisters[kDmacSpr1Channel + 0x10u] = madr + qwc * 16u;
                    m_ioRegisters[kDmacSpr1Channel + 0x80u] = (sadr + qwc * 16u) & (PS2_SCRATCHPAD_SIZE - 1u);
                    m_ioRegisters[kDmacSpr1Channel + 0x20u] = 0u;
                }

                m_ioRegisters[kDmacSpr1Channel] = value & ~0x100u;
                uint32_t dstat = m_ioRegisters[kDmacStat] | (1u << 9);
                if (((dstat & 0x3FFu) & ((dstat >> 16) & 0x3FFu)) != 0u)
                    dstat |= (1u << 31);
                m_ioRegisters[kDmacStat] = dstat;
                queueCompletedDmacCause(9u);
                return true;
            }
            if ((channelBase == kDmacIpuFromChannel || channelBase == kDmacIpuToChannel) && ipuEmulated())
            {
                m_ioRegisters[channelBase] = value;
                if (channelBase == kDmacIpuFromChannel)
                    PS2_IPU().fromChannelControl(value);
                else
                    PS2_IPU().toChannelControl(value);
                return true;
            }
            if (channelBase == kDmacIpuFromChannel || channelBase == kDmacIpuToChannel)
            {
                // The IPU (MPEG macroblock decoder) is not emulated. Finish its DMA transfers at once
                // so games that decode through it keep running; IPU_FROM output is left blank.
                // Amplitude's front-end movie textures wait on the IPU_FROM completion interrupt.
                static std::atomic<bool> s_ipuReported{false};
                if (!s_ipuReported.exchange(true))
                {
                    std::cerr << "[dmac] IPU is not emulated; completing IPU DMA transfers without decoding" << std::endl;
                }
                const uint32_t channel = (channelBase == kDmacIpuFromChannel) ? 3u : 4u;
                const uint64_t bytes = static_cast<uint64_t>(qwc) * 16u;
                if (channelBase == kDmacIpuFromChannel && m_rdram && !isScratchpad(madr))
                {
                    const uint32_t phys = madr & PS2_RAM_MASK;
                    if (static_cast<uint64_t>(phys) + bytes <= PS2_RAM_SIZE)
                        std::memset(m_rdram + phys, 0, static_cast<size_t>(bytes));
                }
                m_ioRegisters[channelBase + 0x10u] = madr + static_cast<uint32_t>(bytes);
                m_ioRegisters[channelBase + 0x20u] = 0u;
                m_ioRegisters[channelBase] = value & ~0x100u;
                uint32_t dstat = m_ioRegisters[kDmacStat] | (1u << channel);
                if (((dstat & 0x3FFu) & ((dstat >> 16) & 0x3FFu)) != 0u)
                    dstat |= (1u << 31);
                m_ioRegisters[kDmacStat] = dstat;
                queueCompletedDmacCause(channel);
                return true;
            }

            if ((channelBase == 0x1000A000u || channelBase == 0x10009000u || channelBase == 0x10008000u) &&
                (m_gsVRAM || channelBase == 0x10008000u))
            {
                auto enqueueTransfer = [&](uint32_t srcAddr, uint32_t qwCount)
                {
                    if (qwCount == 0)
                        return;
                    const bool scratch = isScratchpad(srcAddr);
                    PendingTransfer pt;
                    pt.fromScratchpad = scratch;
                    pt.srcAddr = srcAddr;
                    pt.qwc = qwCount;
                    if (channelBase == 0x1000A000u)
                        m_pendingGifTransfers.push_back(pt);
                    else if (channelBase == 0x10009000u)
                        m_pendingVif1Transfers.push_back(pt);
                    else if (channelBase == 0x10008000u)
                        m_pendingVif0Transfers.push_back(pt);
                };

                uint32_t chcr = value;
                uint32_t mode = (chcr >> 2) & 0x3;

                if (mode == 0 && qwc > 0)
                {
                    enqueueTransfer(madr, qwc);
                }
                else if (mode == 1)
                {
                    uint32_t tagAddr = m_ioRegisters[channelBase + 0x30];
                    uint32_t asr0 = m_ioRegisters[channelBase + 0x40];
                    uint32_t asr1 = m_ioRegisters[channelBase + 0x50];
                    uint32_t asp = (chcr >> 4) & 0x3u;
                    const bool tieEnabled = (chcr & (1u << 7)) != 0u;
                    const int kMaxChainTags = 4096;
                    std::vector<uint8_t> chainBuf = acquireJobBuffer();
                    std::vector<ps2xgfx::ChainSegmentRecord> chainSegs; // TEMP diag (session 15)

                    // Memory FIFO: this channel drains the ring SPR0 fills, so tag and data addresses wrap
                    // inside it and the walk waits once it catches up with SPR0's write pointer.
                    const uint32_t mfd = (dctrlIt == m_ioRegisters.end()) ? 0u : ((dctrlIt->second >> 2) & 0x3u);
                    const uint32_t ringBase = m_ioRegisters[kDmacRingBufferOffset];
                    const uint32_t ringMask = m_ioRegisters[kDmacRingBufferSize];
                    const bool drainsRing = ringMask != 0u &&
                                            ((mfd == kDmacMfdVif1 && channelBase == 0x10009000u) ||
                                             (mfd == kDmacMfdGif && channelBase == 0x1000A000u)) &&
                                            (tagAddr & ~ringMask) == ringBase;
                    const uint32_t ringWritePtr = m_ioRegisters[kDmacSpr0Channel + 0x10u];
                    auto inRing = [&](uint32_t addr)
                    {
                        return drainsRing && addr >= ringBase && addr - ringBase < 2u * (ringMask + 16u);
                    };
                    auto wrapRing = [&](uint32_t addr)
                    {
                        return inRing(addr) ? ringBase + ((addr - ringBase) & ringMask) : addr;
                    };
                    bool drainWaiting = false;

                    // `ringData`: the bytes follow their tag in the ring (CNT/NEXT/CALL/RET/END) and
                    // wrap with it. A REF-class tag's address is absolute memory and never wraps.
                    auto appendData = [&](uint32_t srcAddr, uint32_t qwCount, bool ringData = true)
                    {
                        if (ps2xgfx::chainSegmentsEnabled()) // TEMP diag (session 15)
                            chainSegs.push_back({static_cast<unsigned int>(chainBuf.size()), srcAddr, qwCount * 16u});
                        { // TEMP diag: where does a VU1 batch header live?
                            uint32_t probe = 0u;
                            if (!isScratchpad(srcAddr))
                            {
                                const uint32_t phys = srcAddr & PS2_RAM_MASK;
                                if (phys + qwCount * 16u <= PS2_RAM_SIZE)
                                    if (ps2xgfx::g_findHeader) ps2xgfx::headerScan(m_rdram + phys, qwCount * 16u, phys, "chain", m_rdram);
                            }
                            (void)probe;
                        }
                        if (ringData && inRing(srcAddr))
                        {
                            // Contiguous up to the ring's end, then again from its base.
                            const uint32_t ringSize = ringMask + 16u;
                            uint32_t offset = (srcAddr - ringBase) & ringMask;
                            uint64_t remaining = static_cast<uint64_t>(qwCount) * 16u;
                            while (remaining > 0u)
                            {
                                const uint32_t phys = ringBase + offset;
                                uint32_t chunk = static_cast<uint32_t>(std::min<uint64_t>(remaining, ringSize - offset));
                                if (phys >= PS2_RAM_SIZE)
                                    break;
                                const uint32_t inRam = (PS2_RAM_SIZE - phys) & ~15u;
                                const bool clipped = chunk > inRam;
                                if (clipped)
                                    chunk = inRam;
                                chainBuf.insert(chainBuf.end(), m_rdram + phys, m_rdram + phys + chunk);
                                if (clipped)
                                    break;
                                remaining -= chunk;
                                offset = 0u;
                            }
                            return;
                        }

                        const uint64_t bytes64 = static_cast<uint64_t>(qwCount) * 16ull;
                        uint32_t bytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
                        const bool scratch = isScratchpad(srcAddr);
                        uint32_t src = 0;
                        src = translateAddress(srcAddr);
                        const uint8_t *base2;
                        uint32_t maxSz2;
                        if (scratch)
                        {
                            base2 = m_scratchpad;
                            maxSz2 = PS2_SCRATCHPAD_SIZE;
                        }
                        else
                        {
                            base2 = m_rdram;
                            maxSz2 = PS2_RAM_SIZE;
                        }

                        while (bytes > 0)
                        {
                            if (src >= maxSz2)
                                src = 0;
                            uint32_t chunk = bytes;
                            if (src + chunk > maxSz2)
                                chunk = maxSz2 - src;
                            if (chunk == 0)
                                break;
                            chainBuf.insert(chainBuf.end(), base2 + src, base2 + src + chunk);
                            bytes -= chunk;
                            src += chunk;
                        }
                    };

                    auto appendCompactVif1TagData = [&](uint32_t localTagAddr, uint32_t qwCount)
                    {
                        uint32_t tagPhys = 0u;
                        const bool tagScratch = isScratchpad(localTagAddr);
                        tagPhys = translateAddress(localTagAddr);

                        const uint8_t *localBase = tagScratch ? m_scratchpad : m_rdram;
                        const uint32_t localMax = tagScratch ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
                        if (tagPhys + 16u > localMax)
                            return;

                        // VIF packet helpers embed 8 bytes of VIF stream in the DMAtag's upper half.
                        if (ps2xgfx::chainSegmentsEnabled()) // TEMP diag (session 15)
                            chainSegs.push_back({static_cast<unsigned int>(chainBuf.size()), localTagAddr + 8u, 8u});
                        chainBuf.insert(chainBuf.end(), localBase + tagPhys + 8u, localBase + tagPhys + 16u);
                        appendData(localTagAddr + 16u, qwCount);
                    };

                    int tagsProcessed = 0;
                    bool chainEnded = false;
                    uint32_t lastTagUpper = (chcr >> 16) & 0xFFFFu;

                    while (tagsProcessed < kMaxChainTags)
                    {
                        // Bytes SPR0 has written but VIF1 has not consumed yet. Stopping only on an
                        // exact match with the write pointer lets a tag whose payload runs past it
                        // carry the walk into ring bytes that hold the previous lap's data.
                        uint32_t ringAvailable = 0u;
                        if (drainsRing)
                        {
                            ringAvailable = (ringWritePtr - tagAddr) & ringMask;
                            if (ringAvailable == 0u)
                            {
                                drainWaiting = true;
                                break;
                            }
                        }
                        const uint32_t currentTagAddr = tagAddr;
                        const bool tagInSPR = isScratchpad(tagAddr);
                        uint32_t physTag = 0;
                        try
                        {
                            physTag = translateAddress(tagAddr);
                        }
                        catch (...)
                        {
                            break;
                        }
                        const uint8_t *tagBase;
                        uint32_t tagMax;
                        if (tagInSPR)
                        {
                            tagBase = m_scratchpad;
                            tagMax = PS2_SCRATCHPAD_SIZE;
                        }
                        else
                        {
                            tagBase = m_rdram;
                            tagMax = PS2_RAM_SIZE;
                        }
                        if (physTag + 16 > tagMax)
                            break;

                        const uint8_t *tp = tagBase + physTag;
                        uint64_t tag = loadScalar<uint64_t>(tp, 0, 16, "dma chain tag", tagAddr);
                        uint16_t tagQwc = static_cast<uint16_t>(tag & 0xFFFF);
                        uint32_t id = static_cast<uint32_t>((tag >> 28) & 0x7);
                        const bool irq = ((tag >> 31) & 0x1ull) != 0ull;
                        uint32_t addr = static_cast<uint32_t>((tag >> 32) & 0x7FFFFFFF);
                        lastTagUpper = static_cast<uint32_t>((tag >> 16) & 0xFFFFu);
                        ++tagsProcessed;

                        uint32_t dataAddr = 0;
                        bool hasPayload = (tagQwc > 0);
                        bool endChain = false;

                        switch (id)
                        {
                        case 0:
                            dataAddr = addr;
                            tagAddr = tagAddr + 16;
                            endChain = true;
                            break;
                        case 1:
                            dataAddr = tagAddr + 16;
                            tagAddr = dataAddr + static_cast<uint32_t>(tagQwc) * 16u;
                            break;
                        case 2:
                            dataAddr = tagAddr + 16;
                            tagAddr = addr;
                            break;
                        case 3:
                        case 4:
                            dataAddr = addr;
                            tagAddr = tagAddr + 16;
                            break;
                        case 5:
                            dataAddr = tagAddr + 16;
                            {
                                const uint32_t retAddr = dataAddr + static_cast<uint32_t>(tagQwc) * 16u;
                                if (asp == 0u)
                                {
                                    asr0 = retAddr;
                                    asp = 1u;
                                }
                                else if (asp == 1u)
                                {
                                    asr1 = retAddr;
                                    asp = 2u;
                                }
                            }
                            tagAddr = addr;
                            break;
                        case 6:
                            dataAddr = tagAddr + 16;
                            if (asp == 2u)
                            {
                                tagAddr = asr1;
                                asp = 1u;
                            }
                            else if (asp == 1u)
                            {
                                tagAddr = asr0;
                                asp = 0u;
                            }
                            else
                            {
                                endChain = true;
                            }
                            break;
                        case 7:
                            dataAddr = tagAddr + 16;
                            if (drainsRing)
                                tagAddr = dataAddr + static_cast<uint32_t>(tagQwc) * 16u; // the ring keeps going past END
                            endChain = true;
                            break;
                        default:
                            hasPayload = false;
                            endChain = true;
                            break;
                        }
                        tagAddr = wrapRing(tagAddr);

                        // The upper 64 bits of a DMAtag carry two VIF codes, but the channel only
                        // transfers them when CHCR.TTE is set. Feeding them to VIF with TTE clear
                        // inserts 8 bytes of tag fields into the command stream and desynchronises
                        // everything after it.
                        const bool tagTransferEnable = (chcr & 0x40u) != 0u;
                        const bool compactVifLocalTag =
                            tagTransferEnable &&
                            (channelBase == 0x10009000u || channelBase == 0x10008000u) &&
                            (id == 1u || id == 2u || id == 5u || id == 6u || id == 7u);
                        // Session 26: data that FOLLOWS its tag is ring data and wraps with it (the
                        // tag may sit near the ring's end, hence inRing()'s two ring lengths). A REF
                        // / REFE / REFS (ids 3, 0, 4) address is absolute: it wraps only if it starts
                        // INSIDE the ring (PCSX2's rule), and never waits for SPR0. Before, any REF
                        // within two ring lengths was wrapped: a texture right after the ring was
                        // read from ring bytes and the walk waited for ring space it did not need.
                        // Hidden while the ring sat at 0x680000 with no DMA source above it; one
                        // song more in the database moved it to 0xA80000, with a bitmap at 0xB00010
                        // (VU1 ran garbage, the EE hung in its graphics-idle wait at 0x30EB68).
                        const bool dataFollowsTag = id == 1u || id == 2u || id == 5u || id == 6u || id == 7u;
                        const bool ringData = dataFollowsTag || (drainsRing && (dataAddr & ~ringMask) == ringBase);
                        if (drainsRing && hasPayload && dataFollowsTag && inRing(dataAddr))
                        {
                            const uint64_t needed = 16ull + static_cast<uint64_t>(tagQwc) * 16ull;
                            if (needed > ringAvailable)
                            {
                                // The rest of this packet has not been written yet: leave TADR on the
                                // tag and continue once SPR0 fills the ring further.
                                tagAddr = currentTagAddr;
                                drainWaiting = true;
                                break;
                            }
                        }

                        if (compactVifLocalTag)
                            appendCompactVif1TagData(currentTagAddr, 0u);

                        if (hasPayload)
                        {
                            if (compactVifLocalTag)
                                appendData(currentTagAddr + 16u, tagQwc);
                            else
                                appendData(dataAddr, tagQwc, ringData);
                        }
                        if (irq && tieEnabled)
                            endChain = true;
                        if (endChain)
                        {
                            chainEnded = true;
                            break;
                        }
                    }
                    if (drainsRing)
                        m_mfifoDrainWaiting = drainWaiting || !chainEnded;

                    m_ioRegisters[channelBase + 0x30] = tagAddr;
                    m_ioRegisters[channelBase + 0x40] = asr0;
                    m_ioRegisters[channelBase + 0x50] = asr1;
                    chcr = (chcr & ~(0x3u << 4)) | ((asp & 0x3u) << 4);
                    chcr = (chcr & 0x0000FFFFu) | (lastTagUpper << 16);
                    m_ioRegisters[channelBase + 0x00] = chcr;

                    if (!chainBuf.empty())
                    {
                        PendingTransfer pt;
                        pt.fromScratchpad = false;
                        pt.srcAddr = 0;
                        pt.qwc = 0;
                        pt.chainData = std::move(chainBuf);
                        pt.completesChannel = !(drainsRing && m_mfifoDrainWaiting);
                        if (channelBase == 0x1000A000)
                        {
                            m_pendingGifTransfers.push_back(std::move(pt));
                        }
                        else if (channelBase == 0x10009000u)
                        {
                            if (ps2xgfx::chainSegmentsEnabled()) // TEMP diag (session 15)
                                ps2xgfx::commitChainSegments(pt.chainData.data(), std::move(chainSegs));
                            m_pendingVif1Transfers.push_back(std::move(pt));
                        }
                        else if (channelBase == 0x10008000u)
                        {
                            m_pendingVif0Transfers.push_back(std::move(pt));
                        }
                    }
                    else
                    {
                        releaseJobBuffer(std::move(chainBuf));
                    }
                    // else if (channelBase == 0x10009000u)
                    // {

                    // }
                }
                else if (qwc > 0)
                {
                    enqueueTransfer(madr, qwc);
                }

                const bool autoProcessTransfers =
                    (channelBase == 0x1000A000u) ? (m_gifPacketCallback || m_gifArbiter != nullptr) : true;
                if (autoProcessTransfers)
                {
                    processPendingTransfers();
                }
            }
        }
        return true;
    }

    if (address >= 0x10000000 && address < 0x10010000)
    {
        if (address >= 0x10000200 && address < 0x10000300)
        {
            return true;
        }
        if (address >= 0x10000000 && address < 0x10000100)
        {
            return true;
        }
    }

    return false;
}

namespace
{
    // TEMP diag (session 16): PS2X_OVERLAP_STATS=1 sizes "VIF1/VU1/GIF alongside the EE" before
    // building it. Each processPendingTransfers call that carries VIF1 work is a kick; its
    // duration is work a worker thread could take, and the EE's own time until the NEXT kick is
    // the most it could overlap with (any earlier observation of DMA/VIF/GS state would cut it
    // shorter - the IO-read histogram is there to show whether the EE polls in between).
    const bool g_overlapStats = []()
    {
        const char *value = std::getenv("PS2X_OVERLAP_STATS");
        return value != nullptr && *value != 0 && *value != '0';
    }();
    struct OverlapStats
    {
        std::chrono::steady_clock::time_point windowStart = std::chrono::steady_clock::now();
        std::chrono::steady_clock::time_point lastEnd{};
        double lastProcMs = 0.0;
        bool havePrev = false;
        uint64_t kicks = 0;
        double procMs = 0.0;
        double gapMs = 0.0;
        double overlapMs = 0.0;
        std::unordered_map<uint32_t, uint64_t> reads;
    };
    OverlapStats g_overlap;

    void overlapReport()
    {
        const auto now = std::chrono::steady_clock::now();
        const double windowMs = std::chrono::duration<double, std::milli>(now - g_overlap.windowStart).count();
        if (windowMs < 2000.0)
            return;
        std::vector<std::pair<uint64_t, uint32_t>> top;
        for (const auto &kv : g_overlap.reads)
            top.push_back({kv.second, kv.first});
        std::sort(top.rbegin(), top.rend());
        std::fprintf(stderr, "[overlap] window %.0fms kicks=%llu proc=%.0fms gap=%.0fms overlapMax=%.0fms | reads:",
                     windowMs, (unsigned long long)g_overlap.kicks, g_overlap.procMs, g_overlap.gapMs,
                     g_overlap.overlapMs);
        for (size_t i = 0; i < top.size() && i < 10u; ++i)
            std::fprintf(stderr, " %08X=%llu", top[i].second, (unsigned long long)top[i].first);
        std::fprintf(stderr, "\n");
        g_overlap.windowStart = now;
        g_overlap.kicks = 0;
        g_overlap.procMs = g_overlap.gapMs = g_overlap.overlapMs = 0.0;
        g_overlap.reads.clear();
    }

    struct OverlapTimer
    {
        bool active;
        std::chrono::steady_clock::time_point start;
        explicit OverlapTimer(bool vif1Work)
            : active(g_overlapStats && vif1Work),
              start(active ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{})
        {
            if (!active)
                return;
            if (g_overlap.havePrev)
            {
                const double gap = std::chrono::duration<double, std::milli>(start - g_overlap.lastEnd).count();
                g_overlap.gapMs += gap;
                g_overlap.overlapMs += gap < g_overlap.lastProcMs ? gap : g_overlap.lastProcMs;
            }
        }
        ~OverlapTimer()
        {
            if (!active)
                return;
            const auto end = std::chrono::steady_clock::now();
            const double proc = std::chrono::duration<double, std::milli>(end - start).count();
            ++g_overlap.kicks;
            g_overlap.procMs += proc;
            g_overlap.lastProcMs = proc;
            g_overlap.lastEnd = end;
            g_overlap.havePrev = true;
            overlapReport();
        }
    };
}

void PS2Memory::processPendingTransfers()
{
    OverlapTimer overlapTimer(!m_pendingVif1Transfers.empty()); // TEMP diag (PS2X_OVERLAP_STATS)
    auto anyCompletes = [](const std::vector<PendingTransfer> &transfers)
    {
        return std::any_of(transfers.begin(), transfers.end(), [](const PendingTransfer &t)
                           { return t.completesChannel; });
    };
    // PATH3 goes through the same GIF arbiter and GS as the VIF1 worker's PATH1/PATH2, so the
    // worker has to be idle before any of it is submitted - that also keeps the arbiter single-
    // threaded, and MSKPATH3 state current.
    const bool anyGifWork = !m_pendingGifTransfers.empty();
    if (anyGifWork)
        vif1SyncIfPending();
    const bool hadGif = anyCompletes(m_pendingGifTransfers);
    for (size_t idx = 0; idx < m_pendingGifTransfers.size(); ++idx)
    {
        auto &p = m_pendingGifTransfers[idx];
        if (!p.chainData.empty())
        {
            m_seenGifCopy = true;
            m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
            submitGifPacket(GifPathId::Path3, p.chainData.data(), static_cast<uint32_t>(p.chainData.size()), false);
        }
        else if (p.qwc > 0)
        {
            const uint64_t bytes64 = static_cast<uint64_t>(p.qwc) * 16ull;
            uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
            uint32_t srcPhys = 0;
            try
            {
                srcPhys = translateAddress(p.srcAddr);
            }
            catch (const std::exception &)
            {
                continue;
            }
            if (p.fromScratchpad)
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft >= 16)
                {
                    if (srcPhys >= PS2_SCRATCHPAD_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_SCRATCHPAD_SIZE)
                        chunk = PS2_SCRATCHPAD_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    m_seenGifCopy = true;
                    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
                    submitGifPacket(GifPathId::Path3, m_scratchpad + srcPhys, chunk, false);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
            else
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft >= 16)
                {
                    if (srcPhys >= PS2_RAM_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_RAM_SIZE)
                        chunk = PS2_RAM_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    m_seenGifCopy = true;
                    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
                    submitGifPacket(GifPathId::Path3, m_rdram + srcPhys, chunk, false);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
        }
    }
    m_pendingGifTransfers.clear();

    const bool vif1Async = g_vif1AsyncRuntime.load(std::memory_order_relaxed) && m_vu1Data != nullptr && vif1AsyncWanted();
    // With the worker, PATH3 is handed on HERE, before any VIF1 job is queued below (session 18).
    // The worker submits into the same arbiter as soon as it has a job, so the drain that used to
    // follow the enqueue raced with it on the arbiter's queue.
    if (m_gifArbiter && vif1Async && anyGifWork)
        m_gifArbiter->drain();

    const bool hadVif0 = !m_pendingVif0Transfers.empty();
    for (auto &p : m_pendingVif0Transfers)
    {
        if (!p.chainData.empty())
        {
            processVIF0Data(p.chainData.data(), static_cast<uint32_t>(p.chainData.size()));
        }
        else if (p.qwc > 0)
        {
            uint32_t srcPhys = 0;
            const uint64_t bytes64 = static_cast<uint64_t>(p.qwc) * 16ull;
            uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
            try
            {
                srcPhys = translateAddress(p.srcAddr);
            }
            catch (const std::exception &)
            {
                continue;
            }
            if (p.fromScratchpad)
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_SCRATCHPAD_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_SCRATCHPAD_SIZE)
                        chunk = PS2_SCRATCHPAD_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF0Data(m_scratchpad + srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
            else
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_RAM_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_RAM_SIZE)
                        chunk = PS2_RAM_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF0Data(srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
        }
    }
    m_pendingVif0Transfers.clear();

    const bool hadVif1 = anyCompletes(m_pendingVif1Transfers);
    for (auto &p : m_pendingVif1Transfers)
    {
        if (vif1Async)
        {
            // The worker processes a SNAPSHOT: the chain walk already copied a chain transfer,
            // and a normal-mode one is copied here, so the EE may overwrite its source at once
            // (the MFIFO producer does, as soon as D1_TADR says the ring has room).
            if (!p.chainData.empty())
            {
                enqueueVif1Job(std::move(p.chainData), "chain");
                continue;
            }
            if (p.qwc == 0u)
                continue;
            uint32_t srcPhys = 0;
            try
            {
                srcPhys = translateAddress(p.srcAddr);
            }
            catch (const std::exception &)
            {
                continue;
            }
            const uint8_t *base = p.fromScratchpad ? m_scratchpad : m_rdram;
            const uint32_t limit = p.fromScratchpad ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
            const uint64_t bytes64 = static_cast<uint64_t>(p.qwc) * 16ull;
            std::vector<uint8_t> copy = acquireJobBuffer();
            copy.resize(static_cast<size_t>(bytes64 > limit ? limit : bytes64));
            for (size_t done = 0; done < copy.size();)
            {
                if (srcPhys >= limit)
                    srcPhys = 0;
                const size_t chunk = std::min<size_t>(copy.size() - done, limit - srcPhys);
                std::memcpy(copy.data() + done, base + srcPhys, chunk);
                done += chunk;
                srcPhys += static_cast<uint32_t>(chunk);
            }
            enqueueVif1Job(std::move(copy), p.fromScratchpad ? "spr" : "rdram");
            continue;
        }
        if (!p.chainData.empty())
        {
            ps2xgfx::g_vif1PacketBase = p.chainData.data();
            ps2xgfx::g_vif1PacketPhys = 0u;
            ps2xgfx::g_vif1PacketKind = "chain";
            processVIF1Data(p.chainData.data(), static_cast<uint32_t>(p.chainData.size()));
            ps2xgfx::g_vif1PacketBase = nullptr;
            if (ps2xgfx::chainSegmentsEnabled())
                ps2xgfx::forgetChainSegments(p.chainData.data());
        }
        else if (p.qwc > 0)
        {
            uint32_t srcPhys = 0;
            const uint64_t bytes64 = static_cast<uint64_t>(p.qwc) * 16ull;
            uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
            try
            {
                srcPhys = translateAddress(p.srcAddr);
            }
            catch (const std::exception &)
            {
                continue;
            }
            if (p.fromScratchpad)
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_SCRATCHPAD_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_SCRATCHPAD_SIZE)
                        chunk = PS2_SCRATCHPAD_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    if (ps2xgfx::g_findHeader) ps2xgfx::headerScan(m_scratchpad + srcPhys, chunk, srcPhys, "scratchpad", m_scratchpad);
                    ps2xgfx::g_vif1PacketBase = m_scratchpad + srcPhys;
                    ps2xgfx::g_vif1PacketPhys = srcPhys;
                    ps2xgfx::g_vif1PacketKind = "spr";
                    processVIF1Data(m_scratchpad + srcPhys, chunk);
                    ps2xgfx::g_vif1PacketBase = nullptr;
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
            else
            {
                uint32_t bytesLeft = sizeBytes;
                while (bytesLeft > 0)
                {
                    if (srcPhys >= PS2_RAM_SIZE)
                        srcPhys = 0;
                    uint32_t chunk = bytesLeft;
                    if (srcPhys + chunk > PS2_RAM_SIZE)
                        chunk = PS2_RAM_SIZE - srcPhys;
                    if (chunk == 0)
                        break;
                    processVIF1Data(srcPhys, chunk);
                    bytesLeft -= chunk;
                    srcPhys += chunk;
                }
            }
        }
    }
    m_pendingVif1Transfers.clear();

    // In async mode the worker drains the arbiter after each job it runs, and this thread drained
    // its own PATH3 before queueing any (above).
    if (m_gifArbiter && !vif1Async)
        m_gifArbiter->drain();

    static constexpr uint32_t GIF_CHANNEL = 0x1000A000;
    static constexpr uint32_t VIF0_CHANNEL = 0x10008000;
    static constexpr uint32_t VIF1_CHANNEL = 0x10009000;
    static constexpr uint32_t D_STAT = 0x1000E010u;

    auto raiseDStatChannel = [&](uint32_t channelBit)
    {
        uint32_t dstat = m_ioRegisters.count(D_STAT) ? m_ioRegisters[D_STAT] : 0u;
        dstat |= (1u << channelBit);

        const uint32_t status = dstat & 0x3FFu;
        const uint32_t mask = (dstat >> 16) & 0x3FFu;
        if ((status & mask) != 0u)
            dstat |= (1u << 31);
        else
            dstat &= ~(1u << 31);

        m_ioRegisters[D_STAT] = dstat;
    };

    if (hadGif)
    {
        raiseDStatChannel(2u); // GIF channel
        queueCompletedDmacCause(2u);
        m_ioRegisters[GIF_CHANNEL + 0x00] &= ~0x100u;
        m_ioRegisters[GIF_CHANNEL + 0x20] = 0;
    }
    if (hadVif0)
    {
        raiseDStatChannel(0u); // VIF0 channel
        queueCompletedDmacCause(0u);
        m_ioRegisters[VIF0_CHANNEL + 0x00] &= ~0x100u;
        m_ioRegisters[VIF0_CHANNEL + 0x20] = 0;
    }
    if (hadVif1)
    {
        raiseDStatChannel(1u); // VIF1 channel
        queueCompletedDmacCause(1u);
        m_ioRegisters[VIF1_CHANNEL + 0x00] &= ~0x100u;
        m_ioRegisters[VIF1_CHANNEL + 0x20] = 0;
    }
}

void PS2Memory::transferScratchpadToMemory(uint32_t chcr)
{
    uint32_t madr = m_ioRegisters[kDmacSpr0Channel + 0x10u];
    const uint32_t qwc = m_ioRegisters[kDmacSpr0Channel + 0x20u];
    uint32_t sadr = m_ioRegisters[kDmacSpr0Channel + 0x80u]; // scratchpad offset; bit 31 only flags "in SPR"
    const uint32_t mode = (chcr >> 2) & 0x3u;

    const uint32_t dctrl = m_ioRegisters[0x1000E000u];
    const uint32_t mfd = (dctrl >> 2) & 0x3u;
    const uint32_t ringBase = m_ioRegisters[kDmacRingBufferOffset];
    const uint32_t ringMask = m_ioRegisters[kDmacRingBufferSize];

    if (mode != 0u)
    {
        static bool s_reported = false;
        if (!s_reported)
        {
            s_reported = true;
            std::cerr << "[dmac] SPR0 mode " << mode << " transfers are not implemented; completing without copying" << std::endl;
        }
    }
    else if (m_rdram && m_scratchpad)
    {
        const bool toRing = (mfd == kDmacMfdVif1 || mfd == kDmacMfdGif) && ringMask != 0u &&
                            ((madr & ~ringMask) == ringBase);
        for (uint32_t i = 0; i < qwc; ++i)
        {
            const uint32_t src = (sadr + i * 16u) & (PS2_SCRATCHPAD_SIZE - 1u);
            const uint32_t dst = toRing ? ringBase + ((madr + i * 16u) & ringMask)
                                        : (madr & PS2_RAM_MASK) + i * 16u;
            if (src + 16u > PS2_SCRATCHPAD_SIZE || dst + 16u > PS2_RAM_SIZE)
                break;
            std::memcpy(m_rdram + dst, m_scratchpad + src, 16u);
        }
        ++ps2xgfx::g_census.spr0Fills;
        ps2xgfx::g_census.spr0Bytes += static_cast<uint64_t>(qwc) * 16ull;
        madr = toRing ? ringBase + ((madr + qwc * 16u) & ringMask) : madr + qwc * 16u;
        sadr = (sadr + qwc * 16u) & (PS2_SCRATCHPAD_SIZE - 1u);
        m_ioRegisters[kDmacSpr0Channel + 0x10u] = madr;
        m_ioRegisters[kDmacSpr0Channel + 0x80u] = sadr;
        m_ioRegisters[kDmacSpr0Channel + 0x20u] = 0u;
    }

    m_ioRegisters[kDmacSpr0Channel] = chcr & ~0x100u;
    uint32_t dstat = m_ioRegisters[kDmacStat] | (1u << 8);
    if (((dstat & 0x3FFu) & ((dstat >> 16) & 0x3FFu)) != 0u)
        dstat |= (1u << 31);
    m_ioRegisters[kDmacStat] = dstat;
    queueCompletedDmacCause(8u);

    // New data in the ring lets a waiting drain continue from its TADR.
    if (m_mfifoDrainWaiting)
    {
        const uint32_t drainChannel = (mfd == kDmacMfdVif1) ? 0x10009000u : (mfd == kDmacMfdGif ? 0x1000A000u : 0u);
        m_mfifoDrainWaiting = false;
        if (drainChannel != 0u)
            writeIORegister(drainChannel, m_ioRegisters[drainChannel] | 0x100u);
    }
}

void PS2Memory::queueCompletedDmacCause(uint32_t cause)
{
    std::lock_guard<std::mutex> lock(m_completedDmacMutex);
    m_completedDmacCauses.push_back(cause);
    m_completedDmacPending.store(true, std::memory_order_release);
}

std::vector<uint32_t> PS2Memory::consumeCompletedDmacCauses()
{
    // Every slow-path store asks (PS2Runtime::drainCompletedDmacHandlers) and almost none has
    // anything: answer that without the lock and the vector swap (3.5% of the EE thread, session 17).
    std::vector<uint32_t> causes;
    if (!m_completedDmacPending.load(std::memory_order_acquire))
        return causes;
    std::lock_guard<std::mutex> lock(m_completedDmacMutex);
    causes.swap(m_completedDmacCauses);
    m_completedDmacPending.store(false, std::memory_order_relaxed);
    return causes;
}

void PS2Memory::flushMaskedPath3Packets(bool drainImmediately)
{
    if (m_path3Masked || m_path3MaskedFifo.empty())
        return;

    auto emit = [&](const uint8_t *packetData, uint32_t packetSize)
    {
        if (m_gifArbiter)
            m_gifArbiter->submit(GifPathId::Path3, packetData, packetSize, false);
        else if (m_gifPacketCallback)
            m_gifPacketCallback(packetData, packetSize);
    };

    for (const auto &packet : m_path3MaskedFifo)
    {
        if (packet.size() >= 16u)
        {
            ++ps2xgfx::g_census.path3Flushed; // TEMP diag
            emit(packet.data(), static_cast<uint32_t>(packet.size()));
        }
    }
    m_path3MaskedFifo.clear();

    if (m_gifArbiter && drainImmediately)
        m_gifArbiter->drain();
}

void PS2Memory::submitGifPacket(GifPathId pathId, const uint8_t *data, uint32_t sizeBytes, bool drainImmediately, bool path2DirectHl)
{
    ps2xgfx::gifDumpPacket(static_cast<uint32_t>(pathId), data, sizeBytes);
    if (static_cast<uint32_t>(pathId) < 4u)
    {
        ++ps2xgfx::g_census.pathPackets[static_cast<uint32_t>(pathId)];
        ps2xgfx::g_census.pathBytes[static_cast<uint32_t>(pathId)] += sizeBytes;
    }
    ps2xgfx::censusTick();
    if (!data || sizeBytes < 16)
        return;

    if (pathId == GifPathId::Path3)
    {
        if (m_path3Masked)
        {
            ++ps2xgfx::g_census.path3Held; // TEMP diag
            m_path3MaskedFifo.emplace_back(data, data + sizeBytes);
            return;
        }
        flushMaskedPath3Packets(false);
    }

    if (m_gifArbiter)
        m_gifArbiter->submit(pathId, data, sizeBytes, path2DirectHl);
    else if (m_gifPacketCallback)
        m_gifPacketCallback(data, sizeBytes);

    if (m_gifArbiter && drainImmediately)
        m_gifArbiter->drain();
}

void PS2Memory::processGIFPacket(uint32_t srcPhysAddr, uint32_t qwCount)
{
    if (!m_rdram || qwCount == 0)
        return;
    const uint64_t bytes64 = static_cast<uint64_t>(qwCount) * 16ull;
    uint32_t sizeBytes = (bytes64 > 0xFFFFFFFFull) ? 0xFFFFFFFFu : static_cast<uint32_t>(bytes64);
    uint32_t bytesLeft = sizeBytes;
    while (bytesLeft >= 16)
    {
        if (srcPhysAddr >= PS2_RAM_SIZE)
            srcPhysAddr = 0;
        uint32_t chunk = bytesLeft;
        if (srcPhysAddr + chunk > PS2_RAM_SIZE)
            chunk = PS2_RAM_SIZE - srcPhysAddr;
        if (chunk == 0)
            break;

        m_seenGifCopy = true;
        m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
        submitGifPacket(GifPathId::Path3, m_rdram + srcPhysAddr, chunk);

        bytesLeft -= chunk;
        srcPhysAddr += chunk;
    }
}

void PS2Memory::processGIFPacket(const uint8_t *data, uint32_t sizeBytes)
{
    if (m_gifArbiter)
        submitGifPacket(GifPathId::Path3, data, sizeBytes);
    else if (m_gifPacketCallback && data && sizeBytes >= 16)
        m_gifPacketCallback(data, sizeBytes);
}

bool PS2Memory::tryProcessNativeGifImageUploadChain(GS &gs, uint32_t tadr, uint32_t chcr)
{
    static constexpr uint32_t GIF_CHANNEL = 0x1000A000u;
    static constexpr uint32_t D_STAT = 0x1000E010u;
    static constexpr uint32_t D_CTRL = 0x1000E000u;

    if (!m_rdram || !m_gsVRAM || m_path3Masked)
        return false;
    if (m_gifArbiter && !m_gifArbiter->empty())
        return false;
    if ((chcr & 0x100u) == 0u || ((chcr >> 2u) & 0x3u) != 1u)
        return false;
    if ((chcr & (1u << 7u)) != 0u || ((chcr >> 4u) & 0x3u) != 0u)
        return false;

    const auto dctrlIt = m_ioRegisters.find(D_CTRL);
    if (dctrlIt != m_ioRegisters.end() && ((dctrlIt->second & 0x1u) == 0u))
        return false;

    auto resolveContiguous = [&](uint32_t guestAddr, uint32_t bytes, const uint8_t *&out) -> bool
    {
        try
        {
            const bool scratch = isScratchpad(guestAddr);
            const uint32_t phys = translateAddress(guestAddr);
            const uint8_t *base = scratch ? m_scratchpad : m_rdram;
            const uint32_t limit = scratch ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
            if (!base || phys > limit || bytes > limit - phys)
                return false;
            out = base + phys;
            return true;
        }
        catch (const std::exception &)
        {
            return false;
        }
    };

    auto loadDmaTagAt = [&](uint32_t guestAddr, DmaTagView &out) -> bool
    {
        const uint8_t *ptr = nullptr;
        if (!resolveContiguous(guestAddr, 16u, ptr))
            return false;
        out = decodeDmaTag(loadScalar<uint64_t>(ptr, 0u, 16u, "native gif dma tag", guestAddr));
        return true;
    };

    auto decodeSetupPayload = [&](const uint8_t *payload, uint64_t (&regs)[4]) -> bool
    {
        const uint64_t tagLo = loadScalar<uint64_t>(payload, 0u, 80u, "native gif setup tag", 0u);
        const uint64_t tagHi = loadScalar<uint64_t>(payload, 8u, 80u, "native gif setup regs", 0u);
        if (gifTagNloop(tagLo) != 4u ||
            gifTagFlg(tagLo) != GIF_FMT_PACKED ||
            gifTagNreg(tagLo) != 1u ||
            (tagHi & 0xFull) != 0x0Eull)
        {
            return false;
        }

        static constexpr uint8_t kExpectedRegs[4] = {
            GS_REG_BITBLTBUF,
            GS_REG_TRXPOS,
            GS_REG_TRXREG,
            GS_REG_TRXDIR,
        };

        uint32_t offset = 16u;
        for (uint32_t i = 0; i < 4u; ++i)
        {
            regs[i] = loadScalar<uint64_t>(payload, offset, 80u, "native gif setup value", 0u);
            const uint64_t reg = loadScalar<uint64_t>(payload, offset + 8u, 80u, "native gif setup register", 0u);
            if ((reg & 0xFFu) != kExpectedRegs[i])
                return false;
            offset += 16u;
        }

        const uint32_t trxdirMode = static_cast<uint32_t>(regs[3] & 0x3ull);
        const uint32_t rrw = static_cast<uint32_t>(regs[2] & 0xFFFull);
        const uint32_t rrh = static_cast<uint32_t>((regs[2] >> 32u) & 0xFFFull);
        return trxdirMode == 0u && rrw != 0u && rrh != 0u;
    };

    DmaTagView setupTag{};
    if (!loadDmaTagAt(tadr, setupTag) ||
        setupTag.id != 1u ||
        setupTag.qwc != 5u ||
        setupTag.irq)
    {
        return false;
    }

    const uint8_t *setupPayload = nullptr;
    const uint32_t setupPayloadAddr = tadr + 16u;
    if (!resolveContiguous(setupPayloadAddr, 5u * 16u, setupPayload))
        return false;

    uint64_t setupRegs[4] = {};
    if (!decodeSetupPayload(setupPayload, setupRegs))
        return false;

    uint32_t imageTagDmaAddr = setupPayloadAddr + 5u * 16u;
    DmaTagView imageTagDma{};
    if (!loadDmaTagAt(imageTagDmaAddr, imageTagDma) ||
        imageTagDma.id != 1u ||
        imageTagDma.qwc != 1u ||
        imageTagDma.irq)
    {
        return false;
    }

    const uint8_t *imageGifTag = nullptr;
    if (!resolveContiguous(imageTagDmaAddr + 16u, 16u, imageGifTag))
        return false;

    const uint64_t imageTagLo = loadScalar<uint64_t>(imageGifTag, 0u, 16u, "native gif image tag", imageTagDmaAddr + 16u);
    if (gifTagFlg(imageTagLo) != GIF_FMT_IMAGE)
        return false;

    const uint32_t imageQwc = gifTagNloop(imageTagLo);
    if (imageQwc == 0u)
        return false;

    const uint64_t imageBytes64 = static_cast<uint64_t>(imageQwc) * 16ull;
    if (imageBytes64 > 0xFFFFFFFFull)
        return false;
    const uint32_t imageBytes = static_cast<uint32_t>(imageBytes64);

    const uint32_t payloadTagAddr = imageTagDmaAddr + 32u;
    DmaTagView payloadTag{};
    if (!loadDmaTagAt(payloadTagAddr, payloadTag) ||
        payloadTag.qwc != imageQwc ||
        payloadTag.irq)
    {
        return false;
    }

    uint32_t imageDataAddr = 0u;
    uint32_t finalTadr = payloadTagAddr;
    uint32_t lastTagUpper = payloadTag.upper;
    if (payloadTag.id == 3u || payloadTag.id == 4u)
    {
        imageDataAddr = payloadTag.addr;
        const uint32_t terminalTagAddr = payloadTagAddr + 16u;
        DmaTagView terminalTag{};
        if (!loadDmaTagAt(terminalTagAddr, terminalTag) ||
            terminalTag.qwc != 0u ||
            terminalTag.irq ||
            (terminalTag.id != 0u && terminalTag.id != 7u))
        {
            return false;
        }
        finalTadr = (terminalTag.id == 0u) ? (terminalTagAddr + 16u) : terminalTagAddr;
        lastTagUpper = terminalTag.upper;
    }
    else if (payloadTag.id == 7u)
    {
        imageDataAddr = payloadTagAddr + 16u;
        finalTadr = payloadTagAddr;
    }
    else
    {
        return false;
    }

    const uint8_t *imageData = nullptr;
    if (!resolveContiguous(imageDataAddr, imageBytes, imageData))
        return false;

    m_dmaStartCount.fetch_add(1, std::memory_order_relaxed);
    m_seenGifCopy = true;
    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);
    gs.uploadImageNative(setupRegs[0], setupRegs[1], setupRegs[2], setupRegs[3], imageData, imageBytes);

    m_ioRegisters[GIF_CHANNEL + 0x30u] = finalTadr;
    m_ioRegisters[GIF_CHANNEL + 0x40u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x50u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x00u] = ((chcr & 0x0000FFFFu) | (lastTagUpper << 16u)) & ~0x100u;
    m_ioRegisters[GIF_CHANNEL + 0x20u] = 0u;

    uint32_t dstat = m_ioRegisters.count(D_STAT) ? m_ioRegisters[D_STAT] : 0u;
    dstat |= (1u << 2u);
    const uint32_t status = dstat & 0x3FFu;
    const uint32_t mask = (dstat >> 16u) & 0x3FFu;
    if ((status & mask) != 0u)
        dstat |= (1u << 31u);
    else
        dstat &= ~(1u << 31u);
    m_ioRegisters[D_STAT] = dstat;
    queueCompletedDmacCause(2u);
    return true;
}

bool PS2Memory::tryProcessNativeGifPackedChain(GS &gs, uint32_t tadr, uint32_t chcr)
{
    static constexpr uint32_t GIF_CHANNEL = 0x1000A000u;
    static constexpr uint32_t D_STAT = 0x1000E010u;
    static constexpr uint32_t D_CTRL = 0x1000E000u;

    if (!m_rdram || !m_gsVRAM || m_path3Masked)
        return false;
    if (m_gifArbiter && !m_gifArbiter->empty())
        return false;
    if ((chcr & 0x100u) == 0u || ((chcr >> 2u) & 0x3u) != 1u)
        return false;
    if ((chcr & (1u << 7u)) != 0u || ((chcr >> 4u) & 0x3u) != 0u)
        return false;

    const auto dctrlIt = m_ioRegisters.find(D_CTRL);
    if (dctrlIt != m_ioRegisters.end() && ((dctrlIt->second & 0x1u) == 0u))
        return false;

    auto resolveContiguous = [&](uint32_t guestAddr, uint32_t bytes, const uint8_t *&out) -> bool
    {
        try
        {
            const bool scratch = isScratchpad(guestAddr);
            const uint32_t phys = translateAddress(guestAddr);
            const uint8_t *base = scratch ? m_scratchpad : m_rdram;
            const uint32_t limit = scratch ? PS2_SCRATCHPAD_SIZE : PS2_RAM_SIZE;
            if (!base || phys > limit || bytes > limit - phys)
                return false;
            out = base + phys;
            return true;
        }
        catch (const std::exception &)
        {
            return false;
        }
    };

    const uint8_t *tagPtr = nullptr;
    if (!resolveContiguous(tadr, 16u, tagPtr))
        return false;

    const DmaTagView tag = decodeDmaTag(loadScalar<uint64_t>(tagPtr, 0u, 16u, "native packed gif dma tag", tadr));
    if (tag.id != 7u || tag.qwc == 0u || tag.irq)
        return false;

    const uint64_t payloadBytes64 = static_cast<uint64_t>(tag.qwc) * 16ull;
    if (payloadBytes64 > 0xFFFFFFFFull)
        return false;
    const uint32_t payloadBytes = static_cast<uint32_t>(payloadBytes64);

    const uint8_t *payload = nullptr;
    if (!resolveContiguous(tadr + 16u, payloadBytes, payload))
        return false;
    if (!gs.processNativePackedGIFPacket(payload, payloadBytes))
        return false;

    m_dmaStartCount.fetch_add(1, std::memory_order_relaxed);
    m_seenGifCopy = true;
    m_gifCopyCount.fetch_add(1, std::memory_order_relaxed);

    m_ioRegisters[GIF_CHANNEL + 0x30u] = tadr;
    m_ioRegisters[GIF_CHANNEL + 0x40u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x50u] = 0u;
    m_ioRegisters[GIF_CHANNEL + 0x00u] = ((chcr & 0x0000FFFFu) | (tag.upper << 16u)) & ~0x100u;
    m_ioRegisters[GIF_CHANNEL + 0x20u] = 0u;

    uint32_t dstat = m_ioRegisters.count(D_STAT) ? m_ioRegisters[D_STAT] : 0u;
    dstat |= (1u << 2u);
    const uint32_t status = dstat & 0x3FFu;
    const uint32_t mask = (dstat >> 16u) & 0x3FFu;
    if ((status & mask) != 0u)
        dstat |= (1u << 31u);
    else
        dstat &= ~(1u << 31u);
    m_ioRegisters[D_STAT] = dstat;
    queueCompletedDmacCause(2u);
    return true;
}

int PS2Memory::pollDmaRegisters()
{
    return 0;
}

uint32_t PS2Memory::readIORegister(uint32_t address)
{
    vif1SyncForAddress(address); // host stubs call this directly, bypassing read32 (session 16)
    if (g_overlapStats) // TEMP diag (session 16)
        ++g_overlap.reads[address];
    size_t timerIndex = 0u;
    uint32_t timerOffset = 0u;
    if (decodeEeTimerRegister(address, timerIndex, timerOffset))
    {
        flushEeTimersForAccess();
        EeTimer &timer = m_eeTimers[timerIndex];
        switch (timerOffset)
        {
        case kEeTimerCountOffset:
            if (g_videoTimers[timerIndex].active)
            {
                if (g_videoTimeline.valid)
                    timer.count = videoTimerCount(timerIndex);
                else
                    g_videoTimers[timerIndex].active = false; // back on cycles from here
            }
            return timer.count & 0xFFFFu;
        case kEeTimerModeOffset:
            return timer.mode & (kEeTimerModeConfigMask | kEeTimerModeStatusMask);
        case kEeTimerCompareOffset:
            return timer.compare & 0xFFFFu;
        case kEeTimerHoldOffset:
            return timer.hold & 0xFFFFu;
        default:
            return 0u;
        }
    }

    if (isGsPrivReg(address))
    {
        // NB: unreachable from read8/16/32/64 today, same reasoning as the write
        // path above; kept correct for direct callers.
        const uint32_t off = address & 7u;
        const uint32_t regOff = (address - PS2_GS_PRIV_REG_BASE) & ~0x7u;
        if (regOff == kGsCsrRegOffset)
        {
            return static_cast<uint32_t>((gs_regs.csr.load() >> (off * 8u)) & 0xFFFFFFFFull);
        }
        if (uint64_t *reg = gsRegPtr(gs_regs, address))
        {
            return static_cast<uint32_t>((*reg >> (off * 8u)) & 0xFFFFFFFFull);
        }
        return 0u;
    }

    if (address >= 0x10002000 && address <= 0x1000203C && ipuEmulated())
    {
        return PS2_IPU().readRegister(address);
    }
    if (address >= 0x10002000 && address <= 0x10002030)
    {
        uint32_t val = 0;
        switch (address)
        {
        case 0x10002000:
            val = m_ioRegisters[address];
            break;
        case 0x10002010:
            val = m_ioRegisters[address] & ~(1u << 31);
            break;
        case 0x10002020:
        case 0x10002030:
            val = m_ioRegisters[address];
            break;
        default:
            val = 0;
            break;
        }
        return val;
    }
    if (address >= 0x10000000 && address < 0x10010000)
    {
        if (address >= 0x10008000 && address < 0x1000F000)
        {
            if ((address & 0xFF) == 0x00)
            {
                uint32_t channelStatus = m_ioRegisters[address] & ~0x100u;
                m_ioRegisters[address] = channelStatus;
                return channelStatus;
            }
        }

        if (address >= 0x10000200 && address < 0x10000300)
        {
            return 0;
        }

        if (address >= 0x1000F200 && address <= 0x1000F260)
        {
            if (address == 0x1000F230)
            {
                return 0x60000;
            }
            if (address == 0x1000F240)
            {
                return 0xF0000002;
            }
            return 0;
        }
    }

    auto it = m_ioRegisters.find(address);
    if (it != m_ioRegisters.end())
    {
        return it->second;
    }

    return 0;
}

void PS2Memory::registerCodeRegion(uint32_t start, uint32_t end)
{
    if (end <= start)
    {
        std::cerr << "Ignoring invalid code region: start=0x" << std::hex << start
                  << " end=0x" << end << std::dec << std::endl;
        return;
    }

    if ((end - start) > PS2_RAM_SIZE)
    {
        std::cerr << "Ignoring oversized code region: start=0x" << std::hex << start
                  << " end=0x" << end << std::dec << std::endl;
        return;
    }

    for (const auto &existing : m_codeRegions)
    {
        if (existing.start == start && existing.end == end)
        {
            return;
        }
    }

    CodeRegion region;
    region.start = start;
    region.end = end;

    size_t sizeInWords = (end - start + 3u) / 4u;
    region.modified.resize(sizeInWords, false);

    m_codeRegions.push_back(region);
    RUNTIME_LOG("Registered code region: " << std::hex << start << " - " << end << std::dec);
}

bool PS2Memory::isAddressInRegion(uint32_t address, const CodeRegion &region)
{
    return (address >= region.start && address < region.end);
}

bool PS2Memory::isCodeAddress(uint32_t address) const
{
    for (const auto &region : m_codeRegions)
    {
        if (address >= region.start && address < region.end)
        {
            return true;
        }
    }
    return false;
}

void PS2Memory::markModified(uint32_t address, uint32_t size)
{
    if (size == 0)
    {
        return;
    }

    const uint64_t writeEnd = static_cast<uint64_t>(address) + static_cast<uint64_t>(size);
    for (auto &region : m_codeRegions)
    {
        const uint64_t regionStart = region.start;
        const uint64_t regionEnd = region.end;
        if (writeEnd <= regionStart || static_cast<uint64_t>(address) >= regionEnd)
        {
            continue;
        }

        uint32_t overlapStart = static_cast<uint32_t>(std::max<uint64_t>(address, regionStart));
        uint32_t overlapEnd = static_cast<uint32_t>(std::min<uint64_t>(writeEnd, regionEnd));

        for (uint32_t addr = overlapStart; addr < overlapEnd; addr += 4)
        {
            size_t bitIndex = (addr - region.start) / 4;
            if (bitIndex < region.modified.size())
            {
                region.modified[bitIndex] = true;
                RUNTIME_LOG("Marked code at " << std::hex << addr << std::dec << " as modified");
            }
        }
    }
}

bool PS2Memory::isCodeModified(uint32_t address, uint32_t size)
{
    if (size == 0)
    {
        return false;
    }

    const uint64_t writeEnd = static_cast<uint64_t>(address) + static_cast<uint64_t>(size);
    for (const auto &region : m_codeRegions)
    {
        const uint64_t regionStart = region.start;
        const uint64_t regionEnd = region.end;
        if (writeEnd <= regionStart || static_cast<uint64_t>(address) >= regionEnd)
        {
            continue;
        }

        uint32_t overlapStart = static_cast<uint32_t>(std::max<uint64_t>(address, regionStart));
        uint32_t overlapEnd = static_cast<uint32_t>(std::min<uint64_t>(writeEnd, regionEnd));

        for (uint32_t addr = overlapStart; addr < overlapEnd; addr += 4)
        {
            size_t bitIndex = (addr - region.start) / 4;
            if (bitIndex < region.modified.size() && region.modified[bitIndex])
            {
                return true; // Found modified code
            }
        }
    }

    return false; // No modifications found
}

void PS2Memory::clearModifiedFlag(uint32_t address, uint32_t size)
{
    if (size == 0)
    {
        return;
    }

    const uint64_t writeEnd = static_cast<uint64_t>(address) + static_cast<uint64_t>(size);
    for (auto &region : m_codeRegions)
    {
        const uint64_t regionStart = region.start;
        const uint64_t regionEnd = region.end;
        if (writeEnd <= regionStart || static_cast<uint64_t>(address) >= regionEnd)
        {
            continue;
        }

        uint32_t overlapStart = static_cast<uint32_t>(std::max<uint64_t>(address, regionStart));
        uint32_t overlapEnd = static_cast<uint32_t>(std::min<uint64_t>(writeEnd, regionEnd));

        for (uint32_t addr = overlapStart; addr < overlapEnd; addr += 4)
        {
            size_t bitIndex = (addr - region.start) / 4;
            if (bitIndex < region.modified.size())
            {
                region.modified[bitIndex] = false;
            }
        }
    }
}
