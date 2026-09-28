// The EE thread's float mode (PS2X_FPU_MXCSR) and the float-exception census (session 19,
// AMPLITUDE_RECOMP.md 4 #168). See ps2_fpu_host.h for the mode.
//
// PS2X_FPU_EXC_CENSUS: which guest instructions make the HOST float unit raise divide-by-zero,
// invalid or overflow?
//
// The R5900 FPU has no Inf or NaN: it clamps to +-FLT_MAX, flushes denormals, takes SQRT of |x|
// and gives +-FLT_MAX for x/0. The recompiled code does plain IEEE maths, so every place where
// the two disagree is a place where the host raises one of these exceptions. This unmasks them
// on the EE thread only, names the guest PC (the generated code stores ctx->pc before every
// instruction) and the host RIP of each hit, then re-runs the instruction masked and single-steps
// it so the result is exactly what an ordinary run would have produced.
//
// PS2X_FPU_EXC_CENSUS=1: invalid, divide-by-zero, overflow. =2 adds underflow and denormal input.
// A summary line block `[fpu-census]` is printed by ps2FpuCensusDump (every 10 s and at exit).
// The host RIP tells guest code (sub_XXXXXXXX / nat_*) from runtime code on the same thread;
// resolve it with cdb `ln ps2EntryRunner+<rva>`.

#include "ps2_fpu_host.h"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <tuple>
#include <vector>
#include <xmmintrin.h>

namespace
{
    struct Key
    {
        uint32_t pc;
        uint32_t kinds; // MXCSR flag bits 0..5 that were raised
        uint64_t rva;   // host RIP - image base
        bool operator<(const Key &o) const { return std::tie(pc, kinds, rva) < std::tie(o.pc, o.kinds, o.rva); }
    };

    std::mutex g_mutex;
    std::map<Key, uint64_t> g_counts;
    uint64_t g_total = 0;
    uint32_t g_unmask = 0; // MXCSR exception-mask bits (7..12) to CLEAR on the armed thread
    uint32_t (*g_pcGetter)() = nullptr;
    uintptr_t g_imageBase = 0;
    thread_local bool t_armed = false;
    thread_local bool t_rearmPending = false;

    constexpr uint32_t kFlagBits = 0x3Fu;     // IE DE ZE OE UE PE
    constexpr uint32_t kMaskBits = 0x3Fu << 7; // IM DM ZM OM UM PM

#if defined(_WIN32)
    void setMxcsr(CONTEXT *c, uint32_t value)
    {
        c->MxCsr = value;
        c->FltSave.MxCsr = value;
    }

    LONG CALLBACK censusHandler(EXCEPTION_POINTERS *info)
    {
        if (!t_armed)
            return EXCEPTION_CONTINUE_SEARCH;
        const DWORD code = info->ExceptionRecord->ExceptionCode;
        CONTEXT *c = info->ContextRecord;
        if (code == STATUS_SINGLE_STEP && t_rearmPending)
        {
            // The faulting instruction has now run once with every exception masked: re-arm.
            t_rearmPending = false;
            setMxcsr(c, (c->MxCsr & ~kFlagBits) & ~g_unmask);
            c->EFlags &= ~0x100u;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
        // x64 Windows reports an SSE #XM under the specific code (0xC0000091 for an overflow),
        // the MULTIPLE_* codes only when several flags are raised at once.
        switch (code)
        {
        case STATUS_FLOAT_DENORMAL_OPERAND:
        case STATUS_FLOAT_DIVIDE_BY_ZERO:
        case STATUS_FLOAT_INEXACT_RESULT:
        case STATUS_FLOAT_INVALID_OPERATION:
        case STATUS_FLOAT_OVERFLOW:
        case STATUS_FLOAT_STACK_CHECK:
        case STATUS_FLOAT_UNDERFLOW:
        case STATUS_FLOAT_MULTIPLE_FAULTS:
        case STATUS_FLOAT_MULTIPLE_TRAPS:
            break;
        default:
            return EXCEPTION_CONTINUE_SEARCH;
        }
        const uint32_t raised = c->MxCsr & kFlagBits & (g_unmask >> 7);
        const uint32_t pc = g_pcGetter ? g_pcGetter() : 0u;
        const uint64_t rva = static_cast<uint64_t>(c->Rip - g_imageBase);
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            ++g_counts[Key{pc, raised, rva}];
            ++g_total;
        }
        // Re-execute masked (the default IEEE result, as in an ordinary run), then trap once more.
        setMxcsr(c, (c->MxCsr & ~kFlagBits) | kMaskBits);
        c->EFlags |= 0x100u;
        t_rearmPending = true;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
#endif

    const char *kindName(uint32_t kinds, char *buf, size_t size)
    {
        static const char *names[6] = {"invalid", "denormal", "divzero", "overflow", "underflow", "inexact"};
        buf[0] = 0;
        size_t used = 0;
        for (int i = 0; i < 6; ++i)
        {
            if (kinds & (1u << i))
            {
                int n = std::snprintf(buf + used, size - used, "%s%s", used ? "+" : "", names[i]);
                if (n > 0)
                    used += static_cast<size_t>(n);
            }
        }
        return buf;
    }
}

uint32_t ps2FpuGuestModeBits()
{
    static const uint32_t bits = []() -> uint32_t
    {
        const char *value = std::getenv("PS2X_FPU_MXCSR");
        if (value != nullptr && value[0] == '0' && value[1] == 0)
            return 0u;
        return 0xE040u; // FTZ (15) + round toward zero (13-14) + DAZ (6)
    }();
    return bits;
}

void ps2FpuApplyGuestMode()
{
#if defined(PS2X_HAVE_MXCSR)
    const uint32_t bits = ps2FpuGuestModeBits();
    if (bits == 0u)
        return;
    const unsigned int csr = _mm_getcsr();
    const unsigned int want = (csr & ~0xE040u) | bits;
    if (csr != want)
        _mm_setcsr(want);
#endif
}

int ps2FpuCensusLevel()
{
    static const int level = []()
    {
        const char *value = std::getenv("PS2X_FPU_EXC_CENSUS");
        return value != nullptr ? std::atoi(value) : 0;
    }();
    return level;
}

void ps2FpuCensusArmCurrentThread(uint32_t (*pcGetter)())
{
#if defined(_WIN32)
    const int level = ps2FpuCensusLevel();
    if (level <= 0)
        return;
    static std::once_flag once;
    std::call_once(once, []()
                   {
        g_imageBase = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
        AddVectoredExceptionHandler(1, censusHandler); });
    g_pcGetter = pcGetter;
    // IM (bit 7), ZM (9), OM (10); level 2 adds DM (8) and UM (11).
    g_unmask = (1u << 7) | (1u << 9) | (1u << 10);
    if (level >= 2)
        g_unmask |= (1u << 8) | (1u << 11);
    t_armed = true;
    unsigned int csr = _mm_getcsr();
    _mm_setcsr((csr & ~kFlagBits) & ~g_unmask);
    std::fprintf(stderr, "[fpu-census] armed on this thread (level %d, MXCSR 0x%04X -> 0x%04X)\n",
                 level, csr, _mm_getcsr());
#else
    (void)pcGetter;
#endif
}

void ps2FpuCensusDump(const char *when)
{
    if (ps2FpuCensusLevel() <= 0)
        return;
    std::vector<std::pair<Key, uint64_t>> rows;
    uint64_t total = 0;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        rows.assign(g_counts.begin(), g_counts.end());
        total = g_total;
    }
    std::sort(rows.begin(), rows.end(), [](const auto &a, const auto &b)
              { return a.second > b.second; });
    std::fprintf(stderr, "[fpu-census] %s: %llu host FP exceptions at %zu (pc, kind, rip) sites\n", when,
                 static_cast<unsigned long long>(total), rows.size());
    char buf[96];
    size_t shown = 0;
    for (const auto &[key, count] : rows)
    {
        if (++shown > 200)
            break;
        std::fprintf(stderr, "[fpu-census]   pc=0x%06X %-20s rva=0x%llX count=%llu\n", key.pc,
                     kindName(key.kinds, buf, sizeof(buf)), static_cast<unsigned long long>(key.rva),
                     static_cast<unsigned long long>(count));
    }
    std::fflush(stderr);
}
