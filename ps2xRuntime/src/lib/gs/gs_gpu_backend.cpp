// GSGpuBackend - see runtime/gs/gs_gpu_backend.h and AMPLITUDE_RECOMP.md 4 #137.
//
// Kept in its own translation unit because it includes raylib's GL loader directly: the glad
// function pointers are the ones rlgl already loaded, and nothing else in the runtime should see
// the GL headers.

#include "runtime/gs/gs_gpu_backend.h"
#include "runtime/ps2_perf_report.h"
#include "runtime/ps2_capture.h"
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/gs_types.h"
#include "runtime/ps2_gfx_census.h" // TEMP diag: the [gfx] prims counter

#include "external/glad.h"
#include "runtime/gs/gs_block_rect.h"
#include "runtime/ps2_host_settings.h"
#include "runtime/ps2_latency.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{
    std::atomic<GSGpuBackend *> g_activeGpuBackend{nullptr};
    std::atomic<uint32_t> g_hostViewportSerial{1u}; // GSGpuBackendInvalidateHostViewport

    // ---- GPU back-pressure on the guest's flips (session 33, GSGpuBackendNoteGuestFlip) ----------
    std::atomic<uint64_t> g_guestFlip{0};     // the newest flip the guest has made (its thread)
    std::atomic<uint64_t> g_gpuDoneFlip{0};   // the newest whose GS work the GPU has finished
    std::atomic<int64_t> g_gpuDoneFlipNs{0};  // when that last moved (steady clock)
    std::atomic<bool> g_flipThrottleOn{false}; // GSGpuBackendSetFlipThrottle
    std::atomic<uint64_t> g_flipWaitUsTotal{0}; // how long the guest has waited (capture's gpu_wait_ms)
    std::deque<std::pair<GLsync, uint64_t>> g_flipFences; // main thread: a fence per fenced flip
    uint64_t g_lastFencedFlip = 0;                         // main thread

    int64_t steadyNs()
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }

    // 2 (session 33, a GPU-bound Pink route: shown fps 45.9 / 44.3 / 41.6 and frame interval p99
    // 35 / 47 / 61 ms at 1 / 2 / 3; off: 9-21 fps, p99 206-256 ms). Not 1: a flip's fence is queued
    // behind the previous frame's vsync'd swap, so it signals with the DISPLAY - with an idle GPU,
    // 1 still held 30-50% of flips for 1.6-3.6 ms, which a CPU-bound PC would pay in game frames.
    uint64_t flipLagLimit()
    {
        static const uint64_t s_lag = []()
        {
            const char *value = std::getenv("PS2X_GPU_FLIP_LAG");
            return value != nullptr && *value != 0 ? std::strtoull(value, nullptr, 10) : 2ull;
        }();
        return s_lag;
    }

    bool flipFencesWanted()
    {
        return flipLagLimit() != 0u && g_flipThrottleOn.load(std::memory_order_relaxed) && glad_glFenceSync != nullptr;
    }

    // Main thread: retire the flip fences the GPU has passed (never blocks).
    void pollFlipFences()
    {
        uint64_t done = 0;
        while (!g_flipFences.empty() && glClientWaitSync(g_flipFences.front().first, 0u, 0u) != GL_TIMEOUT_EXPIRED)
        {
            done = g_flipFences.front().second;
            glDeleteSync(g_flipFences.front().first);
            g_flipFences.pop_front();
        }
        if (done != 0u)
        {
            g_gpuDoneFlipNs.store(steadyNs(), std::memory_order_relaxed);
            g_gpuDoneFlip.store(done, std::memory_order_release);
        }
    }

    // Main thread, after executing the GS work recorded up to flip <flip>: fence it.
    void fenceFlip(uint64_t flip)
    {
        if (flip <= g_lastFencedFlip || !flipFencesWanted())
            return;
        g_lastFencedFlip = flip;
        if (g_flipFences.empty() && g_gpuDoneFlip.load(std::memory_order_relaxed) == 0u)
            g_gpuDoneFlipNs.store(steadyNs(), std::memory_order_relaxed);
        g_flipFences.emplace_back(glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0), flip);
        glFlush(); // or the driver may hold it (and the work before it) back
    }

    // PS2X_TEST_GPU_BURN=<n> (test only, session 33): after each execution, keep the GPU busy for
    // n shader-loop iterations per primitive executed - a fast GPU made as slow per GS primitive as
    // a low-end integrated one, to reproduce GPU-bound play (and the back-pressure) on any PC.
    uint32_t gpuBurnPerPrim()
    {
        static const uint32_t s_burn = []()
        {
            const char *value = std::getenv("PS2X_TEST_GPU_BURN");
            return value != nullptr ? static_cast<uint32_t>(std::strtoul(value, nullptr, 10)) : 0u;
        }();
        return s_burn;
    }

    // ---- Texture source hashes (session 33, resolveTexture) -------------------------------------
    // PS2 games stream their textures through the GS's 4 MB again and again, so a texture's pages
    // are rewritten - usually with the bytes they already held - and every rewrite cost a full
    // decode and GL upload (the title screen: 3.1 M texels in one 29 ms execution). Each ring slot
    // of a cached texture now remembers the hash of the GS memory its decode read; when the memory
    // again holds those bytes, the slot is used as it is. PS2X_GPU_TEX_HASH=0 = always decode (the
    // A/B); PS2X_GPU_TEX_HASH_VERIFY=1 = decode on every hit as well and compare the results.
    bool texHashEnabled()
    {
        static const bool s_on = []()
        {
            const char *value = std::getenv("PS2X_GPU_TEX_HASH");
            return !(value != nullptr && *value == '0');
        }();
        return s_on;
    }

    bool texHashVerify()
    {
        static const bool s_on = []()
        {
            const char *value = std::getenv("PS2X_GPU_TEX_HASH_VERIFY");
            return value != nullptr && *value != 0 && *value != '0';
        }();
        return s_on;
    }

    // xxHash64's round and avalanche, four lanes over 32-byte steps.
    constexpr uint64_t kHashP1 = 0x9E3779B185EBCA87ull, kHashP2 = 0xC2B2AE3D27D4EB4Full,
                       kHashP3 = 0x165667B19E3779F9ull;

    inline uint64_t hashRound(uint64_t acc, uint64_t input)
    {
        acc += input * kHashP2;
        acc = (acc << 31) | (acc >> 33);
        return acc * kHashP1;
    }

    struct SourceHash
    {
        uint64_t a = kHashP1 + kHashP2, b = kHashP2, c = 0u, d = 0ull - kHashP1;
        void mix(uint64_t value) { a = hashRound(a, value); }
        void bytes(const uint8_t *p, size_t n) // n: a multiple of 32
        {
            for (size_t i = 0; i < n; i += 32u)
            {
                uint64_t w[4];
                std::memcpy(w, p + i, sizeof(w));
                a = hashRound(a, w[0]);
                b = hashRound(b, w[1]);
                c = hashRound(c, w[2]);
                d = hashRound(d, w[3]);
            }
        }
        uint64_t finish() const
        {
            uint64_t h = ((a << 1) | (a >> 63)) + ((b << 7) | (b >> 57)) + ((c << 12) | (c >> 52)) +
                         ((d << 18) | (d >> 46));
            h ^= h >> 33;
            h *= kHashP2;
            h ^= h >> 29;
            h *= kHashP3;
            h ^= h >> 32;
            return h | 1u; // 0 = "no hash"
        }
    };

    // PS2X_GPU_PUMP=old: the pre-session-20 pump - every call executes (GL state setup and a
    // viewport glGet) even with nothing recorded. The A/B for the empty-pump / viewport-cache fix.
    bool oldPump()
    {
        static const bool s_old = []()
        {
            const char *value = std::getenv("PS2X_GPU_PUMP");
            return value != nullptr && std::strcmp(value, "old") == 0;
        }();
        return s_old;
    }
    bool hostViewportUncached() { return oldPump(); }

    // ---- PS2X_GPU_PROFILE=<ms> (diag, session 28) ------------------------------------------------
    // GPU time of every operation the backend issues - each draw item (its target, primitives,
    // screen box, blend, texture), target seeds (uploadTarget), writebacks, clears, the presentation
    // - from GL timestamp queries read back a few frames later (nothing waits). A frame whose ops
    // add up to more than <ms> prints its heaviest ones; every 2 s the heaviest kinds of op overall.
    namespace gpuprof
    {
        double threshold()
        {
            static const double s_ms = []()
            {
                const char *value = std::getenv("PS2X_GPU_PROFILE");
                return value != nullptr && *value != 0 && *value != '0' ? std::max(0.1, std::atof(value)) : 0.0;
            }();
            return s_ms;
        }
        bool on() { return threshold() > 0.0; }

        struct Op
        {
            GLuint q0 = 0, q1 = 0;
            char key[96] = {};    // what the 2 s totals group by
            char label[200] = {}; // this op in detail
        };
        std::vector<GLuint> g_pool;
        std::vector<Op> g_current;
        std::vector<std::vector<Op>> g_pending;
        uint64_t g_frame = 0;
        std::unordered_map<std::string, std::pair<double, uint32_t>> g_window; // label -> (ms, count)
        std::chrono::steady_clock::time_point g_windowStart = std::chrono::steady_clock::now();
        double g_windowFrameMax = 0.0;

        GLuint take()
        {
            if (g_pool.empty())
            {
                GLuint q[64];
                glGenQueries(64, q);
                g_pool.insert(g_pool.end(), q, q + 64);
            }
            const GLuint q = g_pool.back();
            g_pool.pop_back();
            return q;
        }

        // Opens an op (main thread, GL current); close it with end().
        int begin(const char *key, const char *fmt, ...)
        {
            if (!on() || glad_glQueryCounter == nullptr)
                return -1;
            Op op;
            std::snprintf(op.key, sizeof(op.key), "%s", key);
            va_list args;
            va_start(args, fmt);
            std::vsnprintf(op.label, sizeof(op.label), fmt, args);
            va_end(args);
            op.q0 = take();
            glQueryCounter(op.q0, GL_TIMESTAMP);
            g_current.push_back(op);
            return static_cast<int>(g_current.size() - 1u);
        }

        void end(int index)
        {
            if (index < 0 || static_cast<size_t>(index) >= g_current.size())
                return;
            g_current[static_cast<size_t>(index)].q1 = take();
            glQueryCounter(g_current[static_cast<size_t>(index)].q1, GL_TIMESTAMP);
        }

        // Once per host frame: hand this frame's ops over and read back finished frames.
        void frame()
        {
            if (!on())
                return;
            ++g_frame;
            if (!g_current.empty())
                g_pending.push_back(std::move(g_current));
            g_current.clear();
            while (!g_pending.empty())
            {
                std::vector<Op> &ops = g_pending.front();
                GLint available = 0;
                glGetQueryObjectiv(ops.back().q1 != 0u ? ops.back().q1 : ops.back().q0, GL_QUERY_RESULT_AVAILABLE, &available);
                if (!available && g_pending.size() < 16u)
                    break;
                std::vector<std::pair<double, const char *>> times;
                double total = 0.0;
                for (Op &op : ops)
                {
                    GLuint64 t0 = 0, t1 = 0;
                    glGetQueryObjectui64v(op.q0, GL_QUERY_RESULT, &t0);
                    if (op.q1 != 0u)
                        glGetQueryObjectui64v(op.q1, GL_QUERY_RESULT, &t1);
                    const double ms = op.q1 != 0u && t1 > t0 ? static_cast<double>(t1 - t0) / 1.0e6 : 0.0;
                    total += ms;
                    times.emplace_back(ms, op.label);
                    auto &w = g_window[op.key];
                    w.first += ms;
                    w.second++;
                }
                g_windowFrameMax = std::max(g_windowFrameMax, total);
                if (total > threshold())
                {
                    std::sort(times.begin(), times.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
                    latency::deferPrint("[gpuprof] slow frame: %.2f ms GPU in %zu ops, heaviest:\n", total, ops.size());
                    for (size_t i = 0; i < times.size() && i < 6u; ++i)
                        latency::deferPrint("[gpuprof]    %6.2f ms  %s\n", times[i].first, times[i].second);
                }
                for (Op &op : ops)
                {
                    g_pool.push_back(op.q0);
                    if (op.q1 != 0u)
                        g_pool.push_back(op.q1);
                }
                g_pending.erase(g_pending.begin());
            }
            const auto now = std::chrono::steady_clock::now();
            if (now - g_windowStart >= std::chrono::seconds(2) && !g_window.empty())
            {
                std::vector<std::pair<std::string, std::pair<double, uint32_t>>> v(g_window.begin(), g_window.end());
                std::sort(v.begin(), v.end(), [](const auto &a, const auto &b) { return a.second.first > b.second.first; });
                latency::deferPrint("[gpuprof] 2 s: worst frame %.2f ms; heaviest kinds:\n", g_windowFrameMax);
                for (size_t i = 0; i < v.size() && i < 6u; ++i)
                    latency::deferPrint("[gpuprof]    %7.1f ms in %5u  %s\n", v[i].second.first, v[i].second.second,
                                        v[i].first.c_str());
                g_window.clear();
                g_windowFrameMax = 0.0;
                g_windowStart = now;
            }
        }
    }

    // PS2X_GPU_RTT_STALE=old: stale rows refreshed as before session 30 - a sampled target to the
    // texture's declared height, and whichever rows the writes reached.
    static bool oldRttStaleRows()
    {
        static const bool s_old = []()
        {
            const char *value = std::getenv("PS2X_GPU_RTT_STALE");
            return value != nullptr && std::strcmp(value, "old") == 0;
        }();
        return s_old;
    }

    // Read on first use, not at static initialisation: --diagnostics sets the variable in main().
    bool gpuStatsOn()
    {
        static const bool s_on = []()
        {
            const char *value = std::getenv("PS2X_GPU_STATS");
            return value != nullptr && *value != 0 && *value != '0';
        }();
        return s_on;
    }

    // INTERNAL RESOLUTION (session 18). Targets, depth buffers and the presentation texture are
    // allocated at N x their GS size and drawn with an N x viewport and scissor; vertices stay in GS
    // pixel units (uTargetSize is the GS size), so the rasterizer simply works on a finer grid. The
    // CPU model of local memory stays native: a writeback nearest-downsamples (each GS pixel from
    // the sample at its centre - exactly what a native render sampled), an upload nearest-upsamples.
    // So render-to-texture, CLUTs and transfers keep working, at native detail. Changed at run time
    // with GSGpuBackendSetScale; PS2X_GPU_SCALE sets the start value.
    std::atomic<uint32_t> g_requestedScale{[]()
    {
        const char *value = std::getenv("PS2X_GPU_SCALE");
        const unsigned long parsed = value ? std::strtoul(value, nullptr, 10) : 1ul;
        return static_cast<uint32_t>(std::clamp<unsigned long>(parsed, 1ul, 8ul));
    }()};

    // Session 35: the picture held back this many frames (GSGpuBackendSetPictureDelay).
    std::atomic<int> g_requestedPictureDelay{0};

    // Largest recorded-but-unexecuted draw count before Submit waits for the main thread. About
    // four frames of Amplitude; a batch is ~400 bytes, so this bounds the queue near 80 MB.
    constexpr size_t kMaxRecordedDraws = 200000u;

    constexpr uint32_t kPageCount = 512u; // 4 MB of local memory in 8 KB pages
    constexpr uint32_t kTargetHeight = 1024u;       // the tallest a target grows to
    // Session 28: targets start this tall and grow to kTargetHeight only when a draw, a clear, a
    // texture read or the display reaches further. Amplitude never draws past row 512, and at 5x a
    // 1024-row 640-wide target was 65 MB (and its depth buffer as much again): ~490 MB of GPU memory
    // in a song at 4K - system RAM on an integrated GPU.
    constexpr uint32_t kTargetInitialHeight = 512u;
    bool targetsStartFull()
    {
        static const bool s_full = []()
        {
            const char *value = std::getenv("PS2X_GPU_TARGET_ROWS"); // "1024" = the old fixed size
            return value != nullptr && std::atoi(value) >= 1024;
        }();
        return s_full;
    }

    bool isPsm16(uint8_t psm) { return psm == GS_PSM_CT16 || psm == GS_PSM_CT16S; }

    // Page geometry per pixel format, in pixels. A GS page is 8 KB; its shape depends on the
    // format (4 #45's hazard bug came from assuming 32-bit geometry for everything).
    void pageDims(uint8_t psm, uint32_t &pw, uint32_t &ph)
    {
        switch (psm)
        {
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
            pw = 64u; ph = 64u; return;
        case GS_PSM_T8:
            pw = 128u; ph = 64u; return;
        case GS_PSM_T4:
            pw = 128u; ph = 128u; return;
        default: // CT32, CT24, Z32, Z24 and the H formats, which live in 32-bit pages
            pw = 64u; ph = 32u; return;
        }
    }

    // Conservative [first, last) page range of a buffer: base in BLOCKS, width in 64-pixel units.
    void pageSpan(uint32_t baseBlock, uint32_t bw64, uint8_t psm, uint32_t rows, uint32_t &first, uint32_t &last)
    {
        uint32_t pw = 64u, ph = 32u;
        pageDims(psm, pw, ph);
        const uint32_t pagesPerRow = std::max<uint32_t>(1u, (std::max<uint32_t>(bw64, 1u) * 64u) / pw);
        const uint32_t pageRows = std::max<uint32_t>(1u, (rows + ph - 1u) / ph);
        first = (baseBlock / 32u) % kPageCount;
        last = first + pageRows * pagesPerRow + (((baseBlock & 31u) != 0u) ? 1u : 0u);
        last = std::min<uint32_t>(last, kPageCount);
    }

    bool rangesOverlap(uint32_t a0, uint32_t a1, uint32_t b0, uint32_t b1) { return a0 < b1 && b0 < a1; }

    // ---- Block-exact overlap (session 19, AMPLITUDE_RECOMP.md 4 #170) ---------------------------
    // Page overlap is too coarse where a game packs small textures and CLUTs into the unused blocks
    // of the pages holding its small effect targets. Amplitude's Elektro Kore stage (Cool Baby) reads
    // a 4-bit 64x64 texture at block 7896 - blocks 7896-7903 - out of target fbp 246's page, where
    // the target only ever drew 16x16 (blocks 7872-7875): a GL readback plus a re-decode twice a
    // frame, and at 5x the frame went past 16.7 ms. These give the exact GS block numbers a
    // rectangle of a buffer occupies, for the formats whose block arrangement is modelled here.
    // (gs_block_rect.h: gsblocks::rectBlocks / sortedIntersect - shared with the unit test.)
    using gsblocks::rectBlocks;
    using gsblocks::sortedIntersect;
    using gsblocks::blockCell;

    // PS2X_GPU_BLOCKEXACT=0: the page rule only (the A/B).
    bool blockExactEnabled()
    {
        static const bool s_on = []()
        {
            const char *value = std::getenv("PS2X_GPU_BLOCKEXACT");
            return !(value != nullptr && value[0] == '0' && value[1] == 0);
        }();
        return s_on;
    }

    // PS2X_GPU_CLUTRECT=old: a CLUT read is the whole 16x16 palette whatever the texture format
    // (the A/B for session 20's exact CLUT rectangle).
    bool clutRectOld()
    {
        static const bool s_old = []()
        {
            const char *value = std::getenv("PS2X_GPU_CLUTRECT");
            return value != nullptr && std::strcmp(value, "old") == 0;
        }();
        return s_old;
    }

    // Pages a TEXTURE reads (session 16, 4 #149). A texture that fits inside one page touches only
    // the blocks the GS block arrangement puts under its w x h corner, all at TBP0 + table[...]:
    // an 8-bit 64x32 texture at block 6736 uses blocks 6736..6743, all in page 210 - but
    // pageSpan's "+1 page when TBP0 is not page-aligned" made it reach page 211, the render target
    // there, and cost a GL readback per use (~1,300 per 2 s). Bigger textures keep pageSpan.
    void texturePages(uint32_t tbp0, uint32_t tbw, uint8_t psm, uint32_t w, uint32_t h, uint32_t &first, uint32_t &last)
    {
        // Block arrangement within a page: 8x4 blocks (CT32/CT24/T8 and the H formats) or 4x8
        // (CT16/T4). Index [row][col] -> block number 0..31.
        static constexpr uint8_t kWide[4][8] = {{0, 1, 4, 5, 16, 17, 20, 21},
                                                {2, 3, 6, 7, 18, 19, 22, 23},
                                                {8, 9, 12, 13, 24, 25, 28, 29},
                                                {10, 11, 14, 15, 26, 27, 30, 31}};
        static constexpr uint8_t kTall[8][4] = {{0, 2, 8, 10}, {1, 3, 9, 11}, {4, 6, 12, 14}, {5, 7, 13, 15},
                                                {16, 18, 24, 26}, {17, 19, 25, 27}, {20, 22, 28, 30}, {21, 23, 29, 31}};
        uint32_t pw = 64u, ph = 32u;
        pageDims(psm, pw, ph);
        const bool tall = psm == GS_PSM_CT16 || psm == GS_PSM_CT16S || psm == GS_PSM_T4 || psm == GS_PSM_Z16 ||
                          psm == GS_PSM_Z16S;
        if (w > pw || h > ph)
        {
            pageSpan(tbp0, tbw, psm, h, first, last);
            return;
        }
        const uint32_t cols = tall ? 4u : 8u, rows = tall ? 8u : 4u;
        const uint32_t bw = pw / cols, bh = ph / rows; // block size in pixels for this format
        const uint32_t usedCols = std::min(cols, (w + bw - 1u) / bw);
        const uint32_t usedRows = std::min(rows, (h + bh - 1u) / bh);
        uint32_t maxBlock = 0u;
        for (uint32_t r = 0; r < usedRows; ++r)
            for (uint32_t c = 0; c < usedCols; ++c)
                maxBlock = std::max<uint32_t>(maxBlock, tall ? kTall[r][c] : kWide[r][c]);
        first = (tbp0 / 32u) % kPageCount;
        last = std::min<uint32_t>(((tbp0 + maxBlock) / 32u) % kPageCount + 1u, kPageCount);
        if (last <= first)
            last = std::min<uint32_t>(first + 1u, kPageCount);
    }

    uint32_t zMaxFor(uint8_t zpsm)
    {
        switch (zpsm)
        {
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
            return 0xFFFFu;
        case GS_PSM_Z24:
            return 0xFFFFFFu;
        default:
            return 0xFFFFFFFFu;
        }
    }

    const char *kVertexShader = R"(#version 330 core
layout(location = 0) in vec3 aPos;    // target pixels x, y; GS integer depth z
layout(location = 1) in vec4 aColor;  // 0..255
layout(location = 2) in vec3 aTex;    // s, t, q  - or u, v in texels and 1 when FST
layout(location = 3) in float aFog;   // 0..255
uniform vec2 uTargetSize;
out vec4 vColor;
out vec3 vTex;
out float vFog;
out float vZ;
void main()
{
    // Sample at pixel centres, as the CPU reference does (DrawTriangle's px = x + 0.5, py = y + 0.5)
    // and as GL does natively - so no offset. An earlier +0.5 shift, reasoned from "the GS samples
    // at integer coordinates", put every edge half a pixel off the reference (4 #137).
    vec2 ndc = (aPos.xy / uTargetSize) * 2.0 - 1.0;
    gl_Position = vec4(ndc, 0.0, 1.0);
    vColor = aColor;
    vTex = aTex;
    vFog = aFog;
    vZ = aPos.z;
}
)";

    // All colour maths in GS integer units (0..255, alpha 0x80 = 1.0) with the GS's truncating
    // shifts, so the output matches the CPU rasterizer rather than a float approximation of it.
    const char *kFragmentShader = R"(#version 330 core
in vec4 vColor;
in vec3 vTex;
in float vFog;
in float vZ;
uniform int uTextured;
uniform int uFst;
uniform int uTfx;
uniform int uTcc;
uniform int uFog;
uniform int uAte;
uniform int uAtst;
uniform int uAref;
uniform int uAfailPass;
uniform int uFba;
uniform int uTarget16;
uniform int uBlend;
uniform int uWrapManual;
uniform ivec4 uWrapU;   // mode, min, max, size
uniform ivec4 uWrapV;
uniform vec2 uTexSize;
uniform vec3 uFogCol;
uniform float uZMax;
uniform sampler2D uTexture;
uniform int uRtt;          // 0 decoded texture; 1 CT32 / 2 CT24 / 3 CT16 GL render target, raw bytes
uniform vec2 uSampleSize;  // that target's size in GS texels
uniform ivec3 uTexa;       // TA0, TA1, AEM
layout(location = 0, index = 0) out vec4 oColor;   // what the target stores: raw PS2 bytes / 255
layout(location = 0, index = 1) out vec4 oFactor;  // .a = As / 128, the GS blend coefficient

int wrapCoord(int c, ivec4 w)
{
    if (w.x == 0) return c & (w.w - 1);
    if (w.x == 1) return clamp(c, 0, w.w - 1);
    if (w.x == 2) return clamp(c, w.y, w.z);
    return (c & w.y) | w.z;
}

bool alphaPasses(int a)
{
    if (uAtst == 0) return false;
    if (uAtst == 1) return true;
    if (uAtst == 2) return a < uAref;
    if (uAtst == 3) return a <= uAref;
    if (uAtst == 4) return a == uAref;
    if (uAtst == 5) return a >= uAref;
    if (uAtst == 6) return a > uAref;
    return a != uAref;
}

void main()
{
    vec4 c = floor(vColor + vec4(0.5));
    if (uTextured != 0)
    {
        vec2 st = (uFst != 0) ? vTex.xy : (vTex.xy / vTex.z) * uTexSize;
        vec4 t;
        if (uWrapManual != 0)
        {
            ivec2 tc = ivec2(floor(st));
            tc.x = wrapCoord(tc.x, uWrapU);
            tc.y = wrapCoord(tc.y, uWrapV);
            t = texelFetch(uTexture, tc, 0);
        }
        else if (uRtt != 0)
        {
            // A render target sampled in place: keep to the texture's own size (repeat or clamp),
            // then address the (larger, possibly upscaled) target.
            vec2 s = st;
            s.x = uWrapU.x == 0 ? mod(s.x, uTexSize.x) : clamp(s.x, 0.5, uTexSize.x - 0.5);
            s.y = uWrapV.x == 0 ? mod(s.y, uTexSize.y) : clamp(s.y, 0.5, uTexSize.y - 0.5);
            t = texture(uTexture, s / uSampleSize);
        }
        else
        {
            t = texture(uTexture, st / uTexSize);
        }
        if (uRtt == 3)
        {
            // CT16 (RGB5_A1): each 5-bit channel expands as v << 3 = (v / 31) * 248 - linear, so it
            // commutes with filtering; the A bit picks TA1 or TA0 (AEM: RGB 0 and A 0 -> 0).
            vec3 rgb = floor(t.rgb * 248.0 + vec3(0.5));
            float a = mix(float(uTexa.x), float(uTexa.y), t.a);
            if (uTexa.z != 0 && t.a < 0.5 && rgb == vec3(0.0))
                a = 0.0;
            t = vec4(rgb, floor(a + 0.5));
        }
        else if (uRtt == 2)
        {
            t = floor(t * 255.0 + vec4(0.5));
            t.a = (uTexa.z != 0 && t.rgb == vec3(0.0)) ? 0.0 : float(uTexa.x);
        }
        else
            t = floor(t * 255.0 + vec4(0.5));
        if (uTfx == 0)
        {
            c.rgb = floor(t.rgb * c.rgb / 128.0);
            if (uTcc != 0) c.a = floor(t.a * c.a / 128.0);
        }
        else if (uTfx == 1)
        {
            c.rgb = t.rgb;
            if (uTcc != 0) c.a = t.a;
        }
        else if (uTfx == 2)
        {
            c.rgb = floor(t.rgb * c.rgb / 128.0) + c.a;
            if (uTcc != 0) c.a = t.a + c.a;
        }
        else
        {
            c.rgb = floor(t.rgb * c.rgb / 128.0) + c.a;
            if (uTcc != 0) c.a = t.a;
        }
        c = min(c, vec4(255.0));
    }
    if (uFog != 0)
    {
        float f = floor(vFog + 0.5);
        c.rgb = floor((f * c.rgb + (255.0 - f) * uFogCol) / 256.0);
    }
    if (uAte != 0)
    {
        bool pass = alphaPasses(int(c.a));
        if (uAfailPass == 0 && !pass) discard;
        if (uAfailPass == 1 && pass) discard;
    }
    float stored = c.a;
    if (uFba != 0 && stored < 128.0) stored += 128.0;
    oColor = vec4(c.rgb, stored) / 255.0;
    // A 16-bit target keeps 5 bits a channel, and the GS gets there by truncating (c >> 3). GL
    // rounds when it converts to RGB5_A1, so an unblended write hands it the exact 5-bit value.
    // (A blended write is converted after the blend and keeps GL's rounding.)
    if (uTarget16 != 0 && uBlend == 0)
        oColor.rgb = floor(c.rgb / 8.0) / 31.0;
    oFactor = vec4(0.0, 0.0, 0.0, clamp(c.a / 128.0, 0.0, 1.0));
    gl_FragDepth = clamp(floor(vZ + 0.5), 0.0, uZMax) / uZMax;
}
)";

    // ---- presentation (session 16, 4 #149) ----------------------------------------------------
    // The display circuits, done where the pixels already are. GSCpuBackend::PresentFromLocalMemory
    // is the reference and this reproduces it bit for bit: the same 5-bit expansion of a PSMCT16
    // buffer ((v << 3) | (v >> 2)), the same merge `dst + trunc((src - dst) * factor / 255)`, CRT2
    // (unless SLBG) under CRT1 over BGCOLOR, alpha forced to 255 at the end. Output row r is FBO row
    // r, the same orientation the targets use, so raylib draws it the right way up.
    const char *kPresentVertexShader = R"(#version 330 core
void main()
{
    vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";

    const char *kPresentFragmentShader = R"(#version 330 core
uniform sampler2D uCrt1;
uniform sampler2D uCrt2;
uniform ivec4 uCrt1Rect;    // origin x, origin y, width, height
uniform ivec4 uCrt2Rect;
uniform ivec3 uMode;        // valid1, valid2, merge
uniform ivec2 uFormat;      // per circuit: 0 = 32-bit, 1 = 24-bit, 2 = 16-bit
uniform ivec4 uPmode;       // mmod, alp, slbg, unused
uniform ivec3 uBg;
uniform int uScale;         // internal resolution: output and targets are uScale x the GS grid
out vec4 oColor;

ivec4 fetch(sampler2D s, ivec2 p, int format)
{
    vec4 c = texelFetch(s, p, 0);
    if (format == 2)
    {
        ivec3 v = ivec3(round(c.rgb * 31.0));
        return ivec4((v << 3) | (v >> 2), c.a > 0.5 ? 128 : 0);
    }
    ivec4 b = ivec4(round(c * 255.0));
    if (format == 1)
        b.a = 255;
    return b;
}

int blendChannel(int src, int dst, int factor)
{
    int prod = (src - dst) * factor;
    int q = prod >= 0 ? prod / 255 : -((-prod) / 255);   // C++'s truncation toward zero
    return clamp(dst + q, 0, 255);
}

void main()
{
    ivec2 p = ivec2(gl_FragCoord.xy);   // output pixel (uScale x)
    ivec2 g = p / uScale;               // the GS display pixel it belongs to
    ivec3 rgb = ivec3(0);
    if (uMode.z != 0)
    {
        rgb = uBg;
        if (uPmode.z == 0 && g.x < uCrt2Rect.z && g.y < uCrt2Rect.w)
            rgb = fetch(uCrt2, uCrt2Rect.xy * uScale + p, uFormat.y).rgb;
        if (g.x < uCrt1Rect.z && g.y < uCrt1Rect.w)
        {
            ivec4 s = fetch(uCrt1, uCrt1Rect.xy * uScale + p, uFormat.x);
            int factor = uPmode.x != 0 ? uPmode.y : min(255, s.a * 2);
            rgb = ivec3(blendChannel(s.r, rgb.r, factor), blendChannel(s.g, rgb.g, factor),
                        blendChannel(s.b, rgb.b, factor));
        }
    }
    else if (uMode.x != 0)
        rgb = fetch(uCrt1, uCrt1Rect.xy * uScale + p, uFormat.x).rgb;
    else
        rgb = fetch(uCrt2, uCrt2Rect.xy * uScale + p, uFormat.y).rgb;
    oColor = vec4(vec3(rgb) / 255.0, 1.0);
}
)";

    struct Vertex
    {
        float x, y, z;
        uint8_t r, g, b, a;
        float s, t, q;
        float fog;
    };
    static_assert(sizeof(Vertex) == 32, "vertex layout is shared with the attribute pointers");

    // Everything that decides GL state for a draw. Compared with memcmp, so it is always zeroed
    // before being filled.
    struct DrawState
    {
        int32_t target;
        int32_t depth;
        uint32_t texture; // GL name, 0 = untextured
        uint16_t texW, texH;
        uint16_t sx0, sx1, sy0, sy1;
        uint8_t filter, wrapManual, wrapModeU, wrapModeV;
        uint16_t wrapMinU, wrapMaxU, wrapMinV, wrapMaxV;
        uint8_t tfx, tcc, fst, fog;
        uint8_t fogR, fogG, fogB;
        uint8_t abe, blendA, blendB, blendC, blendD, fix;
        uint8_t ate, atst, aref, afail;
        uint8_t zte, ztst, zmask, fba;
        uint8_t colorMask; // bit 0 R .. bit 3 A
        // GPU render-to-texture (session 18): the texture IS a GL render target, sampled in place.
        // 0 = a decoded texture; 1 CT32, 2 CT24, 3 CT16 - the target's format, converted in the shader.
        uint8_t rtt;
        uint8_t ta0, ta1;  // TEXA, for the CT24/CT16 conversion
        uint8_t aem;
        uint16_t sampW, sampH; // the sampled target's size in GS texels
        uint32_t zMax;
        uint32_t rttTarget; // the sampled target's index + 1 (0 = none): its stale rows, per draw
    };

    struct DrawItem
    {
        DrawState state;
        GLenum mode;
        uint32_t first;
        uint32_t count;
    };

    // PS2X_GPU_BREAK_STATS=1 (diag, session 35): what ended each draw item - every 2 s, how many new
    // items had each kind of difference from the one before (several kinds can count for one item).
    bool breakStatsOn()
    {
        static const bool s_on = []()
        {
            const char *value = std::getenv("PS2X_GPU_BREAK_STATS");
            return value != nullptr && *value == '1';
        }();
        return s_on;
    }
    enum BreakKind
    {
        kBreakMode, kBreakTarget, kBreakTexture, kBreakScissor, kBreakWrap, kBreakTfx, kBreakBlend, kBreakAlpha,
        kBreakZ, kBreakColorMask, kBreakZMax, kBreakRtt, kBreakItems, kBreakKinds
    };
    uint64_t g_breaks[kBreakKinds] = {};
    std::chrono::steady_clock::time_point g_breaksAt = std::chrono::steady_clock::now();

    void noteBreak(const DrawItem &prev, const DrawState &s, GLenum mode)
    {
        const DrawState &a = prev.state;
        ++g_breaks[kBreakItems];
        g_breaks[kBreakMode] += prev.mode != mode;
        g_breaks[kBreakTarget] += a.target != s.target || a.depth != s.depth;
        g_breaks[kBreakTexture] += a.texture != s.texture || a.texW != s.texW || a.texH != s.texH || a.filter != s.filter;
        g_breaks[kBreakScissor] += a.sx0 != s.sx0 || a.sx1 != s.sx1 || a.sy0 != s.sy0 || a.sy1 != s.sy1;
        g_breaks[kBreakWrap] += a.wrapManual != s.wrapManual || a.wrapModeU != s.wrapModeU || a.wrapModeV != s.wrapModeV ||
                                a.wrapMinU != s.wrapMinU || a.wrapMaxU != s.wrapMaxU || a.wrapMinV != s.wrapMinV ||
                                a.wrapMaxV != s.wrapMaxV;
        g_breaks[kBreakTfx] += a.tfx != s.tfx || a.tcc != s.tcc || a.fst != s.fst || a.fog != s.fog || a.fogR != s.fogR ||
                               a.fogG != s.fogG || a.fogB != s.fogB;
        g_breaks[kBreakBlend] += a.abe != s.abe || a.blendA != s.blendA || a.blendB != s.blendB || a.blendC != s.blendC ||
                                 a.blendD != s.blendD || a.fix != s.fix;
        g_breaks[kBreakAlpha] += a.ate != s.ate || a.atst != s.atst || a.aref != s.aref || a.afail != s.afail;
        g_breaks[kBreakZ] += a.zte != s.zte || a.ztst != s.ztst || a.zmask != s.zmask || a.fba != s.fba;
        g_breaks[kBreakColorMask] += a.colorMask != s.colorMask;
        g_breaks[kBreakZMax] += a.zMax != s.zMax;
        g_breaks[kBreakRtt] += a.rtt != s.rtt || a.ta0 != s.ta0 || a.ta1 != s.ta1 || a.aem != s.aem || a.sampW != s.sampW ||
                               a.sampH != s.sampH || a.rttTarget != s.rttTarget;
        const auto now = std::chrono::steady_clock::now();
        if (now - g_breaksAt < std::chrono::seconds(2))
            return;
        g_breaksAt = now;
        std::fprintf(stderr, "[gpu-breaks] %llu new items: mode %llu target %llu texture %llu scissor %llu wrap %llu tfx %llu blend %llu "
                             "alpha %llu z %llu colormask %llu zmax %llu rtt %llu\n",
                     (unsigned long long)g_breaks[kBreakItems], (unsigned long long)g_breaks[kBreakMode],
                     (unsigned long long)g_breaks[kBreakTarget], (unsigned long long)g_breaks[kBreakTexture],
                     (unsigned long long)g_breaks[kBreakScissor], (unsigned long long)g_breaks[kBreakWrap],
                     (unsigned long long)g_breaks[kBreakTfx], (unsigned long long)g_breaks[kBreakBlend],
                     (unsigned long long)g_breaks[kBreakAlpha], (unsigned long long)g_breaks[kBreakZ],
                     (unsigned long long)g_breaks[kBreakColorMask], (unsigned long long)g_breaks[kBreakZMax],
                     (unsigned long long)g_breaks[kBreakRtt]);
        for (uint64_t &n : g_breaks)
            n = 0;
    }

    struct TexKey
    {
        uint64_t a;
        uint64_t b;
        bool operator==(const TexKey &o) const { return a == o.a && b == o.b; }
    };
    struct TexKeyHash
    {
        size_t operator()(const TexKey &k) const { return std::hash<uint64_t>()(k.a * 0x9E3779B97F4A7C15ull ^ k.b); }
    };

    struct GpuStats
    {
        uint64_t prims = 0, items = 0, segments = 0, drawCalls = 0;
        uint64_t texDecodes = 0, texTexels = 0, writebacks = 0, writebackPixels = 0, uploads = 0;
        uint64_t targetUploads = 0, transfers = 0, clears = 0, clearFallbacks = 0;
        uint64_t unsupportedBlend = 0, partialFbmsk = 0, pabe = 0, date = 0, destAlphaFactor = 0;
        uint64_t colclampWrap = 0, lines = 0, points = 0, regionWrap = 0, droppedNoGl = 0;
        uint64_t backpressureWaits = 0, syncWaits = 0;
        uint64_t gpuPresents = 0, cpuPresents = 0, staleRefreshes = 0, rttDirect = 0, wbAvoided = 0;
        uint64_t seedsApplied = 0;
        uint64_t seededInPlace = 0; // session 29: uploads into a target's clean blocks, re-seeded there
        // Session 33: re-decodes skipped (the source bytes matched a ring slot), and with
        // PS2X_GPU_TEX_HASH_VERIFY the hits whose decode came out different (must stay 0).
        uint64_t texHashHits = 0, texHashTexels = 0, texHashBad = 0;
        double texDecodeMs = 0.0; // CPU time in the decodes themselves
        // Writebacks by cause (diag): 0 other, 1 stale refresh, 2 texture, 3 CLUT, 4 transfer
        // source, 5 transfer destination, 6 local write over drawn rows, 7 masked clear, 8 all.
        uint64_t wbBy[9] = {};
        double execMs = 0.0;
        // Executions per window, how many had nothing recorded, their time, the longest one.
        uint64_t execCalls = 0, execEmpty = 0;
        double execEmptyMs = 0.0, execMaxMs = 0.0;
    };
}

struct GSGpuBackend::Impl
{
    GSCpuBackend cpu;
    uint8_t *vram = nullptr;
    uint32_t vramSize = 0;

    // ---------------- recording (GameThread) ----------------
    enum Kind : uint32_t { kDraw = 0u, kTransfer = 1u, kUpload = 2u, kClear = 3u, kReset = 4u };
    // Session 32: a primitive as recorded - its vertices and the index of its GS state, which is
    // stored once per change (`states`). Every primitive used to carry its own 184-byte copy of the
    // state (a 312-byte record, ~7.8 MB a frame written by the GIF worker and read back here, and
    // compared byte for byte per primitive): 128 bytes now, and the same state is an index compare.
    struct RecordedPrim
    {
        std::array<GSVertex, 3> vertices;
        uint8_t vertexCount;
        uint32_t state;
    };
    // What addPrimitive reads, whichever way it was recorded.
    struct PrimView
    {
        const std::array<GSVertex, 3> &vertices;
        uint8_t vertexCount;
        const GSDrawState &state;
    };
    struct CommandList
    {
        std::vector<RecordedPrim> draws;
        std::vector<GSDrawState> states;
        std::vector<GSTransferCommand> transfers;
        std::vector<std::vector<uint8_t>> uploads;
        std::vector<std::pair<GSContext, uint32_t>> clears;
        std::vector<uint32_t> order; // kind << 28 | index
        void reset()
        {
            draws.clear();
            states.clear();
            transfers.clear();
            uploads.clear();
            clears.clear();
            order.clear();
        }
    };
    std::mutex recMutex;
    std::condition_variable recCv;
    CommandList recording;
    CommandList executing; // main thread only
    uint64_t syncRequested = 0; // guarded by recMutex
    uint64_t syncServed = 0;    // guarded by recMutex
    // Set (under recMutex) while the main thread is blocked on GS::m_stateMutex. The producer holds
    // that mutex for a whole GIF packet, so a back-pressure wait in Submit would then wait for a
    // main thread that is waiting for it - with the EE in vif1Sync behind both (AMPLITUDE_RECOMP.md
    // 4 #145). While it is set, Submit runs past its cap instead.
    bool hostWantsGsLock = false;
    std::atomic<bool> mainThreadKnown{false};
    std::thread::id mainThread{};
    std::atomic<bool> allTargetsCpuDirty{false};
    std::mutex execMutex; // one executor at a time (pump vs an inline sync before GL exists)

    // ---------------- execution (main thread) ----------------
    bool glTried = false;
    bool glReady = false;
    GLuint program = 0, vao = 0, vbo = 0;
    // Session 32: what applyState last gave the driver (valid within a segment - see endSegment),
    // the program's uniform values (they live in the program object: valid while it lives), and a
    // sampler object per filter / wrap combination (no glTexParameteri per draw).
    struct GlShadow
    {
        GLint scissor[4] = {};
        bool depthTest = false, blend = false;
        GLenum depthFunc = 0, eq = 0, src = 0, dst = 0;
        bool depthMask = false;
        uint8_t colorMask = 0;
        float blendAlpha = -1.0f;
        GLuint texture = 0, sampler = 0;
        // Whether the depth / blend / texture values above are what GL has: a full send skips
        // the ones its own draw does not use, so they are unknown until the next draw that does.
        bool depthKnown = false, blendKnown = false, textureKnown = false;
    } shadow;
    bool shadowValid = false;
    struct UniformSlot
    {
        bool valid = false;
        int32_t v[4] = {};
    };
    UniformSlot uniformCache[64];
    GLuint samplers[8] = {};
    static bool stateCacheOn()
    {
        static const bool s_on = []()
        {
            const char *value = std::getenv("PS2X_GPU_STATE_CACHE");
            return !(value != nullptr && *value == '0');
        }();
        return s_on;
    }
    // A uniform set only when its value changed (ints and float bits compared as words).
    bool uniformChanged(GLint loc, const int32_t *v, int count)
    {
        if (loc < 0)
            return false;
        if (loc >= 64 || !stateCacheOn())
            return true;
        UniformSlot &slot = uniformCache[loc];
        if (slot.valid && std::memcmp(slot.v, v, sizeof(int32_t) * static_cast<size_t>(count)) == 0)
            return false;
        std::memcpy(slot.v, v, sizeof(int32_t) * static_cast<size_t>(count));
        slot.valid = true;
        return true;
    }
    void u1i(GLint loc, int a)
    {
        const int32_t v[1] = {a};
        if (uniformChanged(loc, v, 1))
            glUniform1i(loc, a);
    }
    void u3i(GLint loc, int a, int b, int c)
    {
        const int32_t v[3] = {a, b, c};
        if (uniformChanged(loc, v, 3))
            glUniform3i(loc, a, b, c);
    }
    void u4i(GLint loc, int a, int b, int c, int d)
    {
        const int32_t v[4] = {a, b, c, d};
        if (uniformChanged(loc, v, 4))
            glUniform4i(loc, a, b, c, d);
    }
    void u1f(GLint loc, float a)
    {
        int32_t v[1];
        std::memcpy(v, &a, 4);
        if (uniformChanged(loc, v, 1))
            glUniform1f(loc, a);
    }
    void u2f(GLint loc, float a, float b)
    {
        const float f[2] = {a, b};
        int32_t v[2];
        std::memcpy(v, f, 8);
        if (uniformChanged(loc, v, 2))
            glUniform2f(loc, a, b);
    }
    void u3f(GLint loc, float a, float b, float c)
    {
        const float f[3] = {a, b, c};
        int32_t v[3];
        std::memcpy(v, f, 12);
        if (uniformChanged(loc, v, 3))
            glUniform3f(loc, a, b, c);
    }
    GLint uTargetSize = -1, uTextured = -1, uFst = -1, uTfx = -1, uTcc = -1, uFog = -1;
    GLint uAte = -1, uAtst = -1, uAref = -1, uAfailPass = -1, uFba = -1, uWrapManual = -1;
    GLint uTarget16 = -1, uBlend = -1;
    GLint uWrapU = -1, uWrapV = -1, uTexSize = -1, uFogCol = -1, uZMax = -1, uTexture = -1;
    GLint uRtt = -1, uSampleSize = -1, uTexa = -1;

    struct Target
    {
        uint32_t fbp = 0, fbw = 0;
        uint8_t psm = 0;
        uint32_t width = 0, height = 0;
        GLuint tex = 0;
        GLuint readFbo = 0;
        bool gpuDirty = false;
        bool cpuDirty = false;
        uint32_t dx0 = 0xFFFFFFFFu, dy0 = 0xFFFFFFFFu, dx1 = 0, dy1 = 0;
        uint32_t usedRows = 0;
        // Rows [0, drawnRows) have ever been drawn or cleared on the GPU. Local-memory writes
        // below that only make the GL copy's UNDRAWN rows stale (staleBelow), which matters only
        // if a later draw or the display reaches into them (4 #149).
        uint32_t drawnRows = 0;
        bool staleBelow = false;
        // Session 30: the first row those writes reached (page-granular, so a lower bound) - rows
        // between drawnRows and this still hold what was seeded and are current.
        uint32_t staleFromRow = 0xFFFFFFFFu;
        // Session 30: cells re-seeded from local memory when the target is next used (drawn into,
        // sampled, cleared or shown) - see seedUploadInPlace. Never overlap the GPU-dirty rect.
        std::vector<std::array<uint32_t, 4>> pendingSeeds;
    };
    std::vector<Target> targets;
    // Internal-resolution factor every GL target, depth buffer and the presentation texture is
    // allocated at (g_requestedScale, applied between executions by applyRequestedScale).
    uint32_t scale = 1u;
    // A native-size RGBA8 texture + FBO: the other end of the scaled blits (writeback, upload).
    GLuint stageTex = 0, stageFbo = 0;
    uint32_t stageW = 0, stageH = 0;
    struct DepthBuffer
    {
        uint32_t zbp = 0, width = 0, height = 0;
        GLuint tex = 0;
    };
    std::vector<DepthBuffer> depths;
    std::unordered_map<uint64_t, GLuint> fbos;
    // Session 30: a texture the game rewrites while queued frames may still sample it is uploaded
    // into another GL texture of a small ring (see resolveTexture) - `tex` is the current one.
    static constexpr uint32_t kTexRing = 4u;
    static constexpr uint64_t kTexBusyFrames = 3u; // sampled within this many presents: maybe in flight
    struct TexEntry
    {
        GLuint tex = 0;
        uint64_t gen = 0;
        uint32_t w = 0, h = 0;
        uint32_t page0 = 0, page1 = 0, clut0 = 0, clut1 = 0;
        uint64_t lastUse = 0; // texFrame of the last draw that sampled it (session 30)
        GLuint ring[kTexRing] = {};
        uint64_t ringUse[kTexRing] = {};
        uint32_t ringCount = 0, cur = 0;
        // Session 33: the hash of the GS memory each slot's decode read (0 = unknown), and with
        // PS2X_GPU_TEX_HASH_VERIFY the hash of what it decoded to.
        uint64_t ringSrc[kTexRing] = {};
        uint64_t ringOut[kTexRing] = {};
    };
    std::unordered_map<TexKey, TexEntry, TexKeyHash> textures;
    // Presents so far, and when the cache was last swept (evictUnusedTextures).
    uint64_t texFrame = 0, texSweepFrame = 0;
    std::array<uint64_t, kPageCount> pageGen{};
    uint64_t genCounter = 1;

    std::vector<Vertex> verts;
    std::vector<DrawItem> items;
    std::vector<uint32_t> scratch;

    // The last draw state resolved, and the GS state it came from: consecutive primitives almost
    // always share state, and resolving it is the expensive part of recording a vertex.
    GSDrawState lastGsState{};
    bool haveLastGsState = false;
    uint64_t lastStateKey = ~0ull;  // session 32: (execution serial << 32) | state index of lastGsState
    uint64_t executionSerial = 0;
    DrawState lastState{};

    // GL state actually applied, to skip redundant calls.
    bool appliedValid = false;
    DrawState applied{};
    GLuint appliedFbo = 0;
    int appliedPass = -1;

    // Transfer in progress (host->local), so its uploads know which pages they dirty.
    uint32_t uploadPage0 = 0, uploadPage1 = 0;
    GSTransferCommand uploadCommand{}; // and what it is (session 28: block-exact, PS2X_WB_TRACE)
    // Session 28: the GS blocks the transfer in progress writes, worked out once per transfer (one
    // transfer arrives as up to thousands of upload packets) and only when a target's pages overlap.
    uint64_t uploadSerial = 0, uploadBlocksSerial = ~0ull;
    bool uploadBlocksKnown = false;
    std::vector<uint32_t> uploadBlocks;
    uint64_t uploadsSparedWriteback = 0;

    GpuStats stats;
    // Session 32: what reportStats has reset so far - the capture reads running totals.
    GpuStats statsTotal;
    std::chrono::steady_clock::time_point lastStatsReport = std::chrono::steady_clock::now();

    // ======================================================================================
    bool glAvailable() const { return glad_glCreateShader != nullptr && glad_glBindFragDataLocationIndexed != nullptr; }

    GLuint compile(GLenum type, const char *source)
    {
        const GLuint shader = glCreateShader(type);
        glShaderSource(shader, 1, &source, nullptr);
        glCompileShader(shader);
        GLint ok = 0;
        glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
        if (!ok)
        {
            char log[2048] = {};
            glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
            std::fprintf(stderr, "[gpu] shader compile failed:\n%s\n", log);
            glDeleteShader(shader);
            return 0;
        }
        return shader;
    }

    bool ensureGl()
    {
        if (glTried)
            return glReady;
        glTried = true;
        if (!glAvailable())
        {
            std::fprintf(stderr, "[gpu] GL 3.3 entry points are not loaded; falling back to CPU rasterization\n");
            return false;
        }
        const GLuint vs = compile(GL_VERTEX_SHADER, kVertexShader);
        const GLuint fs = compile(GL_FRAGMENT_SHADER, kFragmentShader);
        if (!vs || !fs)
            return false;
        program = glCreateProgram();
        glAttachShader(program, vs);
        glAttachShader(program, fs);
        glBindFragDataLocationIndexed(program, 0, 0, "oColor");
        glBindFragDataLocationIndexed(program, 0, 1, "oFactor");
        glLinkProgram(program);
        glDeleteShader(vs);
        glDeleteShader(fs);
        GLint ok = 0;
        glGetProgramiv(program, GL_LINK_STATUS, &ok);
        if (!ok)
        {
            char log[2048] = {};
            glGetProgramInfoLog(program, sizeof(log), nullptr, log);
            std::fprintf(stderr, "[gpu] program link failed:\n%s\n", log);
            return false;
        }
        uTargetSize = glGetUniformLocation(program, "uTargetSize");
        uTextured = glGetUniformLocation(program, "uTextured");
        uFst = glGetUniformLocation(program, "uFst");
        uTfx = glGetUniformLocation(program, "uTfx");
        uTcc = glGetUniformLocation(program, "uTcc");
        uFog = glGetUniformLocation(program, "uFog");
        uAte = glGetUniformLocation(program, "uAte");
        uAtst = glGetUniformLocation(program, "uAtst");
        uAref = glGetUniformLocation(program, "uAref");
        uAfailPass = glGetUniformLocation(program, "uAfailPass");
        uFba = glGetUniformLocation(program, "uFba");
        uTarget16 = glGetUniformLocation(program, "uTarget16");
        uBlend = glGetUniformLocation(program, "uBlend");
        uWrapManual = glGetUniformLocation(program, "uWrapManual");
        uWrapU = glGetUniformLocation(program, "uWrapU");
        uWrapV = glGetUniformLocation(program, "uWrapV");
        uTexSize = glGetUniformLocation(program, "uTexSize");
        uFogCol = glGetUniformLocation(program, "uFogCol");
        uZMax = glGetUniformLocation(program, "uZMax");
        uTexture = glGetUniformLocation(program, "uTexture");
        uRtt = glGetUniformLocation(program, "uRtt");
        uSampleSize = glGetUniformLocation(program, "uSampleSize");
        uTexa = glGetUniformLocation(program, "uTexa");
        for (UniformSlot &slot : uniformCache)
            slot.valid = false;
        if (stateCacheOn() && glad_glGenSamplers != nullptr && glad_glBindSampler != nullptr)
        {
            glGenSamplers(8, samplers);
            for (int i = 0; i < 8; ++i)
            {
                const GLint filter = (i & 1) ? GL_LINEAR : GL_NEAREST;
                glSamplerParameteri(samplers[i], GL_TEXTURE_MIN_FILTER, filter);
                glSamplerParameteri(samplers[i], GL_TEXTURE_MAG_FILTER, filter);
                glSamplerParameteri(samplers[i], GL_TEXTURE_WRAP_S, (i & 2) ? GL_CLAMP_TO_EDGE : GL_REPEAT);
                glSamplerParameteri(samplers[i], GL_TEXTURE_WRAP_T, (i & 4) ? GL_CLAMP_TO_EDGE : GL_REPEAT);
            }
        }

        glGenVertexArrays(1, &vao);
        glGenBuffers(1, &vbo);
        glBindVertexArray(vao);
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(Vertex), reinterpret_cast<void *>(offsetof(Vertex, x)));
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1, 4, GL_UNSIGNED_BYTE, GL_FALSE, sizeof(Vertex), reinterpret_cast<void *>(offsetof(Vertex, r)));
        glEnableVertexAttribArray(2);
        glVertexAttribPointer(2, 3, GL_FLOAT, GL_FALSE, sizeof(Vertex), reinterpret_cast<void *>(offsetof(Vertex, s)));
        glEnableVertexAttribArray(3);
        glVertexAttribPointer(3, 1, GL_FLOAT, GL_FALSE, sizeof(Vertex), reinterpret_cast<void *>(offsetof(Vertex, fog)));
        glBindVertexArray(0);
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        glReady = true;
        std::fprintf(stderr, "[gpu] GL backend ready: %s / %s\n",
                     reinterpret_cast<const char *>(glGetString(GL_RENDERER)),
                     reinterpret_cast<const char *>(glGetString(GL_VERSION)));
        perfreport::setGpu(reinterpret_cast<const char *>(glGetString(GL_VENDOR)),
                           reinterpret_cast<const char *>(glGetString(GL_RENDERER)),
                           reinterpret_cast<const char *>(glGetString(GL_VERSION)));
        if (capture::enabled())
        {
            // Session 32: the GPU's own memory figures (NVIDIA / AMD extensions) and a few
            // extensions, once - a glGet can wait for a threaded driver, never per frame.
            std::string extras;
            GLint extensionCount = 0;
            glGetIntegerv(GL_NUM_EXTENSIONS, &extensionCount);
            bool nvx = false, ati = false;
            std::string listed;
            for (GLint i = 0; i < extensionCount && glad_glGetStringi != nullptr; ++i)
            {
                const char *name = reinterpret_cast<const char *>(glGetStringi(GL_EXTENSIONS, static_cast<GLuint>(i)));
                if (name == nullptr)
                    continue;
                nvx = nvx || std::strcmp(name, "GL_NVX_gpu_memory_info") == 0;
                ati = ati || std::strcmp(name, "GL_ATI_meminfo") == 0;
                for (const char *wanted : {"GL_ARB_buffer_storage", "GL_ARB_texture_barrier", "GL_ARB_clip_control",
                                           "GL_ARB_sparse_texture", "GL_KHR_debug", "GL_ARB_timer_query"})
                    if (std::strcmp(name, wanted) == 0)
                        listed += std::string(listed.empty() ? "" : " ") + name;
            }
            extras += "Extensions: " + std::to_string(extensionCount) + " (" + listed + ")\n";
            if (nvx)
            {
                GLint dedicated = 0, total = 0, available = 0, evictions = 0, evicted = 0;
                glGetIntegerv(0x9047, &dedicated); // GPU_MEMORY_INFO_DEDICATED_VIDMEM_NVX (KB)
                glGetIntegerv(0x9048, &total);     // ..._TOTAL_AVAILABLE_MEMORY_NVX
                glGetIntegerv(0x9049, &available); // ..._CURRENT_AVAILABLE_VIDMEM_NVX
                glGetIntegerv(0x904A, &evictions); // ..._EVICTION_COUNT_NVX
                glGetIntegerv(0x904B, &evicted);   // ..._EVICTED_MEMORY_NVX
                char line[256];
                std::snprintf(line, sizeof(line),
                              "NVIDIA memory: dedicated %d MB, total available %d MB, free now %d MB, evictions %d (%d MB)\n",
                              dedicated / 1024, total / 1024, available / 1024, evictions, evicted / 1024);
                extras += line;
            }
            if (ati)
            {
                GLint texture[4] = {};
                glGetIntegerv(0x87FC, texture); // TEXTURE_FREE_MEMORY_ATI (KB)
                char line[160];
                std::snprintf(line, sizeof(line), "AMD memory: %d MB free for textures (largest block %d MB)\n",
                              texture[0] / 1024, texture[1] / 1024);
                extras += line;
            }
            while (glGetError() != GL_NO_ERROR)
            {
            }
            capture::noteGl(reinterpret_cast<const char *>(glGetString(GL_VENDOR)),
                            reinterpret_cast<const char *>(glGetString(GL_RENDERER)),
                            reinterpret_cast<const char *>(glGetString(GL_VERSION)),
                            reinterpret_cast<const char *>(glGetString(GL_SHADING_LANGUAGE_VERSION)), extras);
        }
        return true;
    }

    // ---------------- page generations ----------------
    void bumpPages(uint32_t first, uint32_t last)
    {
        const uint64_t gen = ++genCounter;
        for (uint32_t p = first; p < last && p < kPageCount; ++p)
            pageGen[p] = gen;
    }
    uint64_t maxGen(uint32_t first, uint32_t last) const
    {
        uint64_t gen = 0;
        for (uint32_t p = first; p < last && p < kPageCount; ++p)
            gen = std::max(gen, pageGen[p]);
        return gen;
    }

    void targetPages(const Target &t, uint32_t &first, uint32_t &last) const
    {
        const uint32_t rows = std::max<uint32_t>(t.usedRows, std::max<uint32_t>(t.dy1, 1u));
        pageSpan(t.fbp * 32u, t.fbw, t.psm, rows, first, last);
    }

    // The pages holding rows [y0, y1) of a target - for what the GPU has actually DRAWN (its dirty
    // rectangle), not the up-to-512 rows an upload seeds (usedRows). Session 16, 4 #149: the
    // usedRows span made a 128x128 render target at fbp 395 claim 16 pages, so the ordinary 8-bit
    // textures stored below it looked like render-to-texture - ~1,800 needless GL readbacks and
    // re-decodes every 2 s, 83% of all of them.
    void rowPages(const Target &t, uint32_t y0, uint32_t y1, uint32_t &first, uint32_t &last) const
    {
        uint32_t pw = 64u, ph = 32u;
        pageDims(t.psm, pw, ph);
        const uint32_t pagesPerRow = std::max<uint32_t>(1u, (std::max<uint32_t>(t.fbw, 1u) * 64u) / pw);
        const uint32_t base = t.fbp % kPageCount;
        first = std::min<uint32_t>(base + (y0 / ph) * pagesPerRow, kPageCount);
        last = std::min<uint32_t>(base + ((std::max(y1, y0 + 1u) + ph - 1u) / ph) * pagesPerRow, kPageCount);
    }
    // The first row of a target that a page holds (0 for a page at or before its base).
    uint32_t firstRowOfPage(const Target &t, uint32_t page) const
    {
        uint32_t pw = 64u, ph = 32u;
        pageDims(t.psm, pw, ph);
        const uint32_t pagesPerRow = std::max<uint32_t>(1u, (std::max<uint32_t>(t.fbw, 1u) * 64u) / pw);
        const uint32_t base = t.fbp % kPageCount;
        return page <= base ? 0u : ((page - base) / pagesPerRow) * ph;
    }
    void dirtyPages(const Target &t, uint32_t &first, uint32_t &last) const
    {
        if (oldPageRules())
        {
            targetPages(t, first, last);
            return;
        }
        rowPages(t, t.dy0, t.dy1, first, last);
    }
    // PS2X_GPU_PAGES=old: the pre-#149 page rules (usedRows spans, pageSpan for textures, eager
    // cpuDirty on any transfer in the 512-row span) - the A/B for the fidelity check.
    static bool oldPageRules()
    {
        static const bool s_old = []()
        {
            const char *value = std::getenv("PS2X_GPU_PAGES");
            return value != nullptr && std::strcmp(value, "old") == 0;
        }();
        return s_old;
    }

    // ---------------- targets ----------------
    int32_t ensureTarget(uint32_t fbp, uint32_t fbw, uint8_t psm)
    {
        const uint32_t bw = std::max<uint32_t>(fbw, 1u);
        for (size_t i = 0; i < targets.size(); ++i)
            if (targets[i].fbp == fbp && targets[i].fbw == bw && targets[i].psm == psm)
                return static_cast<int32_t>(i);
        Target t;
        t.fbp = fbp;
        t.fbw = bw;
        t.psm = psm;
        t.width = bw * 64u;
        t.height = targetsStartFull() ? kTargetHeight : kTargetInitialHeight;
        glGenTextures(1, &t.tex);
        glBindTexture(GL_TEXTURE_2D, t.tex);
        // A PSMCT16 target is 5:5:5:1 on the GS. Rendering it into RGB5_A1 makes every blend read
        // back a quantised destination, as the GS does; in RGBA8 the extra precision accumulated
        // over stacked additive layers and the picture came out ~5-8 levels too bright (4 #137).
        const GLenum internalFormat = isPsm16(psm) ? GL_RGB5_A1 : GL_RGBA8;
        glTexImage2D(GL_TEXTURE_2D, 0, internalFormat, static_cast<GLsizei>(t.width * scale),
                     static_cast<GLsizei>(t.height * scale), 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glGenFramebuffers(1, &t.readFbo);
        glBindFramebuffer(GL_FRAMEBUFFER, t.readFbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t.tex, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        appliedFbo = 0xFFFFFFFFu;
        t.cpuDirty = true; // seed it from local memory before the first draw
        targets.push_back(t);
        std::fprintf(stderr, "[gpu] target fbp=%u fbw=%u psm=0x%X (%ux%u, x%u)\n", fbp, bw, psm, t.width, t.height, scale);
        return static_cast<int32_t>(targets.size() - 1u);
    }

    int32_t ensureDepth(uint32_t zbp, uint32_t width, uint32_t height)
    {
        for (size_t i = 0; i < depths.size(); ++i)
            if (depths[i].zbp == zbp && depths[i].width == width && depths[i].height == height)
                return static_cast<int32_t>(i);
        DepthBuffer d;
        d.zbp = zbp;
        d.width = width;
        d.height = height;
        glGenTextures(1, &d.tex);
        glBindTexture(GL_TEXTURE_2D, d.tex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT32F, static_cast<GLsizei>(width * scale),
                     static_cast<GLsizei>(height * scale), 0, GL_DEPTH_COMPONENT, GL_FLOAT, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        depths.push_back(d);
        return static_cast<int32_t>(depths.size() - 1u);
    }

    GLuint fboFor(int32_t target, int32_t depth)
    {
        const uint64_t key = (static_cast<uint64_t>(static_cast<uint32_t>(target)) << 32) | static_cast<uint32_t>(depth + 1);
        auto it = fbos.find(key);
        if (it != fbos.end())
            return it->second;
        GLuint fbo = 0;
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, targets[target].tex, 0);
        if (depth >= 0)
        {
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, depths[depth].tex, 0);
            // A fresh depth buffer starts at 0, which is "farthest" for the GS's greater-passes test.
            glDepthMask(GL_TRUE);
            glClearDepth(0.0);
            glClear(GL_DEPTH_BUFFER_BIT);
        }
        const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        if (status != GL_FRAMEBUFFER_COMPLETE)
            std::fprintf(stderr, "[gpu] framebuffer incomplete (0x%X) for target %d depth %d\n", status, target, depth);
        fbos.emplace(key, fbo);
        appliedValid = false;
        appliedFbo = 0xFFFFFFFFu;
        return fbo;
    }

    void markDirty(Target &t, int x0, int y0, int x1, int y1)
    {
        x0 = std::max(x0, 0);
        y0 = std::max(y0, 0);
        x1 = std::min(x1, static_cast<int>(t.width));
        y1 = std::min(y1, static_cast<int>(t.height));
        if (x1 <= x0 || y1 <= y0)
            return;
        t.gpuDirty = true;
        t.dx0 = std::min<uint32_t>(t.dx0, static_cast<uint32_t>(x0));
        t.dy0 = std::min<uint32_t>(t.dy0, static_cast<uint32_t>(y0));
        t.dx1 = std::max<uint32_t>(t.dx1, static_cast<uint32_t>(x1));
        t.dy1 = std::max<uint32_t>(t.dy1, static_cast<uint32_t>(y1));
        t.usedRows = std::max<uint32_t>(t.usedRows, static_cast<uint32_t>(y1));
        t.drawnRows = std::max<uint32_t>(t.drawnRows, static_cast<uint32_t>(y1));
    }

    // Before drawing rows [0, y1) of a target, or displaying them: if local memory changed rows the
    // GPU had not drawn yet (staleBelow) and this reaches into them, re-seed the GL copy - after
    // bringing back what only the GPU holds. Called before the draw is recorded into a segment.
    void refreshStaleRows(Target &t, uint32_t y1)
    {
        if (!t.staleBelow || y1 <= t.drawnRows || (y1 <= t.staleFromRow && !oldRttStaleRows()))
            return;
        static const bool s_trace = []()
        {
            const char *value = std::getenv("PS2X_CATCHUP_TRACE");
            return value != nullptr && *value != 0 && *value != '0';
        }();
        const auto r0 = std::chrono::steady_clock::now();
        endSegment();
        wbReason = 1;
        writeback(t);
        uploadTarget(t);
        t.staleBelow = false;
        t.staleFromRow = 0xFFFFFFFFu;
        stats.staleRefreshes++;
        if (s_trace)
            std::fprintf(stderr, "[gs-stale] %.2f ms: fbp=%u fbw=%u psm=0x%X rows to %u, drawn %u\n",
                         std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - r0).count(),
                         t.fbp, t.fbw, t.psm, y1, t.drawnRows);
    }

    // The rows [0, n) of a texture a primitive samples, from its texture coordinates (+2: the
    // texel under the last coordinate and its bilinear neighbour); the declared height when they
    // repeat past it. Session 30: Slo-Mo's trail reads the other 640x448 display buffer as a
    // 1024x1024 texture at v 3.6-445.4; refreshing to the declared 1024 rows brought the whole
    // buffer back from the GPU and re-seeded it (~7 ms at 5x) whenever the game had uploaded
    // anything into the memory below it - its overlay's textures, at each ramp in and out.
    static uint32_t staleRowsSampled(const PrimView &batch, const DrawState &ds)
    {
        const uint32_t h = ds.texH;
        const bool repeats = ds.wrapModeV == 0u || ds.wrapModeV == 3u;
        float maxT = 0.0f;
        const uint32_t n = std::min<uint32_t>(batch.vertexCount, 3u);
        for (uint32_t i = 0; i < n; ++i)
        {
            const GSVertex &v = batch.vertices[i];
            float t = ds.fst ? static_cast<float>(v.v) / 16.0f
                             : v.t / (v.q != 0.0f ? v.q : 1.0f) * static_cast<float>(h);
            if (!(t >= 0.0f)) // negative or NaN
            {
                if (repeats)
                    return h;
                t = 0.0f;
            }
            maxT = std::max(maxT, t);
        }
        if (maxT >= static_cast<float>(h))
            return h;
        uint32_t rows = static_cast<uint32_t>(maxT) + 2u;
        if (ds.wrapModeV == 2u) // region clamp: never past MAXV
            rows = std::min<uint32_t>(rows, static_cast<uint32_t>(ds.wrapMaxV) + 1u);
        return std::min(rows, h);
    }

    // GPU -> local memory. Everything drawn so far must have been issued first.
    int wbReason = 0; // why the next writeback happens (stats.wbBy)
    void writeback(Target &t)
    {
        if (!t.gpuDirty)
            return;
        stats.wbBy[std::min(wbReason, 8)]++;
        const uint32_t w = t.dx1 - t.dx0;
        const uint32_t h = t.dy1 - t.dy0;
        struct ProfEnd
        {
            int index;
            ~ProfEnd() { gpuprof::end(index); }
        } profEnd{gpuprof::begin("writeback", "writeback fbp=%u fbw=%u psm=%X %ux%u reason %d", t.fbp, t.fbw, t.psm, w, h, wbReason)};
        scratch.resize(static_cast<size_t>(w) * h);
        glPixelStorei(GL_PACK_ALIGNMENT, 4);
        if (scale == 1u)
        {
            glBindFramebuffer(GL_READ_FRAMEBUFFER, t.readFbo);
            glReadBuffer(GL_COLOR_ATTACHMENT0);
            glReadPixels(static_cast<GLint>(t.dx0), static_cast<GLint>(t.dy0), static_cast<GLsizei>(w),
                         static_cast<GLsizei>(h), GL_RGBA, GL_UNSIGNED_BYTE, scratch.data());
        }
        else
        {
            // Downsample to GS pixels first: NEAREST maps each native pixel's centre (x + 0.5) * N
            // onto the sample drawn there. RGB5_A1 -> RGBA8 converts exactly as a direct read does.
            ensureStage(w, h);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, t.readFbo);
            glReadBuffer(GL_COLOR_ATTACHMENT0);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, stageFbo);
            glDisable(GL_SCISSOR_TEST);
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE); // blits obey the write mask too
            appliedValid = false;
            glBlitFramebuffer(static_cast<GLint>(t.dx0 * scale), static_cast<GLint>(t.dy0 * scale),
                              static_cast<GLint>(t.dx1 * scale), static_cast<GLint>(t.dy1 * scale), 0, 0,
                              static_cast<GLint>(w), static_cast<GLint>(h), GL_COLOR_BUFFER_BIT, GL_NEAREST);
            glEnable(GL_SCISSOR_TEST);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, stageFbo);
            glReadBuffer(GL_COLOR_ATTACHMENT0);
            glReadPixels(0, 0, static_cast<GLsizei>(w), static_cast<GLsizei>(h), GL_RGBA, GL_UNSIGNED_BYTE,
                         scratch.data());
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        }
        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
        cpu.WriteFrameRect(t.psm, t.fbp, t.fbw, t.dx0, t.dy0, w, h, scratch.data());
        uint32_t p0 = 0, p1 = 0;
        dirtyPages(t, p0, p1); // only what changed in local memory
        bumpPages(p0, p1);
        stats.writebacks++;
        stats.writebackPixels += static_cast<uint64_t>(w) * h;
        t.gpuDirty = false;
        t.dx0 = t.dy0 = 0xFFFFFFFFu;
        t.dx1 = t.dy1 = 0u;
        appliedFbo = 0xFFFFFFFFu;
    }

    void ensureStage(uint32_t w, uint32_t h)
    {
        if (stageTex != 0u && w <= stageW && h <= stageH)
            return;
        stageW = std::max(stageW, w);
        stageH = std::max(stageH, h);
        if (stageTex == 0u)
        {
            glGenTextures(1, &stageTex);
            glGenFramebuffers(1, &stageFbo);
        }
        glBindTexture(GL_TEXTURE_2D, stageTex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, static_cast<GLsizei>(stageW), static_cast<GLsizei>(stageH), 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glBindFramebuffer(GL_FRAMEBUFFER, stageFbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, stageTex, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        appliedFbo = 0xFFFFFFFFu;
    }

    // A new internal resolution: everything the GPU holds goes back to local memory, every GL
    // target and depth buffer is dropped, and they come back lazily at the new size, re-seeded
    // from local memory (cpuDirty). Depth is not in local memory, so it restarts cleared - one
    // frame at most, at a setting change. Between executions only (nothing recorded is pending).
    void applyRequestedScale()
    {
        const uint32_t want = g_requestedScale.load(std::memory_order_relaxed);
        if (want == scale)
            return;
        endSegment();
        writebackAll();
        for (Target &t : targets)
        {
            glDeleteTextures(1, &t.tex);
            glDeleteFramebuffers(1, &t.readFbo);
        }
        for (DepthBuffer &d : depths)
            glDeleteTextures(1, &d.tex);
        for (auto &entry : fbos)
            glDeleteFramebuffers(1, &entry.second);
        targets.clear();
        depths.clear();
        fbos.clear();
        haveLastGsState = false;
        appliedValid = false;
        appliedFbo = 0xFFFFFFFFu;
        presentedValid = false;
        scale = want;
        if (presTex != 0u)
        {
            glBindTexture(GL_TEXTURE_2D, presTex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, static_cast<GLsizei>(kPresWidth * scale),
                         static_cast<GLsizei>(kPresHeight * scale), 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        }
        std::fprintf(stderr, "[gpu] internal resolution x%u\n", scale);
    }

    // Session 28: rows [y0, y1) of a target from local memory, scaled up into the GL copy.
    void seedRows(Target &t, uint32_t y0, uint32_t y1)
    {
        if (y1 <= y0)
            return;
        const uint32_t h = y1 - y0;
        scratch.resize(static_cast<size_t>(t.width) * h);
        cpu.ReadFrameRect(t.psm, t.fbp, t.fbw, 0, y0, t.width, h, scratch.data());
        if (isPsm16(t.psm))
            for (uint32_t &px : scratch)
                px = (px & 0xFFF8F8F8u) | ((px >> 5) & 0x00070707u);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        ensureStage(t.width, h);
        glBindTexture(GL_TEXTURE_2D, stageTex);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, static_cast<GLsizei>(t.width), static_cast<GLsizei>(h), GL_RGBA,
                        GL_UNSIGNED_BYTE, scratch.data());
        glBindFramebuffer(GL_READ_FRAMEBUFFER, stageFbo);
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, t.readFbo);
        glDisable(GL_SCISSOR_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glBlitFramebuffer(0, 0, static_cast<GLint>(t.width), static_cast<GLint>(h), 0, static_cast<GLint>(y0 * scale),
                          static_cast<GLint>(t.width * scale), static_cast<GLint>(y1 * scale), GL_COLOR_BUFFER_BIT,
                          GL_NEAREST);
        glEnable(GL_SCISSOR_TEST);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        appliedFbo = 0xFFFFFFFFu;
        appliedValid = false;
    }

    // Session 28: make target `index` at least `rows` tall (up to kTargetHeight): a new GL texture,
    // the rows the GPU holds copied across on the GPU, the new rows seeded from local memory (the GPU
    // never drew there). Framebuffers on the old texture are dropped; depth buffers follow the size.
    void growTarget(int32_t index, uint32_t rows)
    {
        Target &t = targets[static_cast<size_t>(index)];
        if (rows <= t.height || t.height >= kTargetHeight)
            return;
        endSegment(); // pending draws still name the old texture
        const uint32_t oldHeight = t.height;
        const uint32_t newHeight = kTargetHeight;
        GLuint tex = 0;
        glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexImage2D(GL_TEXTURE_2D, 0, isPsm16(t.psm) ? GL_RGB5_A1 : GL_RGBA8, static_cast<GLsizei>(t.width * scale),
                     static_cast<GLsizei>(newHeight * scale), 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        GLuint fbo = 0;
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, t.readFbo);
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo);
        glDisable(GL_SCISSOR_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        const GLint w = static_cast<GLint>(t.width * scale), h = static_cast<GLint>(oldHeight * scale);
        glBlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        glEnable(GL_SCISSOR_TEST);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glDeleteFramebuffers(1, &t.readFbo);
        glDeleteTextures(1, &t.tex);
        t.readFbo = fbo;
        t.tex = tex;
        t.height = newHeight;
        for (auto it = fbos.begin(); it != fbos.end();)
        {
            if (static_cast<int32_t>(it->first >> 32) == index)
            {
                glDeleteFramebuffers(1, &it->second);
                it = fbos.erase(it);
            }
            else
                ++it;
        }
        seedRows(t, oldHeight, newHeight);
        t.usedRows = std::max(t.usedRows, newHeight);
        haveLastGsState = false;
        appliedValid = false;
        appliedFbo = 0xFFFFFFFFu;
        std::fprintf(stderr, "[gpu] target fbp=%u fbw=%u psm=0x%X grew to %u rows (asked %u)\n", t.fbp, t.fbw, t.psm,
                     newHeight, rows);
    }

    // Local memory -> GPU, when a transfer or a CPU-side clear changed a target's pixels.
    void uploadTarget(Target &t)
    {
        struct ProfEnd
        {
            int index;
            ~ProfEnd() { gpuprof::end(index); }
        } profEnd{gpuprof::begin("seed (uploadTarget)", "seed fbp=%u fbw=%u psm=%X rows %u", t.fbp, t.fbw, t.psm,
                                 std::max<uint32_t>(t.usedRows, 512u))};
        const uint32_t rows = std::max<uint32_t>(t.usedRows, 512u);
        const uint32_t h = std::min<uint32_t>(rows, t.height);
        scratch.resize(static_cast<size_t>(t.width) * h);
        cpu.ReadFrameRect(t.psm, t.fbp, t.fbw, 0, 0, t.width, h, scratch.data());
        if (isPsm16(t.psm))
        {
            // 5551 expands as v << 3, and GL maps 248 back to 30, not 31. Replicate the top bits
            // (v << 3 | v >> 2) so the round trip into RGB5_A1 is exact.
            for (uint32_t &px : scratch)
                px = (px & 0xFFF8F8F8u) | ((px >> 5) & 0x00070707u);
        }
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        if (scale == 1u)
        {
            glBindTexture(GL_TEXTURE_2D, t.tex);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, static_cast<GLsizei>(t.width), static_cast<GLsizei>(h),
                            GL_RGBA, GL_UNSIGNED_BYTE, scratch.data());
        }
        else
        {
            // Upsample: each GS pixel becomes an N x N block (NEAREST).
            ensureStage(t.width, h);
            glBindTexture(GL_TEXTURE_2D, stageTex);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, static_cast<GLsizei>(t.width), static_cast<GLsizei>(h),
                            GL_RGBA, GL_UNSIGNED_BYTE, scratch.data());
            glBindFramebuffer(GL_READ_FRAMEBUFFER, stageFbo);
            glReadBuffer(GL_COLOR_ATTACHMENT0);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, t.readFbo);
            glDisable(GL_SCISSOR_TEST);
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            glBlitFramebuffer(0, 0, static_cast<GLint>(t.width), static_cast<GLint>(h), 0, 0,
                              static_cast<GLint>(t.width * scale), static_cast<GLint>(h * scale),
                              GL_COLOR_BUFFER_BIT, GL_NEAREST);
            glEnable(GL_SCISSOR_TEST);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
            appliedFbo = 0xFFFFFFFFu;
        }
        t.cpuDirty = false;
        t.staleBelow = false; // the whole GL copy now matches local memory
        t.staleFromRow = 0xFFFFFFFFu;
        t.pendingSeeds.clear();
        t.usedRows = std::max<uint32_t>(t.usedRows, h);
        stats.targetUploads++;
        appliedValid = false;
    }

    // Session 29: re-seed one rectangle of a target's GL copy from local memory (uploadTarget for
    // a part): pixels outside it - the GPU's own - are left alone.
    void seedRect(Target &t, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
    {
        x1 = std::min(x1, t.width);
        y1 = std::min(y1, t.height);
        if (x1 <= x0 || y1 <= y0)
            return;
        const uint32_t w = x1 - x0, h = y1 - y0;
        scratch.resize(static_cast<size_t>(w) * h);
        cpu.ReadFrameRect(t.psm, t.fbp, t.fbw, x0, y0, w, h, scratch.data());
        if (isPsm16(t.psm))
        {
            for (uint32_t &px : scratch)
                px = (px & 0xFFF8F8F8u) | ((px >> 5) & 0x00070707u);
        }
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        if (scale == 1u)
        {
            glBindTexture(GL_TEXTURE_2D, t.tex);
            glTexSubImage2D(GL_TEXTURE_2D, 0, static_cast<GLint>(x0), static_cast<GLint>(y0), static_cast<GLsizei>(w),
                            static_cast<GLsizei>(h), GL_RGBA, GL_UNSIGNED_BYTE, scratch.data());
        }
        else
        {
            ensureStage(w, h);
            glBindTexture(GL_TEXTURE_2D, stageTex);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, static_cast<GLsizei>(w), static_cast<GLsizei>(h), GL_RGBA,
                            GL_UNSIGNED_BYTE, scratch.data());
            glBindFramebuffer(GL_READ_FRAMEBUFFER, stageFbo);
            glReadBuffer(GL_COLOR_ATTACHMENT0);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, t.readFbo);
            glDisable(GL_SCISSOR_TEST);
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            glBlitFramebuffer(0, 0, static_cast<GLint>(w), static_cast<GLint>(h), static_cast<GLint>(x0 * scale),
                              static_cast<GLint>(y0 * scale), static_cast<GLint>(x1 * scale), static_cast<GLint>(y1 * scale),
                              GL_COLOR_BUFFER_BIT, GL_NEAREST);
            glEnable(GL_SCISSOR_TEST);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        }
        appliedFbo = 0xFFFFFFFFu;
        appliedValid = false;
    }

    // Session 29: the transfer in progress wrote blocks inside a target whose GPU-drawn rectangle
    // (since its last writeback) they do not touch - Gameboyz keeps CLUTs in the free blocks of a
    // 64-wide effect target, and each one cost a writeback (a full GPU sync) + a re-seed, ~13 ms of
    // the main thread at 5x, every few seconds: the frames that then missed their refresh. Those
    // blocks' GL pixels were already equal to local memory, so re-seeding just them keeps the GL
    // copy exact. False (the caller does the writeback) when the layout is not modelled, the blocks
    // are unknown, or one of them lies in the GPU's rectangle.
    bool seedUploadInPlace(Target &t)
    {
        static const bool s_on = []()
        {
            const char *value = std::getenv("PS2X_GPU_SEED_IN_PLACE"); // =0: writeback + re-seed (the A/B)
            return value == nullptr || *value != '0';
        }();
        if (!s_on || !blockExactEnabled() || !uploadBlocksKnown || t.cpuDirty)
            return false;
        const uint32_t base = t.fbp * 32u;
        uint32_t bx0 = 0xFFFFFFFFu, by0 = 0xFFFFFFFFu, bx1 = 0u, by1 = 0u;
        std::vector<std::array<uint32_t, 4>> &cells = seedCells;
        cells.clear();
        for (const uint32_t block : uploadBlocks)
        {
            uint32_t x = 0, y = 0, w = 0, h = 0;
            if (!blockCell(base, t.fbw, t.psm, block, x, y, w, h))
            {
                if (block < base)
                    continue; // below this target
                return false; // a format the block arrangement is not modelled for
            }
            if (x >= t.width || y >= t.height)
                continue; // past this target
            if (t.gpuDirty && x < t.dx1 && x + w > t.dx0 && y < t.dy1 && y + h > t.dy0)
                return false; // the GPU holds pixels there
            cells.push_back({x, y, x + w, y + h});
            bx0 = std::min(bx0, x);
            by0 = std::min(by0, y);
            bx1 = std::max(bx1, x + w);
            by1 = std::max(by1, y + h);
        }
        if (cells.empty())
            return true;
        // One rectangle when it holds nothing of the GPU's, else each block on its own.
        // Session 30: queued, not seeded now. Mekon's intro uploads its three movie panels as 192
        // 16x16 tiles a frame into memory that render targets of other screens (fbp 334/338/339)
        // also cover: each tile re-seeded each of those idle GL targets (glTexSubImage2D, up to
        // ~290 a frame later in a session, growing as the targets' drawn rows did) and at 4K
        // exclusive the frame queue fell a refresh behind and stayed there. A target nobody uses
        // now costs nothing; one that is used gets its cells at the next use, merged.
        // PS2X_GPU_SEED_LAZY=0 = seeded at once, as before.
        const bool oneRect = !t.gpuDirty || bx0 >= t.dx1 || bx1 <= t.dx0 || by0 >= t.dy1 || by1 <= t.dy0;
        if (!lazySeedsEnabled())
        {
            if (oneRect)
                seedRect(t, bx0, by0, bx1, by1);
            else
                for (const auto &c : cells)
                    seedRect(t, c[0], c[1], c[2], c[3]);
        }
        else
        {
            if (oneRect)
                queueSeed(t, {bx0, by0, bx1, by1});
            else
                for (const auto &c : cells)
                    queueSeed(t, c);
            haveLastGsState = false; // the next draw re-resolves (and applies them if it needs to)
        }
        stats.seededInPlace++;
        return true;
    }
    static bool lazySeedsEnabled()
    {
        static const bool s_on = []()
        {
            const char *value = std::getenv("PS2X_GPU_SEED_LAZY");
            return value == nullptr || *value != '0';
        }();
        return s_on;
    }
    // A rectangle already queued that holds this one absorbs it; the queue stays short (a full
    // re-seed replaces it if it ever grows past 64).
    void queueSeed(Target &t, const std::array<uint32_t, 4> &r)
    {
        for (const auto &q : t.pendingSeeds)
            if (q[0] <= r[0] && q[1] <= r[1] && q[2] >= r[2] && q[3] >= r[3])
                return;
        if (t.pendingSeeds.size() >= 64u)
        {
            t.pendingSeeds.clear();
            if (t.gpuDirty)
            {
                endSegment();
                writeback(t);
            }
            t.cpuDirty = true;
            return;
        }
        t.pendingSeeds.push_back(r);
    }
    void flushPendingSeeds(Target &t)
    {
        if (t.pendingSeeds.empty())
            return;
        endSegment();
        for (const auto &r : t.pendingSeeds)
            seedRect(t, r[0], r[1], r[2], r[3]);
        t.pendingSeeds.clear();
        ++stats.seedsApplied;
    }
    std::vector<std::array<uint32_t, 4>> seedCells;

    void writebackOverlapping(uint32_t first, uint32_t last)
    {
        for (Target &t : targets)
        {
            if (!t.gpuDirty)
                continue;
            uint32_t p0 = 0, p1 = 0;
            dirtyPages(t, p0, p1);
            if (rangesOverlap(first, last, p0, p1))
            {
                endSegment();
                writeback(t);
            }
        }
    }

    // Texture and CLUT reads (session 19, 4 #170): the page rule first, then - when both the read
    // and the target's dirty rectangle have a modelled block layout - only if they share a block.
    std::vector<uint32_t> readBlocks, dirtyBlocks;
    // PS2X_WB_TRACE=1 (diag, session 19, 4 #170): every distinct texture/CLUT read that still forces
    // a readback - first sighting printed at once, the counts every 10 s.
    static bool wbTraceEnabled()
    {
        static const bool s_on = []()
        {
            const char *value = std::getenv("PS2X_WB_TRACE");
            return value != nullptr && *value != 0 && *value != '0';
        }();
        return s_on;
    }
    std::unordered_map<std::string, uint64_t> wbTraceCounts;
    std::chrono::steady_clock::time_point wbTraceWindow = std::chrono::steady_clock::now();
    void noteWbTrace(const char *kind, uint32_t baseBlock, uint32_t bw64, uint8_t psm, uint32_t w, uint32_t h,
                     const Target &t, int drawTarget, int index)
    {
        char key[240];
        std::snprintf(key, sizeof(key),
                      "%s base=%u bw=%u psm=0x%X %ux%u -> target fbp=%u(blk %u) fbw=%u psm=0x%X dirty %ux%u@%u,%u%s",
                      kind, baseBlock, bw64, psm, w, h, t.fbp, t.fbp * 32u, t.fbw, t.psm, t.dx1 - t.dx0,
                      t.dy1 - t.dy0, t.dx0, t.dy0, index == drawTarget ? " (DRAW TARGET)" : "");
        uint64_t &count = wbTraceCounts[key];
        if (count++ == 0u)
            std::fprintf(stderr, "[wbtrace] new: %s\n", key);
        const auto now = std::chrono::steady_clock::now();
        if (now - wbTraceWindow >= std::chrono::seconds(10))
        {
            std::vector<std::pair<std::string, uint64_t>> v(wbTraceCounts.begin(), wbTraceCounts.end());
            std::sort(v.begin(), v.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
            std::fprintf(stderr, "[wbtrace] 10 s: %zu kinds\n", v.size());
            for (size_t i = 0; i < v.size() && i < 12u; ++i)
                std::fprintf(stderr, "[wbtrace]   %6llu  %s\n", (unsigned long long)v[i].second, v[i].first.c_str());
            wbTraceCounts.clear();
            wbTraceWindow = now;
        }
    }

    void writebackOverlappingRead(uint32_t first, uint32_t last, uint32_t baseBlock, uint32_t bw64, uint8_t psm,
                                  uint32_t w, uint32_t h, int drawTarget = -1, const char *kind = "TEX",
                                  uint32_t x0 = 0u, uint32_t y0 = 0u)
    {
        bool haveRead = false, readKnown = false;
        for (Target &t : targets)
        {
            if (!t.gpuDirty)
                continue;
            uint32_t p0 = 0, p1 = 0;
            dirtyPages(t, p0, p1);
            if (!rangesOverlap(first, last, p0, p1))
                continue;
            if (blockExactEnabled())
            {
                if (!haveRead)
                {
                    readKnown = rectBlocks(baseBlock, bw64, psm, x0, y0, x0 + w, y0 + h, readBlocks);
                    haveRead = true;
                }
                if (readKnown && t.dx1 > t.dx0 && t.dy1 > t.dy0 &&
                    rectBlocks(t.fbp * 32u, t.fbw, t.psm, t.dx0, t.dy0, t.dx1, t.dy1, dirtyBlocks) &&
                    !sortedIntersect(readBlocks, dirtyBlocks))
                {
                    stats.wbAvoided++;
                    continue;
                }
            }
            if (wbTraceEnabled())
                noteWbTrace(kind, baseBlock, bw64, psm, w, h, t, drawTarget, static_cast<int>(&t - targets.data()));
            endSegment();
            writeback(t);
        }
    }

    // Does the transfer in progress write any block of [block0, block1)? (Session 28, block-exact as
    // texture reads have been since #170.) Unknown layouts and very large writes say yes.
    bool uploadTouchesBlocks(uint32_t block0, uint32_t block1)
    {
        if (!blockExactEnabled())
            return true;
        if (uploadBlocksSerial != uploadSerial)
        {
            uploadBlocksSerial = uploadSerial;
            const GSBitBltBuf &b = uploadCommand.bitbltbuf;
            const uint32_t x0 = uploadCommand.trxpos.dsax, y0 = uploadCommand.trxpos.dsay;
            uploadBlocksKnown = rectBlocks(b.dbp, b.dbw, b.dpsm, x0, y0, x0 + uploadCommand.trxreg.rrw,
                                           y0 + uploadCommand.trxreg.rrh, uploadBlocks, 65536u);
        }
        if (!uploadBlocksKnown)
            return true;
        const auto it = std::lower_bound(uploadBlocks.begin(), uploadBlocks.end(), block0);
        return it != uploadBlocks.end() && *it < block1;
    }

    void markTargetsCpuDirty(uint32_t first, uint32_t last)
    {
        for (Target &t : targets)
        {
            uint32_t p0 = 0, p1 = 0;
            pageSpan(t.fbp * 32u, t.fbw, t.psm, std::max<uint32_t>(t.usedRows, 512u), p0, p1);
            if (!rangesOverlap(first, last, p0, p1))
                continue;
            // Session 28: the pages overlap, but the blocks written may all lie outside the target's
            // memory - in Komputer Kontroller's arena the game uploads small textures into the blocks
            // just below a 128x128 effect target (6736-6751, the target from 6752): each one forced a
            // writeback (a full GPU sync and readback) and a re-seed, ~12 ms of the main thread at 5x,
            // several times a second - the frames that then missed their refresh.
            if (!uploadTouchesBlocks(p0 * 32u, p1 * 32u))
            {
                ++uploadsSparedWriteback;
                continue;
            }
            if (oldPageRules())
            {
                t.cpuDirty = true;
                continue;
            }
            uint32_t d0 = 0, d1 = 0;
            rowPages(t, 0u, t.drawnRows, d0, d1);
            if (t.drawnRows == 0u || !rangesOverlap(first, last, d0, d1))
            {
                // Only rows the GPU never drew changed: nothing it holds is affected. Re-seed
                // lazily if a draw or the display ever reaches them (refreshStaleRows). The game
                // uploads ~130 textures/CLUTs a frame into pages just below small render targets,
                // and eagerly writing back + re-seeding for each was ~1,500 readbacks per 2 s.
                t.staleBelow = true;
                t.staleFromRow = std::min(t.staleFromRow, firstRowOfPage(t, first));
                haveLastGsState = false; // the next draw re-resolves, and checks its scissor
                continue;
            }
            if (seedUploadInPlace(t))
                continue;
            // cpuDirty means "re-seed the GL copy from local memory" (uploadTarget), which must not
            // overwrite rows only the GPU holds: bring those back first.
            if (t.gpuDirty)
            {
                if (wbTraceEnabled())
                {
                    const GSBitBltBuf &b = uploadCommand.bitbltbuf;
                    noteWbTrace("CPUW", b.dbp, b.dbw, b.dpsm, uploadCommand.trxreg.rrw, uploadCommand.trxreg.rrh, t, -1,
                                static_cast<int>(&t - targets.data()));
                }
                endSegment();
                wbReason = 6;
                writeback(t);
                wbReason = 0;
            }
            t.cpuDirty = true;
        }
    }

    void writebackAll()
    {
        endSegment();
        wbReason = 8;
        for (Target &t : targets)
            writeback(t);
        wbReason = 0;
    }

    // ---------------- render-to-texture census (diag) ----------------
    static bool rttStatsEnabled()
    {
        static const bool s_on = []()
        {
            const char *value = std::getenv("PS2X_RTT_STATS");
            return value != nullptr && *value != 0 && *value != '0';
        }();
        return s_on;
    }
    std::unordered_map<std::string, uint64_t> rttCounts;
    std::chrono::steady_clock::time_point rttWindow = std::chrono::steady_clock::now();
    void noteRtt(const GSTex0Reg &tex, uint32_t page0, uint32_t page1, bool palettised, uint32_t h)
    {
        for (const Target &t : targets)
        {
            if (!t.gpuDirty)
                continue;
            uint32_t p0 = 0, p1 = 0;
            dirtyPages(t, p0, p1);
            if (!rangesOverlap(page0, page1, p0, p1))
                continue;
            char key[200];
            std::snprintf(key, sizeof(key), "tex tbp0=%u tbw=%u psm=0x%X %ux%u%s -> target fbp=%u(blk %u) fbw=%u psm=0x%X%s",
                          tex.tbp0, tex.tbw, tex.psm, 1u << tex.tw, h, palettised ? " PAL" : "", t.fbp, t.fbp * 32u,
                          t.fbw, t.psm, tex.tbp0 == t.fbp * 32u ? " ALIGNED" : "");
            ++rttCounts[key];
        }
        const auto now = std::chrono::steady_clock::now();
        if (now - rttWindow >= std::chrono::seconds(2))
        {
            std::vector<std::pair<std::string, uint64_t>> v(rttCounts.begin(), rttCounts.end());
            std::sort(v.begin(), v.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
            std::fprintf(stderr, "[rtt] %zu kinds:\n", v.size());
            for (size_t i = 0; i < v.size() && i < 14u; ++i)
                std::fprintf(stderr, "  %6llu  %s\n", (unsigned long long)v[i].second, v[i].first.c_str());
            rttCounts.clear();
            rttWindow = now;
        }
    }

    // ---------------- textures ----------------
    // PS2X_GPU_RTT=0: every render-to-texture read goes back through local memory (the A/B).
    static bool gpuRttEnabled()
    {
        static const bool s_on = []()
        {
            const char *value = std::getenv("PS2X_GPU_RTT");
            return value == nullptr || *value == 0 || *value != '0';
        }();
        return s_on;
    }

    // GPU RENDER-TO-TEXTURE (session 18). A texture that starts exactly at a GL render target, in
    // the same format and buffer width, is that target's pixels: sample the GL texture in place.
    // The old path wrote the target back to local memory (glReadPixels - a stall until the GPU
    // caught up), swizzled it into the CPU model and decoded it again: ~20% of the main thread in
    // attract, ~5 times a frame (all ALIGNED same-format reads - PS2X_RTT_STATS). The shader applies
    // the texel conversion DecodeTexture would (CT16 v << 3 and TEXA; CT24 TA0); clamp/repeat keep
    // to the texture's own size. Not for region wrap, palettes, or the draw's own target.
    int32_t directRttTarget(const GSDrawState &st, const DrawState &ds, uint32_t w, uint32_t h)
    {
        if (!gpuRttEnabled() || ds.wrapManual)
            return -1;
        const GSTex0Reg &tex = st.context.tex0;
        if (tex.psm != GS_PSM_CT32 && tex.psm != GS_PSM_CT24 && tex.psm != GS_PSM_CT16)
            return -1;
        if ((tex.tbp0 & 31u) != 0u)
            return -1;
        const int32_t index = findTarget(tex.tbp0 / 32u, tex.tbw, tex.psm);
        if (index < 0 || index == ds.target)
            return -1;
        if (h > targets[index].height && h <= kTargetHeight)
            growTarget(index, h); // session 28: read as a taller texture than the target has grown to
        const Target &t = targets[index];
        if (!t.gpuDirty || h > t.height)
            return -1; // nothing only the GPU holds: the ordinary (cached) decode is as good
        // w > t.width (session 19, 4 #172): findTarget matched TBW to the target's FBW, so a texture
        // declared wider than the buffer (a power of two: Slo-Mo's trail effect reads the other
        // 640x448 display buffer as a 1024x1024 texture) has the target's row layout, and every
        // texel inside the target is the target's pixel. The shader samples in the texture's own
        // texel units, 1:1 onto the target. Texels beyond the buffer's width clamp to its edge where
        // the GS would read other memory; the effect never samples there. That read used to cost
        // two full-screen readbacks + decodes per frame: 250-330 ms frames.
        return index;
    }

    // Session 33: the hash of everything a decode of this texture reads - the GS blocks of its
    // w x h rectangle and, palettised, of its CLUT rectangle (ClutReadRect), with the parameters
    // that place them. Formats whose block arrangement gsblocks does not model hash their whole
    // pages (the read set the generations already use). False = not hashable: decode as before.
    std::vector<uint32_t> hashBlocks;
    bool textureSourceHash(const GSDrawState &st, uint32_t w, uint32_t h, bool palettised, uint32_t page0,
                           uint32_t page1, uint32_t clut0, uint32_t clut1, uint64_t &out)
    {
        const GSTex0Reg &tex = st.context.tex0;
        if (vram == nullptr || vramSize < kPageCount * 8192u)
            return false;
        SourceHash hs;
        hs.mix(w);
        hs.mix(h);
        hs.mix(tex.tbp0);
        hs.mix(tex.tbw);
        hs.mix(tex.psm);
        // The H formats keep their texels in the upper bits of 32-bit pixels: CT32's blocks.
        const uint8_t layout = (tex.psm == GS_PSM_T8H || tex.psm == GS_PSM_T4HL || tex.psm == GS_PSM_T4HH)
                                   ? static_cast<uint8_t>(GS_PSM_CT32)
                                   : static_cast<uint8_t>(tex.psm);
        auto hashRect = [&](uint32_t base, uint32_t bw, uint8_t psm, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1,
                            uint32_t p0, uint32_t p1)
        {
            if (rectBlocks(base, bw, psm, x0, y0, x1, y1, hashBlocks, 1u << 16))
            {
                hs.mix(1u);
                for (const uint32_t block : hashBlocks)
                    hs.bytes(vram + static_cast<size_t>(block) * 256u, 256u);
            }
            else
            {
                hs.mix(2u);
                hs.mix(p0);
                hs.mix(p1);
                if (p1 > p0)
                    hs.bytes(vram + static_cast<size_t>(p0) * 8192u, static_cast<size_t>(p1 - p0) * 8192u);
            }
        };
        hashRect(tex.tbp0, tex.tbw, layout, 0u, 0u, w, h, page0, page1);
        if (palettised)
        {
            uint32_t cbw = 1u, cx0 = 0u, cy0 = 0u, cx1 = 16u, cy1 = 16u;
            if (!GSCpuBackend::ClutReadRect(st, cbw, cx0, cy0, cx1, cy1) || clutRectOld())
                return false; // the decode's CLUT read is not known exactly
            hs.mix(tex.cbp);
            hs.mix(tex.cpsm);
            hs.mix(tex.csm);
            hs.mix(tex.csa);
            hs.mix(cbw);
            hs.mix(cx0 | (cy0 << 16));
            hs.mix(cx1 | (cy1 << 16));
            hashRect(tex.cbp, cbw, static_cast<uint8_t>(tex.cpsm), cx0, cy0, cx1, cy1, clut0, clut1);
        }
        out = hs.finish();
        return true;
    }

    static uint64_t hashDecoded(const uint32_t *texels, size_t count)
    {
        SourceHash hs;
        hs.mix(count);
        const size_t whole = (count * 4u) & ~static_cast<size_t>(31u);
        hs.bytes(reinterpret_cast<const uint8_t *>(texels), whole);
        for (size_t i = whole / 4u; i < count; ++i)
            hs.mix(texels[i]);
        return hs.finish();
    }

    GLuint resolveTexture(const GSDrawState &st, DrawState &ds)
    {
        const GSTex0Reg &tex = st.context.tex0;
        const uint32_t w = 1u << std::min<uint32_t>(tex.tw, 10u);
        const uint32_t h = 1u << std::min<uint32_t>(tex.th, 10u);
        ds.texW = static_cast<uint16_t>(w);
        ds.texH = static_cast<uint16_t>(h);

        const int32_t rtt = directRttTarget(st, ds, w, h);
        if (rtt >= 0)
        {
            Target &t = targets[rtt];
            if (t.cpuDirty)
            {
                endSegment();
                uploadTarget(t);
            }
            flushPendingSeeds(t);
            // Its stale rows are refreshed per primitive, as far as its coordinates reach
            // (staleRowsSampled) - not to the declared height (session 30, see addPrimitive).
            ds.rttTarget = static_cast<uint32_t>(rtt) + 1u;
            ds.rtt = tex.psm == GS_PSM_CT32 ? 1u : tex.psm == GS_PSM_CT24 ? 2u : 3u;
            ds.ta0 = st.texa.ta0;
            ds.ta1 = st.texa.ta1;
            ds.aem = st.texa.aem ? 1u : 0u;
            ds.sampW = static_cast<uint16_t>(t.width);
            ds.sampH = static_cast<uint16_t>(t.height);
            stats.rttDirect++;
            return t.tex;
        }

        TexKey key{};
        key.a = static_cast<uint64_t>(tex.tbp0 & 0x3FFFu) |
                (static_cast<uint64_t>(tex.tbw & 0x3Fu) << 14) |
                (static_cast<uint64_t>(tex.psm & 0x3Fu) << 20) |
                (static_cast<uint64_t>(tex.tw & 0xFu) << 26) |
                (static_cast<uint64_t>(tex.th & 0xFu) << 30) |
                (static_cast<uint64_t>(tex.cbp & 0x3FFFu) << 34) |
                (static_cast<uint64_t>(tex.cpsm & 0xFu) << 48) |
                (static_cast<uint64_t>(tex.csa & 0x1Fu) << 52) |
                (static_cast<uint64_t>(tex.csm & 1u) << 57) |
                (static_cast<uint64_t>(st.texa.aem ? 1u : 0u) << 58);
        key.b = static_cast<uint64_t>(st.texa.ta0) | (static_cast<uint64_t>(st.texa.ta1) << 8);

        uint32_t page0 = 0, page1 = 0;
        if (oldPageRules())
            pageSpan(tex.tbp0, tex.tbw, tex.psm, h, page0, page1);
        else
            texturePages(tex.tbp0, tex.tbw, tex.psm, w, h, page0, page1);
        const bool palettised = tex.psm == GS_PSM_T8 || tex.psm == GS_PSM_T4 || tex.psm == GS_PSM_T8H ||
                                tex.psm == GS_PSM_T4HL || tex.psm == GS_PSM_T4HH;
        uint32_t clut0 = 0, clut1 = 0;
        if (palettised)
        {
            // A CLUT is at most a 16x16 32-bit palette: 1 KB, blocks CBP+0..3 (CT32 2x2 blocks;
            // CT16 and the 4-bit 8x2 CLUTs need fewer). The old "two pages from CBP" (16 KB) reached
            // render targets stored next to the palettes and cost ~3,100 GL readbacks every 2 s in a
            // song stage (4 #151) - 90% of all of them.
            clut0 = (tex.cbp / 32u) % kPageCount;
            clut1 = oldPageRules() ? std::min<uint32_t>(clut0 + 2u, kPageCount)
                                   : std::min<uint32_t>(((tex.cbp + 3u) / 32u) % kPageCount + 1u, kPageCount);
            if (clut1 <= clut0)
                clut1 = std::min<uint32_t>(clut0 + 1u, kPageCount);
        }

        // PS2X_RTT_STATS=1 (diag, session 16): which textures read GPU-dirty targets, and how.
        if (rttStatsEnabled())
            noteRtt(tex, page0, page1, palettised, h);

        // Render-to-texture: if a region the texture reads is newer on the GPU than in local
        // memory, bring it back first. This is what makes fbp 211/242/256/338/339/427 correct.
        wbReason = 2;
        writebackOverlappingRead(page0, page1, tex.tbp0, tex.tbw, tex.psm, w, h, ds.target, "TEX");
        wbReason = 3;
        if (palettised)
        {
            // The CLUT: exactly the entries the decode reads (session 20). A 4-bit texture's 16
            // entries are 8x2 at CSA 0 - one CT32 block. Synthesized keeps such a palette in block
            // 9599, the last block before its CT16 effect target fbp 300 (block 9600); the old
            // 16x16 rectangle reached blocks 9600-9602 and cost a GL readback every frame.
            uint32_t cbw = 1u, cx0 = 0u, cy0 = 0u, cx1 = 16u, cy1 = 16u;
            if (!GSCpuBackend::ClutReadRect(st, cbw, cx0, cy0, cx1, cy1) || clutRectOld())
            {
                cbw = 1u;
                cx0 = cy0 = 0u;
                cx1 = cy1 = 16u;
            }
            uint32_t cp0 = 0u, cp1 = 0u;
            pageSpan(tex.cbp, cbw, tex.cpsm, cy1, cp0, cp1);
            // PS2X_WB_TRACE names the texture format, CSA and the rectangle's origin too.
            char kind[48] = "CLUT";
            if (wbTraceEnabled())
                std::snprintf(kind, sizeof(kind), "CLUT(tex psm=0x%X csa=%u at %u,%u)", tex.psm, tex.csa, cx0, cy0);
            writebackOverlappingRead(cp0, cp1, tex.cbp, cbw, tex.cpsm, cx1 - cx0, cy1 - cy0, ds.target, kind, cx0,
                                     cy0);
        }
        wbReason = 0;

        const uint64_t gen = std::max(maxGen(page0, page1), palettised ? maxGen(clut0, clut1) : 0ull);
        auto it = textures.find(key);
        if (it != textures.end() && it->second.gen == gen)
        {
            it->second.lastUse = texFrame;
            it->second.ringUse[it->second.cur] = texFrame;
            return it->second.tex;
        }

        // Session 33: the pages changed - but they may hold the very bytes a ring slot was
        // decoded from (see texHashEnabled). Then that slot is the texture: no decode, no upload.
        uint64_t srcHash = 0u;
        if (texHashEnabled() && !textureSourceHash(st, w, h, palettised, page0, page1, clut0, clut1, srcHash))
            srcHash = 0u;
        if (srcHash != 0u && it != textures.end())
        {
            TexEntry &e = it->second;
            for (uint32_t i = 0; i < e.ringCount; ++i)
            {
                if (e.ringSrc[i] != srcHash)
                    continue;
                if (texHashVerify())
                {
                    scratch.resize(static_cast<size_t>(w) * h);
                    cpu.DecodeTexture(st, w, h, scratch.data());
                    if (hashDecoded(scratch.data(), scratch.size()) != e.ringOut[i])
                    {
                        if (++stats.texHashBad <= 20u)
                            std::fprintf(stderr, "[tex-hash] VERIFY MISMATCH: %ux%u psm=0x%X tbp=%u tbw=%u cbp=%u cpsm=0x%X csm=%u csa=%u slot %u\n",
                                         w, h, tex.psm, tex.tbp0, tex.tbw, tex.cbp, tex.cpsm, tex.csm, tex.csa, i);
                        e.ringSrc[i] = 0u;
                        break; // decode as before
                    }
                }
                e.cur = i;
                e.tex = e.ring[i];
                e.gen = gen;
                e.lastUse = texFrame;
                e.ringUse[i] = texFrame;
                stats.texHashHits++;
                stats.texHashTexels += static_cast<uint64_t>(w) * h;
                return e.tex;
            }
        }

        // (Re)decode. Any pending draw that used the old contents was issued when the segment
        // ended at the transfer or writeback that changed them.
        const auto decode0 = std::chrono::steady_clock::now();
        scratch.resize(static_cast<size_t>(w) * h);
        cpu.DecodeTexture(st, w, h, scratch.data());
        const auto decode1 = std::chrono::steady_clock::now();
        const uint64_t outHash = texHashVerify() ? hashDecoded(scratch.data(), scratch.size()) : 0u;
        stats.texDecodeMs += std::chrono::duration<double, std::milli>(decode1 - decode0).count();
        stats.texDecodes++;
        stats.texTexels += static_cast<uint64_t>(w) * h;
        GLuint name = 0;
        if (it == textures.end())
        {
            name = takePooledTexture(w, h);
            if (name != 0u)
            {
                glBindTexture(GL_TEXTURE_2D, name);
                glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, static_cast<GLsizei>(w), static_cast<GLsizei>(h), GL_RGBA,
                                GL_UNSIGNED_BYTE, scratch.data());
            }
            else
            {
                glGenTextures(1, &name);
                glBindTexture(GL_TEXTURE_2D, name);
                glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, static_cast<GLsizei>(w), static_cast<GLsizei>(h), 0,
                             GL_RGBA, GL_UNSIGNED_BYTE, scratch.data());
            }
            TexEntry entry;
            entry.tex = name;
            entry.gen = gen;
            entry.w = w;
            entry.h = h;
            entry.lastUse = texFrame;
            entry.ring[0] = name;
            entry.ringUse[0] = texFrame;
            entry.ringCount = 1u;
            entry.ringSrc[0] = srcHash;
            entry.ringOut[0] = outHash;
            textures.emplace(key, entry);
        }
        else
        {
            // Session 30: rewriting a texture that a queued frame still samples makes the driver
            // wait for that frame - Mekon, late in a session, at 4K exclusive: a 512x512 re-decoded
            // every frame blocked the main thread 7-13 ms in glTexSubImage2D, frames fell behind
            // ("keeps falling behind"). If it was sampled within kTexBusyFrames presents, the new
            // contents go into an idle texture of the entry's ring (a spare from the size pool;
            // without one, in place as before). PS2X_GPU_TEX_RING=0 = always in place.
            TexEntry &e = it->second;
            uint32_t slot = e.cur;
            if (texRingEnabled() && e.ringUse[e.cur] + kTexBusyFrames > texFrame)
            {
                uint32_t idle = kTexRing, oldest = kTexRing;
                for (uint32_t i = 0; i < e.ringCount; ++i)
                {
                    if (i == e.cur)
                        continue;
                    if (e.ringUse[i] + kTexBusyFrames <= texFrame && idle == kTexRing)
                        idle = i;
                    if (oldest == kTexRing || e.ringUse[i] < e.ringUse[oldest])
                        oldest = i;
                }
                if (idle == kTexRing && e.ringCount < kTexRing)
                {
                    if (const GLuint spare = takePooledTexture(w, h); spare != 0u)
                    {
                        idle = e.ringCount++;
                        e.ring[idle] = spare;
                        e.ringUse[idle] = 0u;
                        ++texRingGrown;
                    }
                }
                if (idle == kTexRing && e.ringCount == kTexRing)
                    idle = oldest;
                if (idle != kTexRing)
                    slot = idle;
                else
                    ++texRingInPlace;
            }
            e.cur = slot;
            e.tex = e.ring[slot];
            name = e.tex;
            glBindTexture(GL_TEXTURE_2D, name);
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, static_cast<GLsizei>(w), static_cast<GLsizei>(h),
                            GL_RGBA, GL_UNSIGNED_BYTE, scratch.data());
            e.gen = gen;
            e.lastUse = texFrame;
            e.ringUse[slot] = texFrame;
            e.ringSrc[slot] = srcHash;
            e.ringOut[slot] = outHash;
        }
        const auto upload1 = std::chrono::steady_clock::now();
        lastDecodeMs = std::chrono::duration<double, std::milli>(decode1 - decode0).count();
        lastTexUploadMs = std::chrono::duration<double, std::milli>(upload1 - decode1).count();
        std::snprintf(lastTexDesc, sizeof(lastTexDesc), "%ux%u psm=0x%X tbp=%u %s", w, h, tex.psm, tex.tbp0,
                      it == textures.end() ? "new" : "re-decode");
        appliedValid = false;
        return name;
    }

    // ---------------- draw state ----------------
    DrawState resolveState(const GSDrawState &st)
    {
        DrawState ds;
        std::memset(&ds, 0, sizeof(ds));
        const GSContext &ctx = st.context;

        ds.target = ensureTarget(ctx.frame.fbp, ctx.frame.fbw, ctx.frame.psm);
        growTarget(ds.target, static_cast<uint32_t>(ctx.scissor.y1) + 1u); // session 28
        Target &t = targets[ds.target];
        if (t.cpuDirty || allTargetsCpuDirty.load(std::memory_order_relaxed))
        {
            endSegment();
            if (allTargetsCpuDirty.exchange(false))
                for (Target &other : targets)
                    other.cpuDirty = true;
            uploadTarget(targets[ds.target]);
        }
        flushPendingSeeds(targets[ds.target]);
        ds.depth = ensureDepth(ctx.zbuf.zbp, targets[ds.target].width, targets[ds.target].height);
        ds.zMax = zMaxFor(ctx.zbuf.psm);

        ds.sx0 = ctx.scissor.x0;
        ds.sx1 = ctx.scissor.x1;
        ds.sy0 = ctx.scissor.y0;
        ds.sy1 = ctx.scissor.y1;
        // A draw that can reach rows local memory changed but the GPU never drew: re-seed first.
        refreshStaleRows(targets[ds.target], static_cast<uint32_t>(ds.sy1) + 1u);

        const uint64_t test = ctx.test;
        ds.ate = static_cast<uint8_t>(test & 1u);
        ds.atst = static_cast<uint8_t>((test >> 1) & 7u);
        ds.aref = static_cast<uint8_t>((test >> 4) & 0xFFu);
        ds.afail = static_cast<uint8_t>((test >> 12) & 3u);
        ds.zte = static_cast<uint8_t>((test >> 16) & 1u);
        ds.ztst = static_cast<uint8_t>((test >> 17) & 3u);
        if (((test >> 14) & 1u) != 0u)
            stats.date++;
        ds.zmask = ctx.zbuf.zmask ? 1u : 0u;
        ds.fba = static_cast<uint8_t>(ctx.fba & 1u);

        // FBMSK is in 32-bit RGBA form (a set bit keeps the old value). Whole bytes map onto
        // glColorMask; anything finer is recorded and approximated as "write the byte".
        const uint32_t fbmsk = ctx.frame.fbmsk;
        uint8_t mask = 0;
        for (int c = 0; c < 4; ++c)
        {
            const uint32_t byte = (fbmsk >> (c * 8)) & 0xFFu;
            if (byte != 0xFFu)
                mask |= static_cast<uint8_t>(1u << c);
            if (byte != 0u && byte != 0xFFu)
                stats.partialFbmsk++;
        }
        ds.colorMask = mask;

        ds.abe = st.prim.abe ? 1u : 0u;
        if (ds.abe)
        {
            const uint64_t alpha = ctx.alpha;
            ds.blendA = static_cast<uint8_t>(alpha & 3u);
            ds.blendB = static_cast<uint8_t>((alpha >> 2) & 3u);
            ds.blendC = static_cast<uint8_t>((alpha >> 4) & 3u);
            ds.blendD = static_cast<uint8_t>((alpha >> 6) & 3u);
            ds.fix = static_cast<uint8_t>((alpha >> 32) & 0xFFu);
            if (st.pabe)
                stats.pabe++;
        }
        if ((st.colclamp & 1u) == 0u)
            stats.colclampWrap++;

        ds.fog = st.prim.fge ? 1u : 0u;
        ds.fogR = st.fogR;
        ds.fogG = st.fogG;
        ds.fogB = st.fogB;

        if (st.prim.tme)
        {
            ds.tfx = ctx.tex0.tfx;
            ds.tcc = ctx.tex0.tcc;
            ds.fst = st.prim.fst ? 1u : 0u;
            ds.filter = st.linearFilter ? 1u : 0u;
            const uint64_t clamp = ctx.clamp;
            ds.wrapModeU = static_cast<uint8_t>(clamp & 3u);
            ds.wrapModeV = static_cast<uint8_t>((clamp >> 2) & 3u);
            ds.wrapMinU = static_cast<uint16_t>((clamp >> 4) & 0x3FFu);
            ds.wrapMaxU = static_cast<uint16_t>((clamp >> 14) & 0x3FFu);
            ds.wrapMinV = static_cast<uint16_t>((clamp >> 24) & 0x3FFu);
            ds.wrapMaxV = static_cast<uint16_t>((clamp >> 34) & 0x3FFu);
            ds.wrapManual = (ds.wrapModeU >= 2u || ds.wrapModeV >= 2u) ? 1u : 0u;
            if (ds.wrapManual)
                stats.regionWrap++;
            ds.texture = resolveTexture(st, ds);
        }
        return ds;
    }

    // ---------------- vertices ----------------
    void pushVertex(const GSVertex &v, float ofx, float ofy, float zMax, uint8_t r, uint8_t g, uint8_t b, uint8_t a,
                    bool fst, float s, float t, float q)
    {
        Vertex out;
        out.x = v.x - ofx;
        out.y = v.y - ofy;
        out.z = static_cast<float>(std::min<double>(v.z, zMax));
        out.r = r;
        out.g = g;
        out.b = b;
        out.a = a;
        if (fst)
        {
            out.s = s;
            out.t = t;
            out.q = 1.0f;
        }
        else
        {
            out.s = s;
            out.t = t;
            out.q = q;
        }
        out.fog = static_cast<float>(v.fog);
        verts.push_back(out);
    }

    // ---------------- ready-made textures (session 28) ----------------
    // Creating a texture (glTexImage2D on a new name) now and then stalled NVIDIA's driver 10-15 ms
    // - a 64x64 or 128x128 texture, the decode itself 0.01-0.09 ms: the driver allocating video
    // memory. On the main thread that is a frame missing its refresh (Komputer Kontroller at 5x,
    // exclusive fullscreen: the frame queue fell behind). New textures now come from a small pool
    // per size, allocated right after a present (AfterPresent), when the next frame has ~16 ms to
    // spare; a size the pool did not have is remembered and kept stocked from then on.
    std::unordered_map<uint32_t, std::vector<GLuint>> texPool;
    std::vector<uint32_t> texPoolSizes;
    std::vector<uint32_t> texPoolZero;
    bool texPoolWarmed = false;
    uint64_t texPoolHits = 0, texPoolMisses = 0;

    static uint32_t poolKey(uint32_t w, uint32_t h) { return (w << 16) | h; }

    GLuint takePooledTexture(uint32_t w, uint32_t h)
    {
        const uint32_t key = poolKey(w, h);
        if (std::find(texPoolSizes.begin(), texPoolSizes.end(), key) == texPoolSizes.end())
            texPoolSizes.push_back(key);
        auto it = texPool.find(key);
        if (it == texPool.end() || it->second.empty())
        {
            ++texPoolMisses;
            return 0u;
        }
        const GLuint name = it->second.back();
        it->second.pop_back();
        ++texPoolHits;
        return name;
    }

    // The texture cache (session 30) only ever grew: ~150 new entries per play of a song (the game
    // places its textures and palettes a little differently each load), 426 -> 2,620 GL textures
    // over 15 plays of Mekon, with GPU time, frame catch-ups and the audio thread's wake-up gaps
    // all creeping up with it. Every 300 presents, textures no draw has sampled for 30 s are
    // deleted - each is only a copy of GS memory, decoded again if it is ever needed - and the
    // cached draw state is forgotten. PS2X_GPU_TEX_EVICT=0 = keep everything, as before.
    uint64_t texEvicted = 0, texRingGrown = 0, texRingInPlace = 0;
    static bool texRingEnabled()
    {
        static const bool s_on = []()
        {
            const char *value = std::getenv("PS2X_GPU_TEX_RING");
            return value == nullptr || *value != '0';
        }();
        return s_on;
    }
    void evictUnusedTextures()
    {
        ++texFrame;
        static const bool s_on = []()
        {
            const char *value = std::getenv("PS2X_GPU_TEX_EVICT");
            return value == nullptr || *value != '0';
        }();
        constexpr uint64_t kSweepEvery = 300u, kUnusedFor = 1800u;
        // Recorded draws may name a texture to evict: sweep only between segments (else next time).
        if (!s_on || !glReady || texFrame - texSweepFrame < kSweepEvery || !items.empty())
            return;
        texSweepFrame = texFrame;
        std::vector<GLuint> names;
        for (auto it = textures.begin(); it != textures.end();)
        {
            if (texFrame - it->second.lastUse > kUnusedFor)
            {
                for (uint32_t i = 0; i < it->second.ringCount; ++i)
                    names.push_back(it->second.ring[i]);
                it = textures.erase(it);
            }
            else
                ++it;
        }
        if (names.empty())
            return;
        glDeleteTextures(static_cast<GLsizei>(names.size()), names.data());
        haveLastGsState = false;
        appliedValid = false;
        texEvicted += names.size();
    }

    void refillTexturePool()
    {
        if (!glReady)
            return;
        if (!texPoolWarmed)
        {
            texPoolWarmed = true;
            static const uint32_t kWarm[][2] = {{16, 16}, {32, 32}, {64, 64}, {128, 128}, {256, 256}, {64, 32},
                                                {32, 64}, {128, 64}, {64, 128}, {256, 128}, {128, 256}};
            for (const auto &size : kWarm)
                if (std::find(texPoolSizes.begin(), texPoolSizes.end(), poolKey(size[0], size[1])) == texPoolSizes.end())
                    texPoolSizes.push_back(poolKey(size[0], size[1]));
        }
        constexpr size_t kSpares = 2u;
        constexpr int kPerFrame = 4;
        int made = 0;
        for (const uint32_t key : texPoolSizes)
        {
            const uint32_t w = key >> 16, h = key & 0xFFFFu;
            std::vector<GLuint> &spares = texPool[key];
            while (spares.size() < kSpares && made < kPerFrame)
            {
                // With pixels, so the driver allocates now, not at the first upload.
                texPoolZero.assign(static_cast<size_t>(w) * h, 0u);
                GLuint name = 0;
                glGenTextures(1, &name);
                glBindTexture(GL_TEXTURE_2D, name);
                glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, static_cast<GLsizei>(w), static_cast<GLsizei>(h), 0, GL_RGBA,
                             GL_UNSIGNED_BYTE, texPoolZero.data());
                spares.push_back(name);
                ++made;
            }
            if (made >= kPerFrame)
                break;
        }
        if (made > 0)
        {
            glBindTexture(GL_TEXTURE_2D, 0);
            appliedValid = false;
        }
    }

    // PS2X_CATCHUP_TRACE (diag, session 28): where a single slow draw command's time went.
    double lastDecodeMs = 0.0, lastTexUploadMs = 0.0;
    char lastTexDesc[96] = {};
    void addPrimitive(const PrimView &batch, uint64_t stateKey)
    {
        static const bool s_trace = []()
        {
            const char *value = std::getenv("PS2X_CATCHUP_TRACE");
            return (value != nullptr && *value != 0 && *value != '0') || capture::enabled();
        }();
        stats.prims++;
        DrawState ds;
        if (haveLastGsState && !targets[lastState.target].cpuDirty &&
            (stateKey == lastStateKey || std::memcmp(&batch.state, &lastGsState, sizeof(GSDrawState)) == 0))
        {
            ds = lastState;
            lastStateKey = stateKey;
        }
        else
        {
            const auto r0 = std::chrono::steady_clock::now();
            const uint64_t wbBefore = stats.writebacks, upBefore = stats.targetUploads, segBefore = stats.segments;
            lastDecodeMs = lastTexUploadMs = 0.0;
            lastTexDesc[0] = 0;
            ds = resolveState(batch.state);
            lastGsState = batch.state;
            lastState = ds;
            haveLastGsState = true;
            lastStateKey = stateKey;
            const double rms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - r0).count();
            if (s_trace && rms > 5.0)
                std::fprintf(stderr, "[gs-draw] resolve %.2f ms: texture decode %.2f + GL upload %.2f (%s) | writebacks %llu, "
                                     "target seeds %llu, segments ended %llu | target fbp=%u fbw=%u psm=0x%X\n",
                             rms, lastDecodeMs, lastTexUploadMs, lastTexDesc[0] ? lastTexDesc : "-",
                             (unsigned long long)(stats.writebacks - wbBefore), (unsigned long long)(stats.targetUploads - upBefore),
                             (unsigned long long)(stats.segments - segBefore), targets[ds.target].fbp, targets[ds.target].fbw,
                             targets[ds.target].psm);
        }

        // A render target sampled in place: rows it never drew but local memory has changed
        // since must be re-seeded first - if this primitive reaches them.
        if (ds.rttTarget != 0u && targets[ds.rttTarget - 1u].staleBelow)
        {
            const uint32_t rows = oldRttStaleRows() ? ds.texH : staleRowsSampled(batch, ds);
            static const bool s_trace = []()
            {
                const char *value = std::getenv("PS2X_CATCHUP_TRACE");
                return value != nullptr && *value != 0 && *value != '0';
            }();
            if (s_trace && rows > targets[ds.rttTarget - 1u].drawnRows)
            {
                const GSVertex &a = batch.vertices[0];
                const GSVertex &b = batch.vertices[batch.vertexCount > 1u ? 1u : 0u];
                std::fprintf(stderr, "[gs-stale] sampled to row %u (tex %ux%u fst=%u wrapV=%u, %u verts: t/q %.4f/%.4f %.4f/%.4f uv %u,%u %u,%u)\n",
                             rows, ds.texW, ds.texH, ds.fst, ds.wrapModeV, batch.vertexCount, a.t, a.q, b.t, b.q,
                             a.u, a.v, b.u, b.v);
            }
            refreshStaleRows(targets[ds.rttTarget - 1u], rows);
        }

        const GSDrawState &st = batch.state;
        const float ofx = static_cast<float>(st.context.xyoffset.ofx) / 16.0f;
        const float ofy = static_cast<float>(st.context.xyoffset.ofy) / 16.0f;
        const float zMax = static_cast<float>(ds.zMax);
        const bool fst = st.prim.fst;
        const bool gouraud = st.prim.iip;

        GLenum mode = GL_TRIANGLES;
        const uint32_t firstVertex = static_cast<uint32_t>(verts.size());
        const GSPrimType type = st.prim.type;

        auto texOf = [&](const GSVertex &v, float &s, float &t, float &q)
        {
            if (fst)
            {
                s = static_cast<float>(v.u) / 16.0f;
                t = static_cast<float>(v.v) / 16.0f;
                q = 1.0f;
            }
            else
            {
                s = v.s;
                t = v.t;
                q = v.q;
            }
        };

        if (type == GS_PRIM_SPRITE && batch.vertexCount >= 2u)
        {
            const GSVertex &a = batch.vertices[0];
            const GSVertex &b = batch.vertices[1];
            float s0, t0, q0, s1, t1, q1;
            texOf(a, s0, t0, q0);
            texOf(b, s1, t1, q1);
            // A sprite has no perspective: resolve STQ at its corners and interpolate linearly.
            if (!fst)
            {
                const float iq0 = (q0 != 0.0f) ? 1.0f / q0 : 1.0f;
                const float iq1 = (q1 != 0.0f) ? 1.0f / q1 : 1.0f;
                s0 *= iq0; t0 *= iq0; s1 *= iq1; t1 *= iq1;
                q0 = q1 = 1.0f;
            }
            GSVertex c00 = b, c10 = b, c01 = b, c11 = b; // flat colour, Z and fog from the last vertex
            c00.x = a.x; c00.y = a.y;
            c10.x = b.x; c10.y = a.y;
            c01.x = a.x; c01.y = b.y;
            c11.x = b.x; c11.y = b.y;
            const uint8_t r = b.r, g = b.g, bb = b.b, al = b.a;
            pushVertex(c00, ofx, ofy, zMax, r, g, bb, al, fst, s0, t0, q0);
            pushVertex(c10, ofx, ofy, zMax, r, g, bb, al, fst, s1, t0, q0);
            pushVertex(c01, ofx, ofy, zMax, r, g, bb, al, fst, s0, t1, q0);
            pushVertex(c10, ofx, ofy, zMax, r, g, bb, al, fst, s1, t0, q0);
            pushVertex(c11, ofx, ofy, zMax, r, g, bb, al, fst, s1, t1, q0);
            pushVertex(c01, ofx, ofy, zMax, r, g, bb, al, fst, s0, t1, q0);
        }
        else if (batch.vertexCount >= 3u)
        {
            const GSVertex &last = batch.vertices[2];
            for (int i = 0; i < 3; ++i)
            {
                const GSVertex &v = batch.vertices[static_cast<size_t>(i)];
                const GSVertex &c = gouraud ? v : last;
                float s, t, q;
                texOf(v, s, t, q);
                pushVertex(v, ofx, ofy, zMax, c.r, c.g, c.b, c.a, fst, s, t, q);
            }
        }
        else if (batch.vertexCount == 2u)
        {
            mode = GL_LINES;
            stats.lines++;
            const GSVertex &last = batch.vertices[1];
            for (int i = 0; i < 2; ++i)
            {
                const GSVertex &v = batch.vertices[static_cast<size_t>(i)];
                const GSVertex &c = gouraud ? v : last;
                float s, t, q;
                texOf(v, s, t, q);
                pushVertex(v, ofx, ofy, zMax, c.r, c.g, c.b, c.a, fst, s, t, q);
            }
        }
        else if (batch.vertexCount == 1u)
        {
            mode = GL_POINTS;
            stats.points++;
            const GSVertex &v = batch.vertices[0];
            float s, t, q;
            texOf(v, s, t, q);
            pushVertex(v, ofx, ofy, zMax, v.r, v.g, v.b, v.a, fst, s, t, q);
        }
        else
        {
            return;
        }

        const uint32_t count = static_cast<uint32_t>(verts.size()) - firstVertex;
        if (!items.empty() && items.back().mode == mode &&
            std::memcmp(&items.back().state, &ds, sizeof(DrawState)) == 0)
        {
            items.back().count += count;
        }
        else
        {
            if (breakStatsOn() && !items.empty())
                noteBreak(items.back(), ds, mode);
            DrawItem item;
            item.state = ds;
            item.mode = mode;
            item.first = firstVertex;
            item.count = count;
            items.push_back(item);
        }

        // Dirty rectangle: the primitive's bounds clipped to the scissor.
        float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
        for (uint32_t i = firstVertex; i < verts.size(); ++i)
        {
            x0 = std::min(x0, verts[i].x);
            y0 = std::min(y0, verts[i].y);
            x1 = std::max(x1, verts[i].x);
            y1 = std::max(y1, verts[i].y);
        }
        Target &t = targets[ds.target];
        markDirty(t,
                  std::max(static_cast<int>(x0) - 1, static_cast<int>(ds.sx0)),
                  std::max(static_cast<int>(y0) - 1, static_cast<int>(ds.sy0)),
                  std::min(static_cast<int>(x1) + 2, static_cast<int>(ds.sx1) + 1),
                  std::min(static_cast<int>(y1) + 2, static_cast<int>(ds.sy1) + 1));
    }

    // ---------------- GL state ----------------
    static bool blendFactors(const DrawState &s, GLenum &eq, GLenum &src, GLenum &dst)
    {
        // Cv = (A - B) * C + D with A/B/D in {Cs, Cd, 0} (0, 1, 2) and C in {As, Ad, FIX}.
        GLenum cf = GL_SRC1_ALPHA, cfInv = GL_ONE_MINUS_SRC1_ALPHA;
        if (s.blendC == 1u)
        {
            cf = GL_DST_ALPHA;
            cfInv = GL_ONE_MINUS_DST_ALPHA;
        }
        else if (s.blendC == 2u)
        {
            cf = GL_CONSTANT_ALPHA;
            cfInv = GL_ONE_MINUS_CONSTANT_ALPHA;
        }
        const uint8_t a = s.blendA == 3u ? 2u : s.blendA;
        const uint8_t b = s.blendB == 3u ? 2u : s.blendB;
        const uint8_t d = s.blendD == 3u ? 2u : s.blendD;
        eq = GL_FUNC_ADD;
        if (a == b)
        {
            src = (d == 0u) ? GL_ONE : GL_ZERO;
            dst = (d == 1u) ? GL_ONE : GL_ZERO;
            return true;
        }
        if (a == 0u && b == 1u && d == 1u) { src = cf; dst = cfInv; return true; }            // lerp
        if (a == 0u && b == 2u && d == 1u) { src = cf; dst = GL_ONE; return true; }           // add
        if (a == 0u && b == 2u && d == 2u) { src = cf; dst = GL_ZERO; return true; }
        if (a == 2u && b == 0u && d == 1u) { eq = GL_FUNC_REVERSE_SUBTRACT; src = cf; dst = GL_ONE; return true; }
        if (a == 1u && b == 0u && d == 0u) { src = cfInv; dst = cf; return true; }
        if (a == 0u && b == 1u && d == 2u) { eq = GL_FUNC_SUBTRACT; src = cf; dst = cf; return true; }
        if (a == 1u && b == 2u && d == 0u) { src = GL_ONE; dst = cf; return true; }
        if (a == 1u && b == 0u && d == 2u) { eq = GL_FUNC_REVERSE_SUBTRACT; src = cf; dst = cf; return true; }
        if (a == 2u && b == 1u && d == 1u) { src = GL_ZERO; dst = cfInv; return true; }
        if (a == 2u && b == 1u && d == 0u) { eq = GL_FUNC_SUBTRACT; src = GL_ONE; dst = cf; return true; }
        if (a == 2u && b == 0u && d == 0u) { src = cfInv; dst = GL_ZERO; return true; }
        src = cf; // not expressible in fixed function: approximate as lerp and count it
        dst = cfInv;
        return false;
    }

    void applyState(const DrawState &s, int pass)
    {
        const Target &t = targets[s.target];
        const GLuint fbo = fboFor(s.target, s.depth);
        if (fbo != appliedFbo)
        {
            glBindFramebuffer(GL_FRAMEBUFFER, fbo);
            // GS units in (uTargetSize), N x pixels out.
            glViewport(0, 0, static_cast<GLsizei>(t.width * scale), static_cast<GLsizei>(t.height * scale));
            glUniform2f(uTargetSize, static_cast<float>(t.width), static_cast<float>(t.height));
            appliedFbo = fbo;
        }
        if (appliedValid && pass == appliedPass && std::memcmp(&s, &applied, sizeof(DrawState)) == 0)
            return;

        if (!stateCacheOn())
        {
            const int n = static_cast<int>(scale);
            glScissor(s.sx0 * n, s.sy0 * n, std::max<int>(0, static_cast<int>(s.sx1) - s.sx0 + 1) * n,
                      std::max<int>(0, static_cast<int>(s.sy1) - s.sy0 + 1) * n);

            // Depth: larger Z is nearer on the GS, so its GEQUAL/GREATER map straight across.
            static const GLenum kDepthFunc[4] = {GL_NEVER, GL_ALWAYS, GL_GEQUAL, GL_GREATER};
            glDepthFunc(s.zte ? kDepthFunc[s.ztst & 3u] : GL_ALWAYS);
            bool depthWrite = !s.zmask;
            uint8_t colorMask = s.colorMask;
            const bool twoPass = s.ate && s.atst != 1u && s.afail != 0u;
            if (pass == 1)
            {
                switch (s.afail)
                {
                case 1: depthWrite = false; break;                                 // FB_ONLY
                case 2: colorMask = 0u; break;                                     // ZB_ONLY
                case 3: depthWrite = false; colorMask &= 0x7u; break;              // RGB_ONLY
                default: break;
                }
            }
            glDepthMask(depthWrite ? GL_TRUE : GL_FALSE);
            glColorMask((colorMask & 1u) ? GL_TRUE : GL_FALSE, (colorMask & 2u) ? GL_TRUE : GL_FALSE,
                        (colorMask & 4u) ? GL_TRUE : GL_FALSE, (colorMask & 8u) ? GL_TRUE : GL_FALSE);

            if (s.abe)
            {
                GLenum eq = GL_FUNC_ADD, src = GL_ONE, dst = GL_ZERO;
                if (!blendFactors(s, eq, src, dst))
                    stats.unsupportedBlend++;
                if (s.blendC == 1u)
                    stats.destAlphaFactor++;
                glEnable(GL_BLEND);
                glBlendEquationSeparate(eq, GL_FUNC_ADD);
                glBlendFuncSeparate(src, dst, GL_ONE, GL_ZERO); // the GS writes As, it never blends alpha
                glBlendColor(0.0f, 0.0f, 0.0f, std::min(1.0f, static_cast<float>(s.fix) / 128.0f));
            }
            else
            {
                glDisable(GL_BLEND);
            }

            glUniform1i(uTextured, s.texture != 0u ? 1 : 0);
            glUniform1i(uFst, s.fst);
            glUniform1i(uTfx, s.tfx);
            glUniform1i(uTcc, s.tcc);
            glUniform1i(uFog, s.fog);
            glUniform3f(uFogCol, s.fogR, s.fogG, s.fogB);
            glUniform1i(uAte, (s.ate && s.atst != 1u) ? 1 : 0);
            glUniform1i(uAtst, s.atst);
            glUniform1i(uAref, s.aref);
            glUniform1i(uAfailPass, twoPass ? pass : 0);
            glUniform1i(uFba, s.fba);
            glUniform1i(uTarget16, isPsm16(t.psm) ? 1 : 0);
            glUniform1i(uBlend, s.abe);
            glUniform1f(uZMax, static_cast<float>(s.zMax));
            if (s.texture != 0u)
            {
                glActiveTexture(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D, s.texture);
                const GLint filter = s.filter ? GL_LINEAR : GL_NEAREST;
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, s.wrapModeU == 1u ? GL_CLAMP_TO_EDGE : GL_REPEAT);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, s.wrapModeV == 1u ? GL_CLAMP_TO_EDGE : GL_REPEAT);
                glUniform2f(uTexSize, static_cast<float>(s.texW), static_cast<float>(s.texH));
                glUniform1i(uWrapManual, s.wrapManual);
                glUniform4i(uWrapU, s.wrapModeU, s.wrapMinU, s.wrapMaxU, s.texW);
                glUniform4i(uWrapV, s.wrapModeV, s.wrapMinV, s.wrapMaxV, s.texH);
                glUniform1i(uRtt, s.rtt);
                if (s.rtt != 0u)
                {
                    glUniform2f(uSampleSize, static_cast<float>(s.sampW), static_cast<float>(s.sampH));
                    glUniform3i(uTexa, s.ta0, s.ta1, s.aem);
                }
            }
        }
        else
        {
            // Session 32: only what changed goes to the driver (AMD's and Intel's GL drivers do that
            // work on this thread - the laptops' main thread), filter and wrap come from sampler
            // objects (no glTexParameteri per draw), and a draw that neither tests nor writes depth
            // runs with the depth test OFF: the 32-bit depth buffer is not touched for it at all -
            // a read and a write per pixel saved at full internal resolution (the HUD, glows,
            // movie panels, every 2D sprite). PS2X_GPU_STATE_CACHE=0 is the old path.
            const bool full = !shadowValid || !appliedValid;
            if (full)
                shadow.depthKnown = shadow.blendKnown = shadow.textureKnown = false;
            const int n = static_cast<int>(scale);
            const GLint sc[4] = {s.sx0 * n, s.sy0 * n, std::max<int>(0, static_cast<int>(s.sx1) - s.sx0 + 1) * n,
                                 std::max<int>(0, static_cast<int>(s.sy1) - s.sy0 + 1) * n};
            if (full || std::memcmp(sc, shadow.scissor, sizeof(sc)) != 0)
            {
                glScissor(sc[0], sc[1], sc[2], sc[3]);
                std::memcpy(shadow.scissor, sc, sizeof(sc));
            }
            static const GLenum kDepthFuncs[4] = {GL_NEVER, GL_ALWAYS, GL_GEQUAL, GL_GREATER};
            const GLenum depthFunc = s.zte ? kDepthFuncs[s.ztst & 3u] : GL_ALWAYS;
            bool depthWrite = !s.zmask;
            uint8_t colorMask = s.colorMask;
            const bool twoPass = s.ate && s.atst != 1u && s.afail != 0u;
            if (pass == 1)
            {
                switch (s.afail)
                {
                case 1: depthWrite = false; break;                    // FB_ONLY
                case 2: colorMask = 0u; break;                        // ZB_ONLY
                case 3: depthWrite = false; colorMask &= 0x7u; break; // RGB_ONLY
                default: break;
                }
            }
            const bool depthTest = depthFunc != GL_ALWAYS || depthWrite;
            if (full || depthTest != shadow.depthTest)
            {
                if (depthTest)
                    glEnable(GL_DEPTH_TEST);
                else
                    glDisable(GL_DEPTH_TEST);
                shadow.depthTest = depthTest;
            }
            if (depthTest)
            {
                if (!shadow.depthKnown || shadow.depthFunc != depthFunc)
                {
                    glDepthFunc(depthFunc);
                    shadow.depthFunc = depthFunc;
                }
                if (!shadow.depthKnown || shadow.depthMask != depthWrite)
                {
                    glDepthMask(depthWrite ? GL_TRUE : GL_FALSE);
                    shadow.depthMask = depthWrite;
                }
                shadow.depthKnown = true;
            }
            if (full || shadow.colorMask != colorMask)
            {
                glColorMask((colorMask & 1u) ? GL_TRUE : GL_FALSE, (colorMask & 2u) ? GL_TRUE : GL_FALSE,
                            (colorMask & 4u) ? GL_TRUE : GL_FALSE, (colorMask & 8u) ? GL_TRUE : GL_FALSE);
                shadow.colorMask = colorMask;
            }
            if (s.abe)
            {
                GLenum eq = GL_FUNC_ADD, src = GL_ONE, dst = GL_ZERO;
                if (!blendFactors(s, eq, src, dst))
                    stats.unsupportedBlend++;
                if (s.blendC == 1u)
                    stats.destAlphaFactor++;
                if (full || !shadow.blend)
                {
                    glEnable(GL_BLEND);
                    shadow.blend = true;
                }
                if (!shadow.blendKnown || shadow.eq != eq)
                {
                    glBlendEquationSeparate(eq, GL_FUNC_ADD);
                    shadow.eq = eq;
                }
                if (!shadow.blendKnown || shadow.src != src || shadow.dst != dst)
                {
                    glBlendFuncSeparate(src, dst, GL_ONE, GL_ZERO); // the GS writes As, it never blends alpha
                    shadow.src = src;
                    shadow.dst = dst;
                }
                const float alpha = std::min(1.0f, static_cast<float>(s.fix) / 128.0f);
                if (!shadow.blendKnown || shadow.blendAlpha != alpha)
                {
                    glBlendColor(0.0f, 0.0f, 0.0f, alpha);
                    shadow.blendAlpha = alpha;
                }
                shadow.blendKnown = true;
            }
            else if (full || shadow.blend)
            {
                glDisable(GL_BLEND);
                shadow.blend = false;
            }

            u1i(uTextured, s.texture != 0u ? 1 : 0);
            u1i(uFst, s.fst);
            u1i(uTfx, s.tfx);
            u1i(uTcc, s.tcc);
            u1i(uFog, s.fog);
            u3f(uFogCol, s.fogR, s.fogG, s.fogB);
            u1i(uAte, (s.ate && s.atst != 1u) ? 1 : 0);
            u1i(uAtst, s.atst);
            u1i(uAref, s.aref);
            u1i(uAfailPass, twoPass ? pass : 0);
            u1i(uFba, s.fba);
            u1i(uTarget16, isPsm16(t.psm) ? 1 : 0);
            u1i(uBlend, s.abe);
            u1f(uZMax, static_cast<float>(s.zMax));
            if (s.texture != 0u)
            {
                if (!shadow.textureKnown || shadow.texture != s.texture)
                {
                    glActiveTexture(GL_TEXTURE0);
                    glBindTexture(GL_TEXTURE_2D, s.texture);
                    shadow.texture = s.texture;
                }
                const uint32_t si = (s.filter ? 1u : 0u) | (s.wrapModeU == 1u ? 2u : 0u) | (s.wrapModeV == 1u ? 4u : 0u);
                if (samplers[0] != 0u)
                {
                    if (!shadow.textureKnown || shadow.sampler != samplers[si])
                    {
                        glBindSampler(0, samplers[si]);
                        shadow.sampler = samplers[si];
                    }
                }
                else
                {
                    const GLint filter = s.filter ? GL_LINEAR : GL_NEAREST;
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, s.wrapModeU == 1u ? GL_CLAMP_TO_EDGE : GL_REPEAT);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, s.wrapModeV == 1u ? GL_CLAMP_TO_EDGE : GL_REPEAT);
                }
                shadow.textureKnown = true;
                u2f(uTexSize, static_cast<float>(s.texW), static_cast<float>(s.texH));
                u1i(uWrapManual, s.wrapManual);
                u4i(uWrapU, s.wrapModeU, s.wrapMinU, s.wrapMaxU, s.texW);
                u4i(uWrapV, s.wrapModeV, s.wrapMinV, s.wrapMaxV, s.texH);
                u1i(uRtt, s.rtt);
                if (s.rtt != 0u)
                {
                    u2f(uSampleSize, static_cast<float>(s.sampW), static_cast<float>(s.sampH));
                    u3i(uTexa, s.ta0, s.ta1, s.aem);
                }
            }
            shadowValid = true;
        }
        applied = s;
        appliedPass = pass;
        appliedValid = true;
    }

    // raylib's viewport, restored by endGlWork. Read with glGetIntegerv only after
    // GSGpuBackendInvalidateHostViewport (session 20): with NVIDIA's threaded driver every glGet*
    // waits for the driver thread to drain its queue, and behind a paced swap that took up to ~4 ms
    // - on every execution, ~500 of them per second while the host loop waited for the next VBlank
    // (the main thread spent 1.5 s of every 2 s there, drifting with the loop's phase against the
    // display: Synthesized's "slower, then faster" stutter).
    GLint hostViewport[4] = {0, 0, 0, 0};
    uint32_t hostViewportSerial = 0u; // 0 = never read
    void beginGlWork(GLint savedViewport[4])
    {
        const uint32_t serial = g_hostViewportSerial.load(std::memory_order_acquire);
        if (hostViewportSerial != serial || hostViewportUncached())
        {
            glGetIntegerv(GL_VIEWPORT, hostViewport);
            hostViewportSerial = serial;
        }
        std::memcpy(savedViewport, hostViewport, sizeof(hostViewport));
        glUseProgram(program);
        glUniform1i(uTexture, 0);
        glBindVertexArray(vao);
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glDisable(GL_CULL_FACE);
        glEnable(GL_DEPTH_TEST);
        glEnable(GL_SCISSOR_TEST);
        appliedValid = false;
        appliedFbo = 0xFFFFFFFFu;
    }

    // Leave GL the way raylib expects it: default framebuffer, its viewport, alpha blending,
    // back-face culling, no depth or scissor test, nothing of ours bound.
    void endGlWork(const GLint savedViewport[4])
    {
        if (samplers[0] != 0u)
            glBindSampler(0, 0); // raylib's textures keep their own filtering
        shadowValid = false;
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(savedViewport[0], savedViewport[1], savedViewport[2], savedViewport[3]);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_SCISSOR_TEST);
        glDepthMask(GL_TRUE);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glEnable(GL_BLEND);
        glBlendEquation(GL_FUNC_ADD);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        glEnable(GL_CULL_FACE);
        glBindVertexArray(0);
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        glUseProgram(0);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, 0);
        glPixelStorei(GL_PACK_ALIGNMENT, 4);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    }

    // Issue everything accumulated since the last boundary: one VBO upload, then the draws.
    void endSegment()
    {
        if (items.empty())
        {
            verts.clear();
            return;
        }
        glBindVertexArray(vao);
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(verts.size() * sizeof(Vertex)), verts.data(), GL_STREAM_DRAW);
        shadowValid = false; // session 32: see applyState
        for (const DrawItem &item : items)
        {
            const DrawState &s = item.state;
            const bool twoPass = s.ate && s.atst != 1u && s.afail != 0u;
            int prof = -1;
            if (gpuprof::on())
            {
                float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
                for (uint32_t v = item.first; v < item.first + item.count && v < verts.size(); ++v)
                {
                    x0 = std::min(x0, verts[v].x);
                    y0 = std::min(y0, verts[v].y);
                    x1 = std::max(x1, verts[v].x);
                    y1 = std::max(y1, verts[v].y);
                }
                const Target &t = targets[s.target];
                char key[96];
                std::snprintf(key, sizeof(key), "draw fbp=%u fbw=%u psm=%X %s%s%s", t.fbp, t.fbw, t.psm,
                              s.abe ? "blend " : "", s.rtt ? "rtt " : (s.texture ? "tex " : ""), twoPass ? "2pass" : "");
                prof = gpuprof::begin(key, "%s | %u verts, box %.0fx%.0f at %.0f,%.0f, tex %ux%u, z %s", key, item.count,
                                      x1 - x0, y1 - y0, x0, y0, s.texW, s.texH, s.zte ? "test" : "-");
            }
            applyState(s, 0);
            glDrawArrays(item.mode, static_cast<GLint>(item.first), static_cast<GLsizei>(item.count));
            stats.drawCalls++;
            if (twoPass)
            {
                applyState(s, 1);
                glDrawArrays(item.mode, static_cast<GLint>(item.first), static_cast<GLsizei>(item.count));
                stats.drawCalls++;
            }
            gpuprof::end(prof);
        }
        stats.items += items.size();
        stats.segments++;
        items.clear();
        verts.clear();
    }

    // ---------------- non-draw commands ----------------
    void doTransfer(const GSTransferCommand &command)
    {
        stats.transfers++;
        endSegment();
        const GSBitBltBuf &b = command.bitbltbuf;
        uint32_t d0 = 0, d1 = 0, s0 = 0, s1 = 0;
        pageSpan(b.dbp, b.dbw, b.dpsm, static_cast<uint32_t>(command.trxpos.dsay) + command.trxreg.rrh, d0, d1);
        pageSpan(b.sbp, b.sbw, b.spsm, static_cast<uint32_t>(command.trxpos.ssay) + command.trxreg.rrh, s0, s1);
        // Block-exact like texture reads (session 19, 4 #172): the game uploads textures into the
        // unused blocks of its small targets' pages (xdst was 5-66 readbacks per 2 s in Cool Baby).
        const uint32_t rrw = command.trxreg.rrw, rrh = command.trxreg.rrh;
        if (command.direction == 1u || command.direction == 2u)
        {
            wbReason = 4;
            // the source must hold what the GPU drew
            writebackOverlappingRead(s0, s1, b.sbp, b.sbw, b.spsm, rrw, rrh, -1, "XSRC",
                                     command.trxpos.ssax, command.trxpos.ssay);
        }
        if (command.direction == 0u || command.direction == 2u)
        {
            wbReason = 5;
            // a partial overwrite must land on the GPU's pixels
            writebackOverlappingRead(d0, d1, b.dbp, b.dbw, b.dpsm, rrw, rrh, -1, "XDST",
                                     command.trxpos.dsax, command.trxpos.dsay);
        }
        wbReason = 0;
        uploadCommand = command;
        ++uploadSerial;
        cpu.BeginTransfer(command);
        if (command.direction == 2u)
        {
            bumpPages(d0, d1);
            markTargetsCpuDirty(d0, d1);
        }
        uploadPage0 = d0;
        uploadPage1 = d1;
        uploadCommand = command;
        ++uploadSerial;
    }

    void doUpload(const std::vector<uint8_t> &bytes)
    {
        // PS2X_CATCHUP_TRACE (diag, session 29): Gameboyz at 4K had single uploads of 13-20 ms on
        // the main thread - which part.
        static const bool s_trace = []()
        {
            const char *value = std::getenv("PS2X_CATCHUP_TRACE");
            return value != nullptr && *value != 0 && *value != '0';
        }();
        const auto t0 = std::chrono::steady_clock::now();
        stats.uploads++;
        endSegment();
        const auto t1 = std::chrono::steady_clock::now();
        cpu.UploadImage(bytes.data(), static_cast<uint32_t>(bytes.size()));
        const auto t2 = std::chrono::steady_clock::now();
        bumpPages(uploadPage0, uploadPage1);
        markTargetsCpuDirty(uploadPage0, uploadPage1);
        if (s_trace)
        {
            const auto t3 = std::chrono::steady_clock::now();
            const double total = std::chrono::duration<double, std::milli>(t3 - t0).count();
            if (total > 3.0)
            {
                const GSBitBltBuf &b = uploadCommand.bitbltbuf;
                std::fprintf(stderr, "[gs-upload] %.2f ms: pending draws %.2f, GS memory write %.2f, targets %.2f | %zu bytes to "
                                     "dbp=%u dbw=%u dpsm=0x%X %ux%u at %u,%u\n",
                             total, std::chrono::duration<double, std::milli>(t1 - t0).count(),
                             std::chrono::duration<double, std::milli>(t2 - t1).count(),
                             std::chrono::duration<double, std::milli>(t3 - t2).count(), bytes.size(), b.dbp, b.dbw, b.dpsm,
                             uploadCommand.trxreg.rrw, uploadCommand.trxreg.rrh, uploadCommand.trxpos.dsax,
                             uploadCommand.trxpos.dsay);
            }
        }
    }

    void doClear(const GSContext &ctx, uint32_t rgba)
    {
        stats.clears++;
        endSegment();
        const int32_t ti = ensureTarget(ctx.frame.fbp, ctx.frame.fbw, ctx.frame.psm);
        growTarget(ti, static_cast<uint32_t>(ctx.scissor.y1) + 1u); // session 28
        Target &t = targets[ti];
        if (ctx.frame.fbmsk != 0u)
        {
            // Masked clears keep part of each old pixel: do them on the CPU model, exactly.
            stats.clearFallbacks++;
            wbReason = 7;
            writeback(t);
            wbReason = 0;
            cpu.ClearFramebuffer(ctx, rgba);
            uint32_t p0 = 0, p1 = 0;
            targetPages(t, p0, p1);
            bumpPages(p0, p1);
            t.cpuDirty = true;
            return;
        }
        if (t.cpuDirty)
            uploadTarget(t);
        flushPendingSeeds(t);
        refreshStaleRows(t, static_cast<uint32_t>(ctx.scissor.y1) + 1u);
        uint8_t a = static_cast<uint8_t>(rgba >> 24u);
        if ((ctx.fba & 1ull) != 0ull && ctx.frame.psm != GS_PSM_CT24)
            a |= 0x80u;
        glBindFramebuffer(GL_FRAMEBUFFER, t.readFbo);
        appliedFbo = 0xFFFFFFFFu;
        appliedValid = false;
        const int n = static_cast<int>(scale);
        glScissor(ctx.scissor.x0 * n, ctx.scissor.y0 * n, (ctx.scissor.x1 - ctx.scissor.x0 + 1) * n,
                  (ctx.scissor.y1 - ctx.scissor.y0 + 1) * n);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glClearColor(static_cast<float>(rgba & 0xFFu) / 255.0f, static_cast<float>((rgba >> 8) & 0xFFu) / 255.0f,
                     static_cast<float>((rgba >> 16) & 0xFFu) / 255.0f, static_cast<float>(a) / 255.0f);
        const int prof = gpuprof::begin("clear", "clear fbp=%u fbw=%u psm=%X %dx%d", t.fbp, t.fbw, t.psm,
                                        ctx.scissor.x1 - ctx.scissor.x0 + 1, ctx.scissor.y1 - ctx.scissor.y0 + 1);
        glClear(GL_COLOR_BUFFER_BIT);
        gpuprof::end(prof);
        markDirty(t, ctx.scissor.x0, ctx.scissor.y0, ctx.scissor.x1 + 1, ctx.scissor.y1 + 1);
    }

    void doReset()
    {
        endSegment();
        cpu.Reset();
        for (Target &t : targets)
        {
            t.gpuDirty = false;
            t.cpuDirty = true;
            t.dx0 = t.dy0 = 0xFFFFFFFFu;
            t.dx1 = t.dy1 = 0u;
        }
        bumpPages(0u, kPageCount);
        haveLastGsState = false;
    }

    // Without GL (before the window exists, or if it failed) the CPU model runs everything.
    void executeWithoutGl(CommandList &list)
    {
        for (const uint32_t entry : list.order)
        {
            const uint32_t kind = entry >> 28;
            const uint32_t index = entry & 0x0FFFFFFFu;
            switch (kind)
            {
            case kDraw:
                if (glTried && !glReady)
                {
                    // GL failed: rasterize on the CPU instead
                    const RecordedPrim &prim = list.draws[index];
                    GSPrimitiveBatch batch;
                    batch.vertices = prim.vertices;
                    batch.vertexCount = prim.vertexCount;
                    batch.state = list.states[prim.state];
                    cpu.Submit(batch);
                }
                else
                    stats.droppedNoGl++;
                break;
            case kTransfer: cpu.BeginTransfer(list.transfers[index]); break;
            case kUpload: cpu.UploadImage(list.uploads[index].data(), static_cast<uint32_t>(list.uploads[index].size())); break;
            case kClear: cpu.ClearFramebuffer(list.clears[index].first, list.clears[index].second); break;
            case kReset: cpu.Reset(); break;
            default: break;
            }
        }
    }

    // PS2X_TEST_GPU_BURN (see gpuBurnPerPrim): a dependent sin chain per fragment of a 64 x 64
    // target - latency-bound, so its GPU time follows the iteration count, not the GPU's width.
    GLuint burnProgram = 0, burnVao = 0, burnTex = 0, burnFbo = 0;
    GLint uBurnIter = -1;
    bool burnTried = false;
    void burnGpu(uint64_t prims)
    {
        if (prims == 0u)
            return;
        if (!burnTried)
        {
            burnTried = true;
            static const char *kBurnFragmentShader = R"(#version 330 core
uniform int uIter;
out vec4 color;
void main()
{
    float v = gl_FragCoord.x * 0.001 + gl_FragCoord.y * 0.002;
    for (int i = 0; i < uIter; ++i)
        v = sin(v) * 1.0001 + 0.25;
    color = vec4(v, v, v, 1.0);
}
)";
            const GLuint vs = compile(GL_VERTEX_SHADER, kPresentVertexShader);
            const GLuint fs = compile(GL_FRAGMENT_SHADER, kBurnFragmentShader);
            if (vs && fs)
            {
                burnProgram = glCreateProgram();
                glAttachShader(burnProgram, vs);
                glAttachShader(burnProgram, fs);
                glLinkProgram(burnProgram);
                GLint ok = 0;
                glGetProgramiv(burnProgram, GL_LINK_STATUS, &ok);
                if (!ok)
                {
                    glDeleteProgram(burnProgram);
                    burnProgram = 0;
                }
            }
            if (vs)
                glDeleteShader(vs);
            if (fs)
                glDeleteShader(fs);
            if (burnProgram != 0u)
            {
                uBurnIter = glGetUniformLocation(burnProgram, "uIter");
                glGenVertexArrays(1, &burnVao);
                glGenTextures(1, &burnTex);
                glBindTexture(GL_TEXTURE_2D, burnTex);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
                glBindTexture(GL_TEXTURE_2D, 0);
                glGenFramebuffers(1, &burnFbo);
                glBindFramebuffer(GL_FRAMEBUFFER, burnFbo);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, burnTex, 0);
            }
            std::fprintf(stderr, "[gpu] PS2X_TEST_GPU_BURN=%u iterations per primitive: %s\n", gpuBurnPerPrim(),
                         burnProgram != 0u ? "on" : "shader failed - off");
        }
        if (burnProgram == 0u)
            return;
        glBindFramebuffer(GL_FRAMEBUFFER, burnFbo);
        glViewport(0, 0, 64, 64);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_BLEND);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glUseProgram(burnProgram);
        glBindVertexArray(burnVao);
        uint64_t iterations = prims * gpuBurnPerPrim();
        while (iterations != 0u) // in draws of at most 2^18 iterations (a few ms each)
        {
            const uint64_t chunk = std::min<uint64_t>(iterations, 1ull << 18);
            glUniform1i(uBurnIter, static_cast<GLint>(chunk));
            glDrawArrays(GL_TRIANGLES, 0, 3);
            iterations -= chunk;
        }
        // Everything the draws assume about GL is stale now (endGlWork restores raylib's state).
        appliedValid = false;
        appliedFbo = 0xFFFFFFFFu;
        shadowValid = false;
    }

    void execute(CommandList &list, bool writebackAfter)
    {
        std::lock_guard<std::mutex> execLock(execMutex);
        const auto start = std::chrono::steady_clock::now();
        const bool haveGl = glAvailable() && ensureGl();
        ++executionSerial; // state indices restart with every list
        if (!haveGl)
        {
            executeWithoutGl(list);
            return;
        }
        GLint viewport[4] = {0, 0, 0, 0};
        beginGlWork(viewport);
        applyRequestedScale();
        // PS2X_CATCHUP_TRACE (diag, session 28): where a long execution's CPU time went, by command
        // kind - a 17-20 ms one on the main thread is what makes a frame miss its refresh.
        static const bool s_breakdown = []()
        {
            const char *value = std::getenv("PS2X_CATCHUP_TRACE");
            return value != nullptr && *value != 0 && *value != '0';
        }();
        double kindMs[5] = {}, kindMaxMs[5] = {};
        uint32_t kindCount[5] = {};
        const uint64_t decodesBefore = stats.texDecodes, texelsBefore = stats.texTexels, segsBefore = stats.segments;
        const uint64_t primsBefore = stats.prims;
        const uint64_t hitsBefore = stats.texHashHits, hitTexelsBefore = stats.texHashTexels;
        const double decodeMsBefore = stats.texDecodeMs;
        const size_t targetsBefore = targets.size();
        for (const uint32_t entry : list.order)
        {
            const uint32_t kind = entry >> 28;
            const uint32_t index = entry & 0x0FFFFFFFu;
            const auto k0 = s_breakdown ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            switch (kind)
            {
            case kDraw:
            {
                const RecordedPrim &prim = list.draws[index];
                addPrimitive(PrimView{prim.vertices, prim.vertexCount, list.states[prim.state]},
                             (executionSerial << 32) | prim.state);
                break;
            }
            case kTransfer: doTransfer(list.transfers[index]); break;
            case kUpload: doUpload(list.uploads[index]); break;
            case kClear: doClear(list.clears[index].first, list.clears[index].second); break;
            case kReset: doReset(); break;
            default: break;
            }
            if (s_breakdown && kind < 5u)
            {
                const double kms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - k0).count();
                kindMs[kind] += kms;
                kindMaxMs[kind] = std::max(kindMaxMs[kind], kms);
                ++kindCount[kind];
            }
        }
        const auto endSegStart = std::chrono::steady_clock::now();
        endSegment();
        if (writebackAfter)
            writebackAll();
        if (gpuBurnPerPrim() != 0u)
            burnGpu(stats.prims - primsBefore);
        {
            // PS2X_TEST_EXEC_SPIN_NS=<ns per primitive> (test only, session 34): the main thread spins
            // that long per primitive executed - a PC whose driver makes each draw expensive (a
            // 120 Hz AMD laptop: ~250 ns per primitive, a fast desktop ~60), to reproduce its frame timing.
            static const int64_t s_spinNs = []()
            {
                const char *value = std::getenv("PS2X_TEST_EXEC_SPIN_NS");
                return value != nullptr ? std::strtoll(value, nullptr, 10) : 0ll;
            }();
            if (s_spinNs > 0)
            {
                const auto until = std::chrono::steady_clock::now() +
                                   std::chrono::nanoseconds(s_spinNs * static_cast<int64_t>(stats.prims - primsBefore));
                while (std::chrono::steady_clock::now() < until)
                {
                }
            }
        }
        endGlWork(viewport);
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        // Session 32: capturing, a long execution is still logged - its total, without the
        // per-command timing (two clock reads per primitive).
        static const bool s_captureLong = capture::enabled();
        if (!s_breakdown && s_captureLong && ms > 8.0)
            std::fprintf(stderr, "[gs-exec] %.2f ms: %zu commands (%zu draws, %zu transfers, %zu uploads) | tex decodes %llu (%llu texels), "
                                 "hash hits %llu (%llu texels), segments %llu, new targets %zu\n",
                         ms, list.order.size(), list.draws.size(), list.transfers.size(), list.uploads.size(),
                         (unsigned long long)(stats.texDecodes - decodesBefore), (unsigned long long)(stats.texTexels - texelsBefore),
                         (unsigned long long)(stats.texHashHits - hitsBefore), (unsigned long long)(stats.texHashTexels - hitTexelsBefore),
                         (unsigned long long)(stats.segments - segsBefore), targets.size() - targetsBefore);
        if (s_breakdown && ms > 8.0)
            std::fprintf(stderr,
                         "[gs-exec] %.2f ms: draw %.2f (%u, max %.2f) transfer %.2f (%u, max %.2f) upload %.2f (%u, max %.2f) "
                         "clear %.2f (%u) | last segment + writeback %.2f | tex decodes %llu (%llu texels, %.2f ms), hash hits %llu (%llu texels), segments %llu, new targets %zu\n",
                         ms, kindMs[kDraw], kindCount[kDraw], kindMaxMs[kDraw], kindMs[kTransfer], kindCount[kTransfer],
                         kindMaxMs[kTransfer], kindMs[kUpload], kindCount[kUpload], kindMaxMs[kUpload], kindMs[kClear],
                         kindCount[kClear],
                         std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - endSegStart).count(),
                         (unsigned long long)(stats.texDecodes - decodesBefore), (unsigned long long)(stats.texTexels - texelsBefore),
                         stats.texDecodeMs - decodeMsBefore,
                         (unsigned long long)(stats.texHashHits - hitsBefore), (unsigned long long)(stats.texHashTexels - hitTexelsBefore),
                         (unsigned long long)(stats.segments - segsBefore), targets.size() - targetsBefore);
        stats.execMs += ms;
        stats.execCalls++;
        stats.execMaxMs = std::max(stats.execMaxMs, ms);
        if (list.order.empty())
        {
            stats.execEmpty++;
            stats.execEmptyMs += ms;
        }
        reportStats();
    }

    // ---------------- presentation on the GPU (4 #149) ----------------
    GLuint presProgram = 0, presVao = 0, presTex = 0, presFbo = 0;
    GLint uPresCrt1 = -1, uPresCrt2 = -1, uPresCrt1Rect = -1, uPresCrt2Rect = -1, uPresMode = -1;
    GLint uPresFormat = -1, uPresPmode = -1, uPresBg = -1, uPresScale = -1;
    bool presTried = false;
    bool presentedValid = false;         // the last Present was rendered into presTex
    uint32_t presentedW = 0, presentedH = 0;
    static constexpr uint32_t kPresWidth = 640u, kPresHeight = 512u; // = the host frame texture

    // Session 35: the picture held back for the A/V sync (the sound reaches the speakers later than
    // the picture reaches the screen). Every frame presented on the GPU is copied into a ring of
    // (delay + 1) slots, and PresentedTexture hands out the one `delay` frames back. A longer delay
    // starts the ring over (the picture holds one frame that long, once); a new scale, a frame
    // presented on the CPU or a delay of 0 drops it. Main thread.
    struct DelaySlot
    {
        GLuint tex = 0, fbo = 0;
        uint32_t w = 0, h = 0;
        uint64_t serial = 0; // which GPU present it holds (PS2X_PICTURE_DELAY_LOG)
    };
    uint64_t delaySerial = 0;
    std::vector<DelaySlot> delayRing;
    uint32_t delayHead = 0;   // the slot written next
    uint32_t delayFilled = 0; // frames in the ring
    uint32_t delayScale = 0;
    int delayFrames = 0;

    void freeDelayRing()
    {
        for (DelaySlot &s : delayRing)
        {
            glDeleteFramebuffers(1, &s.fbo);
            glDeleteTextures(1, &s.tex);
        }
        delayRing.clear();
        delayHead = delayFilled = 0;
    }

    // In presentOnGpu, right after the frame was drawn into presTex (scissor off, GL work state).
    void pushDelayed(uint32_t w, uint32_t h)
    {
        const int want = std::clamp(g_requestedPictureDelay.load(std::memory_order_relaxed), 0, kMaxPictureDelayFrames);
        delayFrames = want;
        if (want == 0 || delayScale != scale)
            freeDelayRing();
        if (want == 0)
            return;
        delayScale = scale;
        if (delayRing.size() < static_cast<size_t>(want) + 1u)
        {
            freeDelayRing();
            delayRing.resize(static_cast<size_t>(want) + 1u);
        }
        DelaySlot &s = delayRing[delayHead];
        if (s.tex == 0u)
        {
            glGenTextures(1, &s.tex);
            glBindTexture(GL_TEXTURE_2D, s.tex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, static_cast<GLsizei>(kPresWidth * scale),
                         static_cast<GLsizei>(kPresHeight * scale), 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            glGenFramebuffers(1, &s.fbo);
            glBindFramebuffer(GL_FRAMEBUFFER, s.fbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s.tex, 0);
        }
        glBindFramebuffer(GL_READ_FRAMEBUFFER, presFbo);
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, s.fbo);
        const GLint sw = static_cast<GLint>(w * scale), sh = static_cast<GLint>(h * scale);
        glBlitFramebuffer(0, 0, sw, sh, 0, 0, sw, sh, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        glBindFramebuffer(GL_FRAMEBUFFER, presFbo); // as presentOnGpu left it (a frame dump reads it next)
        s.w = w;
        s.h = h;
        s.serial = ++delaySerial;
        delayHead = (delayHead + 1u) % static_cast<uint32_t>(delayRing.size());
        delayFilled = std::min<uint32_t>(delayFilled + 1u, static_cast<uint32_t>(delayRing.size()));
    }

    bool ensurePresent()
    {
        if (presTried)
            return presProgram != 0u;
        presTried = true;
        const GLuint vs = compile(GL_VERTEX_SHADER, kPresentVertexShader);
        const GLuint fs = compile(GL_FRAGMENT_SHADER, kPresentFragmentShader);
        if (!vs || !fs)
            return false;
        GLuint prog = glCreateProgram();
        glAttachShader(prog, vs);
        glAttachShader(prog, fs);
        glLinkProgram(prog);
        glDeleteShader(vs);
        glDeleteShader(fs);
        GLint ok = 0;
        glGetProgramiv(prog, GL_LINK_STATUS, &ok);
        if (!ok)
        {
            std::fprintf(stderr, "[gpu] present program link failed; presenting on the CPU\n");
            glDeleteProgram(prog);
            return false;
        }
        uPresCrt1 = glGetUniformLocation(prog, "uCrt1");
        uPresCrt2 = glGetUniformLocation(prog, "uCrt2");
        uPresCrt1Rect = glGetUniformLocation(prog, "uCrt1Rect");
        uPresCrt2Rect = glGetUniformLocation(prog, "uCrt2Rect");
        uPresMode = glGetUniformLocation(prog, "uMode");
        uPresFormat = glGetUniformLocation(prog, "uFormat");
        uPresPmode = glGetUniformLocation(prog, "uPmode");
        uPresBg = glGetUniformLocation(prog, "uBg");
        uPresScale = glGetUniformLocation(prog, "uScale");
        glGenVertexArrays(1, &presVao);
        glGenTextures(1, &presTex);
        glBindTexture(GL_TEXTURE_2D, presTex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, static_cast<GLsizei>(kPresWidth * scale),
                     static_cast<GLsizei>(kPresHeight * scale), 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glGenFramebuffers(1, &presFbo);
        glBindFramebuffer(GL_FRAMEBUFFER, presFbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, presTex, 0);
        const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        if (status != GL_FRAMEBUFFER_COMPLETE)
        {
            std::fprintf(stderr, "[gpu] present framebuffer incomplete (0x%X); presenting on the CPU\n", status);
            glDeleteProgram(prog);
            return false;
        }
        presProgram = prog;
        std::fprintf(stderr, "[gpu] presenting on the GPU (PS2X_GPU_PRESENT=0 for the CPU path)\n");
        return true;
    }

    // Display-register decoding, exactly as GSCpuBackend's presentation does it.
    static void presDisplaySize(uint64_t d, uint32_t &w, uint32_t &h)
    {
        const uint32_t dw = static_cast<uint32_t>((d >> 32) & 0x0FFFu);
        const uint32_t dh = static_cast<uint32_t>((d >> 44) & 0x07FFu);
        const uint32_t magh = static_cast<uint32_t>((d >> 23) & 0x0Fu);
        w = (dw + 1u) / (magh + 1u);
        h = dh + 1u;
        if (w < 64u || h < 64u)
        {
            w = 640u;
            h = 448u;
        }
        w = std::min<uint32_t>(w, kPresWidth);
        h = std::min<uint32_t>(h, kPresHeight);
    }
    static bool presHasSetup(uint64_t display, uint32_t fbw)
    {
        return fbw != 0u || ((display >> 32) & 0x0FFFu) != 0u || ((display >> 44) & 0x07FFu) != 0u ||
               ((display >> 23) & 0x0Fu) != 0u;
    }
    int32_t findTarget(uint32_t fbp, uint32_t fbw, uint8_t psm) const
    {
        const uint32_t bw = std::max<uint32_t>(fbw, 1u);
        for (size_t i = 0; i < targets.size(); ++i)
            if (targets[i].fbp == fbp && targets[i].fbw == bw && targets[i].psm == psm)
                return static_cast<int32_t>(i);
        return -1;
    }

    // Main thread, after the recorded commands have executed. Renders the displayed frame into
    // presTex from the GL targets and returns false (nothing drawn) whenever the CPU path must do
    // it instead: a circuit reading a buffer the GPU has never drawn, or an unsupported format.
    bool presentOnGpu(const GSPresentationRequest &r, PresentationFrame &frame)
    {
        if (!glReady || !ensurePresent())
            return false;
        const uint64_t pm = r.pmode;
        struct Crt
        {
            bool valid = false;
            uint32_t fbp = 0, fbw = 0, ox = 0, oy = 0, w = 0, h = 0;
            uint8_t psm = 0;
            int32_t target = -1;
            int format = 0;
        } crt[2];
        const uint64_t dispfb[2] = {r.dispfb1, r.dispfb2};
        const uint64_t display[2] = {r.display1, r.display2};
        for (int i = 0; i < 2; ++i)
        {
            Crt &c = crt[i];
            c.fbp = static_cast<uint32_t>(dispfb[i] & 0x1FFu);
            c.fbw = static_cast<uint32_t>((dispfb[i] >> 9) & 0x3Fu);
            c.psm = static_cast<uint8_t>((dispfb[i] >> 15) & 0x1Fu);
            c.ox = static_cast<uint32_t>((dispfb[i] >> 32) & 0x7FFu);
            c.oy = static_cast<uint32_t>((dispfb[i] >> 43) & 0x7FFu);
            c.valid = ((pm >> i) & 1u) != 0u && presHasSetup(display[i], c.fbw);
            presDisplaySize(display[i], c.w, c.h);
            if (!c.valid)
                continue;
            if (c.psm == GS_PSM_CT32)
                c.format = 0;
            else if (c.psm == GS_PSM_CT24)
                c.format = 1;
            else if (isPsm16(c.psm))
                c.format = 2;
            else
                return false;
            c.target = findTarget(c.fbp, c.fbw, c.psm);
            if (c.target < 0)
            {
                // Never drawn on the GPU: local memory is the only copy. Session 20: a buffer only
                // ever written by transfers - Amplitude's intro movie uploads every picture as image
                // data - gets a GL target seeded from local memory (created below, once GL is set
                // up) instead of the whole CPU presentation, which cost ~85% of the main thread for
                // a 640x448 video. Each new picture's transfers mark it stale: one upload per picture.
                // PS2X_GPU_PRESENT_CREATE=0: the CPU path as before.
                static const bool s_create = []()
                {
                    const char *value = std::getenv("PS2X_GPU_PRESENT_CREATE");
                    return value == nullptr || *value != '0';
                }();
                if (!s_create)
                    return false;
                c.target = -2;
            }
        }
        if (!crt[0].valid && !crt[1].valid)
            return false;
        const bool merge = crt[0].valid && crt[1].valid;
        const uint32_t w = merge ? std::max(crt[0].w, crt[1].w) : (crt[0].valid ? crt[0].w : crt[1].w);
        const uint32_t h = merge ? std::max(crt[0].h, crt[1].h) : (crt[0].valid ? crt[0].h : crt[1].h);

        GLint viewport[4] = {0, 0, 0, 0};
        beginGlWork(viewport);
        for (Crt &c : crt)
        {
            if (c.valid && c.target == -2)
                c.target = ensureTarget(c.fbp, c.fbw, c.psm); // starts cpuDirty: uploaded next
        }
        for (Crt &c : crt)
        {
            if (!c.valid)
                continue;
            growTarget(c.target, c.oy + c.h); // session 28: shown rows past the target's height
            Target &t = targets[c.target];
            if (t.cpuDirty)
                uploadTarget(t); // a transfer wrote it (an FMV frame, say)
            flushPendingSeeds(t);
            refreshStaleRows(t, c.oy + c.h);
        }
        glBindFramebuffer(GL_FRAMEBUFFER, presFbo);
        glViewport(0, 0, static_cast<GLsizei>(w * scale), static_cast<GLsizei>(h * scale));
        glDisable(GL_BLEND);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_SCISSOR_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glUseProgram(presProgram);
        const GLuint tex1 = crt[0].valid ? targets[crt[0].target].tex : targets[crt[1].target].tex;
        const GLuint tex2 = crt[1].valid ? targets[crt[1].target].tex : tex1;
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, tex1);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, tex2);
        glActiveTexture(GL_TEXTURE0);
        glUniform1i(uPresCrt1, 0);
        glUniform1i(uPresCrt2, 1);
        glUniform4i(uPresCrt1Rect, static_cast<GLint>(crt[0].ox), static_cast<GLint>(crt[0].oy),
                    static_cast<GLint>(crt[0].w), static_cast<GLint>(crt[0].h));
        glUniform4i(uPresCrt2Rect, static_cast<GLint>(crt[1].ox), static_cast<GLint>(crt[1].oy),
                    static_cast<GLint>(crt[1].w), static_cast<GLint>(crt[1].h));
        glUniform3i(uPresMode, crt[0].valid ? 1 : 0, crt[1].valid ? 1 : 0, merge ? 1 : 0);
        glUniform2i(uPresFormat, crt[0].format, crt[1].format);
        glUniform4i(uPresPmode, static_cast<GLint>((pm >> 5) & 1u), static_cast<GLint>((pm >> 8) & 0xFFu),
                    static_cast<GLint>((pm >> 7) & 1u), 0);
        glUniform3i(uPresBg, static_cast<GLint>(r.bgcolor & 0xFFu), static_cast<GLint>((r.bgcolor >> 8) & 0xFFu),
                    static_cast<GLint>((r.bgcolor >> 16) & 0xFFu));
        glUniform1i(uPresScale, static_cast<GLint>(scale));
        glBindVertexArray(presVao);
        const int prof = gpuprof::begin("present (display circuits)", "present %ux%u", w * scale, h * scale);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        gpuprof::end(prof);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, 0);
        glActiveTexture(GL_TEXTURE0);
        pushDelayed(w, h);
        if (presentReadback())
        {
            // Frame dumps want pixels: read the presented image back once (cheap, one small read).
            frame.pixels.assign(static_cast<size_t>(kPresWidth) * kPresHeight * 4u, 0u);
            readPresentedRows(w, h, frame.pixels);
        }
        endGlWork(viewport);
        const Crt &shown = crt[0].valid ? crt[0] : crt[1];
        frame.width = w;
        frame.height = h;
        frame.displayFbp = shown.fbp;
        frame.sourceFbp = shown.fbp;
        presentedW = w;
        presentedH = h;
        stats.gpuPresents++;
        return true;
    }
    // Read the last GPU-presented image back as 640-wide RGBA rows (the CPU path's layout).
    void readPresented(std::vector<uint8_t> &out)
    {
        out.assign(static_cast<size_t>(kPresWidth) * kPresHeight * 4u, 0u);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, presFbo);
        readPresentedRows(presentedW, presentedH, out);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    }

    // The presented w x h GS pixels into 640-wide RGBA rows. At N x, each GS pixel is the sample at
    // its centre (as a native render would have produced) - frame dumps stay native-sized.
    void readPresentedRows(uint32_t w, uint32_t h, std::vector<uint8_t> &out)
    {
        glReadBuffer(GL_COLOR_ATTACHMENT0);
        glPixelStorei(GL_PACK_ALIGNMENT, 4);
        const uint32_t sw = w * scale, sh = h * scale;
        glReadPixels(0, 0, static_cast<GLsizei>(sw), static_cast<GLsizei>(sh), GL_RGBA, GL_UNSIGNED_BYTE,
                     scratchPresent(sw, sh));
        const uint8_t *src = presentScratch.data();
        const uint32_t half = scale / 2u;
        for (uint32_t y = 0; y < h; ++y)
        {
            uint8_t *dst = out.data() + static_cast<size_t>(y) * kPresWidth * 4u;
            const uint8_t *row = src + static_cast<size_t>(y * scale + half) * sw * 4u;
            if (scale == 1u)
            {
                std::memcpy(dst, row, static_cast<size_t>(w) * 4u);
                continue;
            }
            for (uint32_t x = 0; x < w; ++x)
                std::memcpy(dst + x * 4u, row + static_cast<size_t>(x * scale + half) * 4u, 4u);
        }
    }

    std::vector<uint8_t> presentScratch;
    uint8_t *scratchPresent(uint32_t w, uint32_t h)
    {
        presentScratch.resize(static_cast<size_t>(w) * h * 4u);
        return presentScratch.data();
    }
    static bool presentReadback()
    {
        static const bool s_dump = []()
        {
            const char *value = std::getenv("PS2X_DUMP_FRAMES");
            return value != nullptr && *value != 0;
        }();
        return s_dump;
    }

    void addToTotals()
    {
        statsTotal.drawCalls += stats.drawCalls;
        statsTotal.prims += stats.prims;
        statsTotal.texDecodes += stats.texDecodes;
        statsTotal.texTexels += stats.texTexels;
        statsTotal.writebacks += stats.writebacks;
        statsTotal.targetUploads += stats.targetUploads;
        statsTotal.seededInPlace += stats.seededInPlace;
        statsTotal.transfers += stats.transfers;
        statsTotal.uploads += stats.uploads;
        statsTotal.syncWaits += stats.syncWaits;
        statsTotal.staleRefreshes += stats.staleRefreshes;
        statsTotal.texHashHits += stats.texHashHits;
        statsTotal.execMs += stats.execMs;
    }

    // Session 32 (the performance capture): the running totals, main thread.
    void captureTotals(uint64_t *out, size_t count, double &execMs) const
    {
        const uint64_t values[capture::GsCount] = {
            statsTotal.drawCalls + stats.drawCalls,         statsTotal.prims + stats.prims,
            statsTotal.texDecodes + stats.texDecodes,       statsTotal.texTexels + stats.texTexels,
            statsTotal.writebacks + stats.writebacks,       statsTotal.targetUploads + stats.targetUploads,
            statsTotal.seededInPlace + stats.seededInPlace, statsTotal.transfers + stats.transfers,
            statsTotal.uploads + stats.uploads,             statsTotal.syncWaits + stats.syncWaits,
            statsTotal.staleRefreshes + stats.staleRefreshes,
            g_flipWaitUsTotal.load(std::memory_order_relaxed),
            statsTotal.texHashHits + stats.texHashHits};
        for (size_t i = 0; i < count && i < static_cast<size_t>(capture::GsCount); ++i)
            out[i] = values[i];
        execMs = statsTotal.execMs + stats.execMs;
    }

    void reportStats()
    {
        if (!gpuStatsOn())
            return;
        const auto now = std::chrono::steady_clock::now();
        if (now - lastStatsReport < std::chrono::seconds(2))
            return;
        lastStatsReport = now;
        std::fprintf(stderr,
                     "[gpu] prims=%llu items=%llu segs=%llu draws=%llu exec=%.1fms | tex decodes=%llu (%llu texels) "
                     "cached=%zu evicted=%llu ring=%llu/%llu | writebacks=%llu (%llu px) targetUploads=%llu | xfer=%llu up=%llu clear=%llu/%llu | "
                     "unsupported: blend=%llu fbmsk=%llu pabe=%llu date=%llu Ad=%llu colclampWrap=%llu regionWrap=%llu "
                     "lines=%llu points=%llu noGl=%llu | waits: backpressure=%llu sync=%llu | presents gpu=%llu cpu=%llu | staleRefreshes=%llu rttDirect=%llu wbAvoided=%llu seededInPlace=%llu applied=%llu | wb by cause: stale=%llu tex=%llu clut=%llu xsrc=%llu xdst=%llu cpuw=%llu mclear=%llu all=%llu | execCalls=%llu empty=%llu emptyMs=%.1f maxMs=%.2f | tex hash hits=%llu (%llu texels) bad=%llu\n",
                     (unsigned long long)stats.prims, (unsigned long long)stats.items, (unsigned long long)stats.segments,
                     (unsigned long long)stats.drawCalls, stats.execMs,
                     (unsigned long long)stats.texDecodes, (unsigned long long)stats.texTexels, textures.size(),
                     (unsigned long long)texEvicted, (unsigned long long)texRingGrown,
                     (unsigned long long)texRingInPlace,
                     (unsigned long long)stats.writebacks, (unsigned long long)stats.writebackPixels,
                     (unsigned long long)stats.targetUploads, (unsigned long long)stats.transfers,
                     (unsigned long long)stats.uploads, (unsigned long long)stats.clears, (unsigned long long)stats.clearFallbacks,
                     (unsigned long long)stats.unsupportedBlend, (unsigned long long)stats.partialFbmsk,
                     (unsigned long long)stats.pabe, (unsigned long long)stats.date, (unsigned long long)stats.destAlphaFactor,
                     (unsigned long long)stats.colclampWrap, (unsigned long long)stats.regionWrap,
                     (unsigned long long)stats.lines, (unsigned long long)stats.points, (unsigned long long)stats.droppedNoGl,
                     (unsigned long long)stats.backpressureWaits, (unsigned long long)stats.syncWaits,
                     (unsigned long long)stats.gpuPresents, (unsigned long long)stats.cpuPresents,
                     (unsigned long long)stats.staleRefreshes, (unsigned long long)stats.rttDirect, (unsigned long long)stats.wbAvoided,
                     (unsigned long long)stats.seededInPlace, (unsigned long long)stats.seedsApplied,
                     (unsigned long long)stats.wbBy[1],
                     (unsigned long long)stats.wbBy[2], (unsigned long long)stats.wbBy[3], (unsigned long long)stats.wbBy[4],
                     (unsigned long long)stats.wbBy[5], (unsigned long long)stats.wbBy[6], (unsigned long long)stats.wbBy[7],
                     (unsigned long long)stats.wbBy[8], (unsigned long long)stats.execCalls,
                     (unsigned long long)stats.execEmpty, stats.execEmptyMs, stats.execMaxMs,
                     (unsigned long long)stats.texHashHits, (unsigned long long)stats.texHashTexels,
                     (unsigned long long)stats.texHashBad);
        perfreport::addReadbacks(stats.writebacks, stats.writebackPixels, stats.syncWaits);
        addToTotals();
        stats = GpuStats{};
    }

    // ---------------- main thread / sync ----------------
    bool onMainThread() const
    {
        return mainThreadKnown.load(std::memory_order_acquire) && std::this_thread::get_id() == mainThread;
    }

    void pump(bool writebackAfter)
    {
        if (!mainThreadKnown.load(std::memory_order_acquire))
        {
            mainThread = std::this_thread::get_id();
            mainThreadKnown.store(true, std::memory_order_release);
        }
        uint64_t serve = 0;
        // Session 33: the guest's flips so far - read after the swap, so every primitive the guest
        // recorded before them is in this list or an earlier one (GSGpuBackendNoteGuestFlip).
        uint64_t flipOfList = 0;
        {
            std::lock_guard<std::mutex> lock(recMutex);
            std::swap(recording, executing);
            serve = syncRequested;
            flipOfList = g_guestFlip.load(std::memory_order_acquire);
        }
        recCv.notify_all(); // room for Submit again
        if (!g_flipFences.empty())
            pollFlipFences();
        const bool syncPending = serve > syncServed;
        if (executing.order.empty() && !writebackAfter && !syncPending && !oldPump())
        {
            // Nothing recorded since the last pump - the host loop polls every ~250 us while it
            // waits for the next VBlank. No GL at all (session 20: each empty execution used to
            // cost a driver sync) - but a flip with nothing new to draw still gets its fence, or
            // the guest would wait for one that never comes.
            stats.execCalls++;
            stats.execEmpty++;
            if (glReady)
                fenceFlip(flipOfList);
            return;
        }
        execute(executing, writebackAfter || syncPending);
        executing.reset();
        if (glReady)
            fenceFlip(flipOfList);
        if (syncPending)
        {
            {
                std::lock_guard<std::mutex> lock(recMutex);
                syncServed = std::max(syncServed, serve);
            }
            recCv.notify_all();
        }
    }

    // Make local memory current with everything recorded so far. Blocks the caller unless it IS
    // the main thread (or GL does not exist yet, in which case there is nothing on the GPU).
    void syncBlocking()
    {
        if (onMainThread() || !glAvailable() || (glTried && !glReady))
        {
            CommandList list;
            {
                std::lock_guard<std::mutex> lock(recMutex);
                std::swap(recording, list);
            }
            recCv.notify_all();
            if (onMainThread())
                execute(list, true);
            else
            {
                std::lock_guard<std::mutex> execLock(execMutex);
                executeWithoutGl(list);
            }
            return;
        }
        stats.syncWaits++;
        std::unique_lock<std::mutex> lock(recMutex);
        const uint64_t want = ++syncRequested;
        hostLoopWake(); // session 23: the main thread sleeps between pumps now
        recCv.wait(lock, [&]() { return syncServed >= want; });
    }

    void appendLocked(uint32_t kind, uint32_t index) { recording.order.push_back((kind << 28) | index); }
};

// =============================================================================================

GSGpuBackend::GSGpuBackend() : m_impl(std::make_unique<Impl>()) {}

GSGpuBackend::~GSGpuBackend()
{
    GSGpuBackend *self = this;
    g_activeGpuBackend.compare_exchange_strong(self, nullptr);
}

bool GSGpuBackend::Requested()
{
    static const bool s_gpu = []()
    {
        const char *value = std::getenv("PS2X_GS_BACKEND");
        return value != nullptr && (std::strcmp(value, "gpu") == 0 || std::strcmp(value, "GPU") == 0);
    }();
    return s_gpu;
}

void GSGpuBackend::Initialize(uint8_t *vram, uint32_t vramSize)
{
    m_impl->vram = vram;
    m_impl->vramSize = vramSize;
    m_impl->cpu.InitializeWithoutWorkers(vram, vramSize);
    g_activeGpuBackend.store(this);
    std::fprintf(stderr, "[gpu] PS2X_GS_BACKEND=gpu: rasterizing with OpenGL on the main thread\n");
}

void GSGpuBackend::Reset()
{
    {
        std::lock_guard<std::mutex> lock(m_impl->recMutex);
        m_impl->appendLocked(Impl::kReset, 0u);
    }
    m_impl->syncBlocking();
}

void GSGpuBackend::Submit(const GSPrimitiveBatch &batch)
{
    if (batch.vertexCount == 0u)
        return;
    ++ps2xgfx::g_census.primsDrawn; // TEMP diag: keeps the [gfx] line's prims= meaningful
    std::unique_lock<std::mutex> lock(m_impl->recMutex);
    if (m_impl->recording.draws.size() >= kMaxRecordedDraws && m_impl->mainThreadKnown.load() &&
        !m_impl->hostWantsGsLock)
    {
        m_impl->stats.backpressureWaits++;
        m_impl->recCv.wait(lock, [&]()
                           { return m_impl->recording.draws.size() < kMaxRecordedDraws || m_impl->hostWantsGsLock; });
    }
    Impl::CommandList &rec = m_impl->recording;
    if (rec.states.empty() || std::memcmp(&rec.states.back(), &batch.state, sizeof(GSDrawState)) != 0)
        rec.states.push_back(batch.state);
    m_impl->appendLocked(Impl::kDraw, static_cast<uint32_t>(rec.draws.size()));
    rec.draws.push_back(Impl::RecordedPrim{batch.vertices, batch.vertexCount, static_cast<uint32_t>(rec.states.size() - 1u)});
}

void GSGpuBackend::BeginTransfer(const GSTransferCommand &command)
{
    {
        std::lock_guard<std::mutex> lock(m_impl->recMutex);
        m_impl->appendLocked(Impl::kTransfer, static_cast<uint32_t>(m_impl->recording.transfers.size()));
        m_impl->recording.transfers.push_back(command);
    }
    if (command.direction == 1u)
        m_impl->syncBlocking(); // local -> host: the guest is about to read what the GS holds
}

void GSGpuBackend::UploadImage(const uint8_t *data, uint32_t sizeBytes)
{
    if (!data || sizeBytes == 0u)
        return;
    std::lock_guard<std::mutex> lock(m_impl->recMutex);
    m_impl->appendLocked(Impl::kUpload, static_cast<uint32_t>(m_impl->recording.uploads.size()));
    m_impl->recording.uploads.emplace_back(data, data + sizeBytes);
}

// Boundaries, not waits: nothing on the guest side reads local memory at FINISH or TEXFLUSH in
// this backend's model, and blocking here is exactly the cost this backend exists to remove.
void GSGpuBackend::Flush() {}
void GSGpuBackend::TextureFlush() {}

void GSGpuBackend::Sync(GSSyncReason reason)
{
    switch (reason)
    {
    case GSSyncReason::Finish:
    case GSSyncReason::Presentation: // Present() drains on the main thread itself
        return;
    default:
        m_impl->syncBlocking();
        return;
    }
}

PresentationFrame GSGpuBackend::Present(const GSPresentationRequest &request)
{
    // PS2X_PRESENT_STATS=1 (diag, session 16): what the display circuits are set to, and which GL
    // targets exist - the inputs a GPU-side present has to reproduce.
    {
        static const bool s_describe = []()
        {
            const char *value = std::getenv("PS2X_PRESENT_STATS");
            return value != nullptr && *value != 0 && *value != '0';
        }();
        static uint32_t s_count = 0;
        // PS2X_PRESENT_REQ_ALL=1 (diag, session 20): describe every present, not every 240th.
        static const bool s_all = std::getenv("PS2X_PRESENT_REQ_ALL") != nullptr;
        if ((s_describe || s_all) && (s_all || (s_count++ % 240u) == 0u))
        {
            auto fb = [](uint64_t d, char *out, size_t n)
            {
                std::snprintf(out, n, "fbp=%u fbw=%u psm=0x%X dbx=%u dby=%u", unsigned(d & 0x1FFu),
                              unsigned((d >> 9) & 0x3Fu), unsigned((d >> 15) & 0x1Fu), unsigned((d >> 32) & 0x7FFu),
                              unsigned((d >> 43) & 0x7FFu));
            };
            auto dsp = [](uint64_t d, char *out, size_t n)
            {
                std::snprintf(out, n, "dx=%u dy=%u magh=%u magv=%u dw=%u dh=%u", unsigned(d & 0xFFFu),
                              unsigned((d >> 12) & 0x7FFu), unsigned((d >> 23) & 0xFu), unsigned((d >> 27) & 0x3u),
                              unsigned((d >> 32) & 0xFFFu), unsigned((d >> 44) & 0x7FFu));
            };
            char f1[96], f2[96], d1[96], d2[96];
            fb(request.dispfb1, f1, sizeof(f1));
            fb(request.dispfb2, f2, sizeof(f2));
            dsp(request.display1, d1, sizeof(d1));
            dsp(request.display2, d2, sizeof(d2));
            const uint64_t pm = request.pmode;
            std::fprintf(stderr,
                         "[present-req] pmode en1=%u en2=%u mmod=%u amod=%u slbg=%u alp=%u | smode2 int=%u ffmd=%u | bg=%06llX\n"
                         "  crt1: %s | %s\n  crt2: %s | %s\n  preferred=%u src fbp=%u fbw=%u psm=0x%X dest=%u\n",
                         unsigned(pm & 1u), unsigned((pm >> 1) & 1u), unsigned((pm >> 5) & 1u), unsigned((pm >> 6) & 1u),
                         unsigned((pm >> 7) & 1u), unsigned((pm >> 8) & 0xFFu), unsigned(request.smode2 & 1u),
                         unsigned((request.smode2 >> 1) & 1u), (unsigned long long)(request.bgcolor & 0xFFFFFFu), f1, d1, f2, d2,
                         request.hasPreferredSource ? 1u : 0u, request.preferredSource.fbp, request.preferredSource.fbw,
                         request.preferredSource.psm, request.preferredDestFbp);
            for (const auto &t : m_impl->targets)
                std::fprintf(stderr, "  target fbp=%u fbw=%u psm=0x%X gpuDirty=%u cpuDirty=%u usedRows=%u\n", t.fbp, t.fbw,
                             t.psm, t.gpuDirty ? 1u : 0u, t.cpuDirty ? 1u : 0u, t.usedRows);
        }
    }
    // A display window that ends before VCK 700 lies wholly in the horizontal blanking: a TV shows
    // none of it (session 20). The GS-reset default window (DX 0, DW 639 = 640 video clocks) is
    // one; right after Amplitude's intro movie it pointed at the front end's 16-bit buffers read as
    // 32-bit - pairs of 0x8000 = RGB (0, 128, 0) - and we stretched that green over the screen.
    {
        const uint64_t display[2] = {request.display1, request.display2};
        bool enabled = false, visible = false;
        for (int i = 0; i < 2; ++i)
        {
            if (((request.pmode >> i) & 1u) == 0u)
                continue;
            enabled = true;
            const uint32_t dx = static_cast<uint32_t>(display[i] & 0xFFFu);
            const uint32_t dw = static_cast<uint32_t>((display[i] >> 32) & 0xFFFu);
            visible |= dx + dw + 1u > 700u;
        }
        if (enabled && !visible)
        {
            m_impl->pump(false);
            m_impl->presentedValid = false;
            m_impl->delayFilled = 0; // the picture delay starts over after a frame not drawn here
            PresentationFrame black;
            black.width = 640u;
            black.height = 448u;
            black.pixels.assign(static_cast<size_t>(black.width) * black.height * 4u, 0u);
            return black;
        }
    }
    // Main thread. Session 16 (4 #149): present from the GL targets themselves - no writeback of
    // every dirty target, no 4 MB VRAM snapshot, no per-pixel swizzled reads on the CPU - which was
    // most of why the window showed ~42 of the game's 60 frames a second (#148). The CPU path below
    // stays for anything the GPU path declines, and as the A/B (PS2X_GPU_PRESENT=0).
    static const bool s_gpuPresent = []()
    {
        const char *value = std::getenv("PS2X_GPU_PRESENT");
        return value == nullptr || *value == 0 || *value != '0';
    }();
    static const bool s_bob = []()
    {
        const char *value = std::getenv("PS2X_GS_DEINTERLACE");
        return value != nullptr && (*value == 'b' || *value == 'B');
    }();
    if (s_gpuPresent && !s_bob && !request.hasPreferredSource)
    {
        m_impl->pump(false);
        PresentationFrame frame;
        bool done = false;
        {
            std::lock_guard<std::mutex> execLock(m_impl->execMutex);
            done = m_impl->onMainThread() && m_impl->presentOnGpu(request, frame);
        }
        if (done)
        {
            // With frame dumps on, the pixels were read back and go through the ordinary upload;
            // otherwise the host loop draws presTex directly (GSGpuBackendPresentedTexture).
            m_impl->presentedValid = frame.pixels.empty();
            verifyPresent(request);
            return frame;
        }
    }
    // Execute what is recorded, bring the render targets back into local memory, and let the CPU
    // backend's display conversion (weave, preferred source) do the rest.
    m_impl->presentedValid = false;
    m_impl->delayFilled = 0;
    m_impl->stats.cpuPresents++;
    m_impl->pump(true);
    return m_impl->cpu.Present(request);
}

// PS2X_GPU_PRESENT_VERIFY=N (session 16, 4 #149): every Nth GPU present, also build the same frame
// the old way - write every target back and run GSCpuBackend's presentation - and compare every
// pixel. Deterministic by construction (same frame, same instant), which a tick-for-tick dump A/B
// is not once the game's timing depends on anything real-time. PS2X_GPU_PRESENT_VERIFY_POISON=1
// changes one presented pixel first: the positive control.
void GSGpuBackend::verifyPresent(const GSPresentationRequest &request)
{
    static const uint32_t s_every = []()
    {
        const char *value = std::getenv("PS2X_GPU_PRESENT_VERIFY");
        return value ? static_cast<uint32_t>(std::strtoul(value, nullptr, 10)) : 0u;
    }();
    static const bool s_poison = []()
    {
        const char *value = std::getenv("PS2X_GPU_PRESENT_VERIFY_POISON");
        return value != nullptr && *value != 0 && *value != '0';
    }();
    static uint64_t s_presents = 0, s_checked = 0, s_mismatched = 0, s_pixels = 0;
    static uint32_t s_maxDiff = 0;
    if (s_every == 0u || (++s_presents % s_every) != 0u)
        return;
    if (m_impl->scale != 1u)
        return; // an N x render is finer than the native reference by design; nothing to compare

    std::vector<uint8_t> gpu;
    {
        std::lock_guard<std::mutex> execLock(m_impl->execMutex);
        m_impl->readPresented(gpu);
    }
    if (s_poison)
        gpu[(static_cast<size_t>(m_impl->presentedH / 2u) * 640u + m_impl->presentedW / 2u) * 4u] ^= 0x40u;
    m_impl->pump(true); // every target back into local memory, as the CPU path needs
    const PresentationFrame ref = m_impl->cpu.Present(request);
    ++s_checked;
    uint64_t differing = 0;
    if (!ref || ref.width != m_impl->presentedW || ref.height != m_impl->presentedH)
        differing = 1;
    else
    {
        for (uint32_t y = 0; y < ref.height; ++y)
            for (uint32_t x = 0; x < ref.width; ++x)
            {
                const size_t i = (static_cast<size_t>(y) * 640u + x) * 4u;
                uint32_t d = 0;
                for (int c = 0; c < 3; ++c)
                    d = std::max<uint32_t>(d, static_cast<uint32_t>(std::abs(int(gpu[i + c]) - int(ref.pixels[i + c]))));
                if (d != 0u)
                {
                    ++differing;
                    s_maxDiff = std::max(s_maxDiff, d);
                }
            }
    }
    if (differing != 0u)
    {
        ++s_mismatched;
        s_pixels += differing;
    }
    if ((s_checked % 30u) == 0u || (differing != 0u && s_mismatched <= 5u))
        std::fprintf(stderr, "[gpu-present-verify] checked=%llu mismatched=%llu pixels=%llu maxdiff=%u (this frame: %llu px, %ux%u)\n",
                     (unsigned long long)s_checked, (unsigned long long)s_mismatched, (unsigned long long)s_pixels, s_maxDiff,
                     (unsigned long long)differing, ref.width, ref.height);
}

bool GSGpuBackendPresentedTexture(uint32_t &glTexture, uint32_t &width, uint32_t &height)
{
    GSGpuBackend *backend = g_activeGpuBackend.load();
    return backend != nullptr && backend->PresentedTexture(glTexture, width, height);
}

namespace
{
    GLsync g_frameFence = nullptr; // main thread only
    std::chrono::steady_clock::time_point g_frameFenceAt{}; // when it was issued (just after a swap)
}

void GSGpuBackendFenceFrame()
{
    if (glad_glFenceSync == nullptr)
        return;
    if (g_frameFence != nullptr)
        glDeleteSync(g_frameFence);
    g_frameFence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    g_frameFenceAt = std::chrono::steady_clock::now();
    glFlush();
}

// PS2X_PRESENT_STATS=1 (session 19): how long the GPU spends on each host frame - everything the
// main thread submits between GSGpuBackendGpuTimerBegin (before the GS work is executed) and
// GSGpuBackendGpuTimerEnd (after the swap), read back a few frames later so nothing waits on it.
// Over the display period means the frame is GPU-bound: presents fall to every other refresh
// (the "repeat, skip, repeat, skip" judder of the user's online match, 4 #170).
namespace
{
    bool gpuTimerEnabled()
    {
        static const bool s_on = []()
        {
            const char *value = std::getenv("PS2X_PRESENT_STATS");
            return value != nullptr && *value != 0 && *value != '0';
        }();
        return s_on;
    }
    constexpr int kGpuTimerRing = 8;
    GLuint g_gpuTimerQueries[kGpuTimerRing] = {};
    bool g_gpuTimerPending[kGpuTimerRing] = {};
    uint64_t g_gpuTimerSlotSerial[kGpuTimerRing] = {}; // session 32: the host frame each one measured
    uint64_t g_gpuTimerSerial = 0;                    // host frames begun
    int g_gpuTimerNext = 0;
    bool g_gpuTimerOpen = false;
    uint32_t g_gpuTimerFrames = 0, g_gpuTimerOver16 = 0, g_gpuTimerOver33 = 0;
    double g_gpuTimerSumMs = 0.0, g_gpuTimerMaxMs = 0.0;
    std::chrono::steady_clock::time_point g_gpuTimerWindow = std::chrono::steady_clock::now();
}

uint64_t GSGpuBackendGpuTimerSerial()
{
    return g_gpuTimerSerial;
}

void GSGpuBackendGpuTimerBegin()
{
    ++g_gpuTimerSerial;
    gpuprof::frame();
    if (!gpuTimerEnabled() || glad_glGenQueries == nullptr || g_gpuTimerOpen)
        return;
    if (g_gpuTimerQueries[0] == 0u)
        glGenQueries(kGpuTimerRing, g_gpuTimerQueries);
    // Collect finished queries (oldest first) without blocking.
    for (int i = 0; i < kGpuTimerRing; ++i)
    {
        const int slot = (g_gpuTimerNext + i) % kGpuTimerRing;
        if (!g_gpuTimerPending[slot])
            continue;
        GLint available = 0;
        glGetQueryObjectiv(g_gpuTimerQueries[slot], GL_QUERY_RESULT_AVAILABLE, &available);
        if (!available)
            break;
        GLuint64 ns = 0;
        glGetQueryObjectui64v(g_gpuTimerQueries[slot], GL_QUERY_RESULT, &ns);
        g_gpuTimerPending[slot] = false;
        const double ms = static_cast<double>(ns) / 1.0e6;
        capture::gpuTime(g_gpuTimerSlotSerial[slot], ms);
        ++g_gpuTimerFrames;
        g_gpuTimerSumMs += ms;
        g_gpuTimerMaxMs = std::max(g_gpuTimerMaxMs, ms);
        if (ms > 16.7)
            ++g_gpuTimerOver16;
        if (ms > 33.3)
            ++g_gpuTimerOver33;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - g_gpuTimerWindow >= std::chrono::seconds(2) && g_gpuTimerFrames != 0u)
    {
        latency::deferPrint("[gputime] %u frames: gpu mean=%.2fms max=%.2fms | >16.7ms=%u >33.3ms=%u | scale=%ux\n",
                     g_gpuTimerFrames, g_gpuTimerSumMs / g_gpuTimerFrames, g_gpuTimerMaxMs, g_gpuTimerOver16,
                     g_gpuTimerOver33, GSGpuBackendScale());
        perfreport::addGpuTime(g_gpuTimerFrames, g_gpuTimerSumMs, g_gpuTimerMaxMs, g_gpuTimerOver16);
        g_gpuTimerWindow = now;
        g_gpuTimerFrames = g_gpuTimerOver16 = g_gpuTimerOver33 = 0;
        g_gpuTimerSumMs = g_gpuTimerMaxMs = 0.0;
    }
    if (g_gpuTimerPending[g_gpuTimerNext])
        return; // ring full (the GPU is 8 frames behind): skip this frame's measurement
    glBeginQuery(GL_TIME_ELAPSED, g_gpuTimerQueries[g_gpuTimerNext]);
    g_gpuTimerSlotSerial[g_gpuTimerNext] = g_gpuTimerSerial;
    g_gpuTimerOpen = true;
}

void GSGpuBackendGpuTimerEnd()
{
    if (!g_gpuTimerOpen)
        return;
    glEndQuery(GL_TIME_ELAPSED);
    g_gpuTimerPending[g_gpuTimerNext] = true;
    g_gpuTimerNext = (g_gpuTimerNext + 1) % kGpuTimerRing;
    g_gpuTimerOpen = false;
}

namespace
{
    GLsync g_doneFence = nullptr; // main thread only: after the last frame's last draw, before its swap
}

// Session 28: a fence, not a GL timestamp - reading the GL clock (glGetInteger64v(GL_TIMESTAMP),
// needed to put timestamps on ours) waited 1.7-7.8 ms for NVIDIA's driver thread every time.
void GSGpuBackendMarkFrameDone()
{
    if (glad_glFenceSync == nullptr)
        return;
    if (g_doneFence != nullptr)
        glDeleteSync(g_doneFence);
    g_doneFence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
}

int GSGpuBackendFrameDoneState()
{
    if (g_doneFence == nullptr)
        return -1;
    return glClientWaitSync(g_doneFence, 0u, 0u) != GL_TIMEOUT_EXPIRED ? 1 : 0;
}

bool GSGpuBackendFrameFenceSignaled()
{
    return g_frameFence == nullptr || glClientWaitSync(g_frameFence, 0u, 0u) != GL_TIMEOUT_EXPIRED;
}

void GSGpuBackendWaitFrameFence()
{
    if (g_frameFence == nullptr)
        return;
    const auto start = std::chrono::steady_clock::now();
    // SLEEP, THEN WAIT (session 20). The fence signals when the previous frame has reached the
    // display - about one refresh after it was issued - and NVIDIA's glClientWaitSync with a timeout
    // busy-spins the calling thread for all of it: ~10 ms a frame, most of the main thread's "CPU
    // time" (75% of a core in the intro movie). So: check without blocking, sleep in short steps
    // until ~1.5 ms before the fence is due (issued + one display period), then let the driver's
    // precise wait finish - the swap still goes out right at the refresh, which the display-clock
    // fit (hostDisplayClockUpdate) is built on; a pure sleep-poll wakes up to ~1 ms late and moved
    // its period estimate (16.6652 -> 16.6666 ms). PS2X_FENCE_POLL=0: the driver's wait throughout;
    // =1: sleep-poll throughout (the A/B pair).
    static const int s_mode = []()
    {
        const char *value = std::getenv("PS2X_FENCE_POLL");
        return value == nullptr ? 2 : (*value == '1' ? 1 : (*value == '0' ? 0 : 2));
    }();
    GLenum result = glClientWaitSync(g_frameFence, GL_SYNC_FLUSH_COMMANDS_BIT, 0u);
    if (result == GL_TIMEOUT_EXPIRED && s_mode != 0)
    {
        const int64_t periodNs = hostDisplayPeriodNs() > 0 ? hostDisplayPeriodNs() : 16666667;
        const auto due = g_frameFenceAt + std::chrono::nanoseconds(periodNs);
        const auto sleepUntil = s_mode == 1 ? start + std::chrono::milliseconds(100) : due - std::chrono::microseconds(1500);
        while (result == GL_TIMEOUT_EXPIRED && std::chrono::steady_clock::now() < sleepUntil &&
               std::chrono::steady_clock::now() - start < std::chrono::milliseconds(100))
        {
            std::this_thread::sleep_for(std::chrono::microseconds(250));
            result = glClientWaitSync(g_frameFence, 0u, 0u);
            if (!g_flipFences.empty())
                pollFlipFences(); // a guest held at its flip need not wait for this wait (session 33)
        }
    }
    if (result == GL_TIMEOUT_EXPIRED)
        glClientWaitSync(g_frameFence, 0u, 100000000ull); // at most 100 ms
    glDeleteSync(g_frameFence);
    g_frameFence = nullptr;
    if (!g_flipFences.empty())
        pollFlipFences();

    // PS2X_PRESENT_STATS: how long the frame fence held the main thread (session 20).
    static const bool s_stats = []()
    {
        const char *value = std::getenv("PS2X_PRESENT_STATS");
        return value != nullptr && *value != 0 && *value != '0';
    }();
    if (s_stats)
    {
        static uint32_t s_count = 0, s_over2 = 0;
        static double s_sumMs = 0.0, s_maxMs = 0.0;
        static auto s_window = start;
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        ++s_count;
        s_sumMs += ms;
        s_maxMs = std::max(s_maxMs, ms);
        s_over2 += ms > 2.0 ? 1u : 0u;
        if (start - s_window >= std::chrono::seconds(2))
        {
            latency::deferPrint("[fence] %u waits: mean=%.2fms max=%.2fms >2ms=%u (mode %d)\n", s_count,
                         s_sumMs / s_count, s_maxMs, s_over2, s_mode);
            perfreport::addFence(s_count, s_sumMs, s_maxMs);
            s_count = s_over2 = 0;
            s_sumMs = s_maxMs = 0.0;
            s_window = start;
        }
    }
}

void GSGpuBackendSetFlipThrottle(bool on)
{
    g_flipThrottleOn.store(on, std::memory_order_relaxed);
}

// The guest's thread, as it writes DISPFB (its flip). See the header. The wait is bounded twice:
// 100 ms at most, and none at all when the GPU's progress has not moved for 250 ms - then the
// main thread is held by something else (a pause, a modal window, a driver reset), and waiting
// for it gains nothing.
void GSGpuBackendNoteGuestFlip(uint64_t flip)
{
    g_guestFlip.store(flip, std::memory_order_release);
    const uint64_t lag = flipLagLimit();
    if (lag == 0u || !g_flipThrottleOn.load(std::memory_order_relaxed) ||
        g_activeGpuBackend.load(std::memory_order_relaxed) == nullptr ||
        flip <= g_gpuDoneFlip.load(std::memory_order_acquire) + lag)
        return;
    const int64_t start = steadyNs();
    hostLoopWake(); // execute what the frame recorded and fence it now
    bool timedOut = false, gaveUp = false;
    while (flip > g_gpuDoneFlip.load(std::memory_order_acquire) + lag)
    {
        const int64_t now = steadyNs();
        if (now - g_gpuDoneFlipNs.load(std::memory_order_relaxed) > 250000000ll)
        {
            gaveUp = true;
            break;
        }
        if (now - start > 100000000ll)
        {
            timedOut = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(500));
    }
    const int64_t waitedNs = steadyNs() - start;
    g_flipWaitUsTotal.fetch_add(static_cast<uint64_t>(waitedNs / 1000), std::memory_order_relaxed);

    // [gpu-throttle] every ~2 s while it holds the guest: how often, how long, how far behind.
    static uint32_t s_waits = 0, s_timeouts = 0, s_gaveUp = 0;
    static int64_t s_sumNs = 0, s_maxNs = 0, s_window = 0;
    static uint64_t s_flipsAtWindow = 0;
    ++s_waits;
    s_timeouts += timedOut ? 1u : 0u;
    s_gaveUp += gaveUp ? 1u : 0u;
    s_sumNs += waitedNs;
    s_maxNs = std::max(s_maxNs, waitedNs);
    if (s_window == 0)
    {
        s_window = start;
        s_flipsAtWindow = flip;
    }
    else if (start - s_window >= 2000000000ll)
    {
        std::fprintf(stderr,
                     "[gpu-throttle] %u of %llu flips waited for the GPU (lag limit %llu): mean %.2f ms, max %.2f ms, "
                     "%.0f ms in all | timeouts %u, gave up %u\n",
                     s_waits, (unsigned long long)(flip - s_flipsAtWindow), (unsigned long long)lag,
                     s_sumNs * 1e-6 / s_waits, s_maxNs * 1e-6, s_sumNs * 1e-6, s_timeouts, s_gaveUp);
        s_waits = s_timeouts = s_gaveUp = 0;
        s_sumNs = s_maxNs = 0;
        s_window = start;
        s_flipsAtWindow = flip;
    }
}

void GSGpuBackendSetScale(uint32_t scale)
{
    g_requestedScale.store(std::clamp<uint32_t>(scale, 1u, 8u), std::memory_order_relaxed);
}

void GSGpuBackendSetPictureDelay(int frames)
{
    g_requestedPictureDelay.store(std::clamp(frames, 0, kMaxPictureDelayFrames), std::memory_order_relaxed);
}

void GSGpuBackendInvalidateHostViewport()
{
    g_hostViewportSerial.fetch_add(1u, std::memory_order_acq_rel);
}

uint32_t GSGpuBackendScale()
{
    return g_requestedScale.load(std::memory_order_relaxed);
}

void GSGpuBackend::AfterPresent()
{
    m_impl->evictUnusedTextures();
    m_impl->refillTexturePool();
}

void GSGpuBackendAfterPresent()
{
    if (GSGpuBackend *backend = g_activeGpuBackend.load(std::memory_order_acquire))
        backend->AfterPresent();
}

bool GSGpuBackend::PresentedTexture(uint32_t &glTexture, uint32_t &width, uint32_t &height) const
{
    if (!m_impl->presentedValid)
        return false;
    if (m_impl->delayFrames > 0 && m_impl->delayFilled > 0u)
    {
        // Session 35: the frame `delayFrames` back (the oldest there is while the ring fills).
        const uint32_t n = static_cast<uint32_t>(m_impl->delayRing.size());
        const uint32_t back = std::min<uint32_t>(static_cast<uint32_t>(m_impl->delayFrames), m_impl->delayFilled - 1u);
        const Impl::DelaySlot &slot = m_impl->delayRing[(m_impl->delayHead + n - 1u - back) % n];
        // PS2X_PICTURE_DELAY_LOG=1 (tests): every ~2 s, which present is shown against the newest.
        static const bool s_log = []()
        {
            const char *value = std::getenv("PS2X_PICTURE_DELAY_LOG");
            return value != nullptr && *value == '1';
        }();
        static uint32_t s_calls = 0;
        if (s_log && (++s_calls % 120u) == 0u)
            std::fprintf(stderr, "[gpu] picture delay %d: showing present %llu, newest %llu (ring %u, filled %u)\n",
                         m_impl->delayFrames, static_cast<unsigned long long>(slot.serial),
                         static_cast<unsigned long long>(m_impl->delaySerial), n, m_impl->delayFilled);
        glTexture = slot.tex;
        width = slot.w;
        height = slot.h;
        return true;
    }
    glTexture = m_impl->presTex;
    width = m_impl->presentedW;
    height = m_impl->presentedH;
    return true;
}

void GSGpuBackend::PumpMainThread()
{
    m_impl->pump(false);
}

bool GSGpuBackend::ClearFramebuffer(const GSContext &context, uint32_t rgba)
{
    if (context.frame.fbw == 0u)
        return false;
    std::lock_guard<std::mutex> lock(m_impl->recMutex);
    m_impl->appendLocked(Impl::kClear, static_cast<uint32_t>(m_impl->recording.clears.size()));
    m_impl->recording.clears.emplace_back(context, rgba);
    return true;
}

uint32_t GSGpuBackend::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    m_impl->syncBlocking();
    return m_impl->cpu.ConsumeLocalToHostBytes(dst, maxBytes);
}

uint32_t GSGpuBackend::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    m_impl->syncBlocking();
    return m_impl->cpu.ReadVram(psm, base, bw, x, y);
}

void GSGpuBackend::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    m_impl->syncBlocking();
    m_impl->cpu.WriteVram(psm, base, bw, x, y, value);
    m_impl->allTargetsCpuDirty.store(true);
}

void GSGpuBackend::SnapshotVram(std::vector<uint8_t> &out) const
{
    m_impl->syncBlocking();
    m_impl->cpu.SnapshotVram(out);
}

GSTransferSnapshot GSGpuBackend::GetTransferSnapshot() const
{
    return m_impl->cpu.GetTransferSnapshot(); // debug views only; may lag the guest
}

void GSGpuBackendPumpMainThread()
{
    if (GSGpuBackend *backend = g_activeGpuBackend.load())
        backend->PumpMainThread();
}

void GSGpuBackend::CaptureTotals(uint64_t *out, size_t count, double &execMs) const
{
    m_impl->captureTotals(out, count, execMs);
}

void GSGpuBackendCaptureTotals(uint64_t *out, size_t count, double &execMs)
{
    execMs = 0.0;
    if (GSGpuBackend *backend = g_activeGpuBackend.load())
        backend->CaptureTotals(out, count, execMs);
    else
        for (size_t i = 0; i < count; ++i)
            out[i] = 0u;
}

// gs_frontend.cpp's lockStateFromHost: brackets a BLOCKING acquisition of GS::m_stateMutex on the
// main thread (session 16, 4 #145).
void GSGpuBackendHostWantsGsLock(bool wants)
{
    if (GSGpuBackend *backend = g_activeGpuBackend.load())
        backend->HostWantsGsLock(wants);
}

void GSGpuBackend::HostWantsGsLock(bool wants)
{
    {
        std::lock_guard<std::mutex> lock(m_impl->recMutex);
        m_impl->hostWantsGsLock = wants;
    }
    if (wants)
        m_impl->recCv.notify_all(); // a Submit waiting on back-pressure must re-check and go on
}
