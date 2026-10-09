#include "ps2_runtime.h"
#include "runtime/ps2_gfx_census.h" // TEMP diag
#include "runtime/ps2_perf_report.h"
#include "runtime/ps2_capture.h"
#include "runtime/ps2_latency.h"
#include "runtime/ps2_host_menu.h"

// GLFW is inside raylib: to take back a close request the player cancels (session 23).
extern "C"
{
    struct GLFWwindow;
    GLFWwindow *glfwGetCurrentContext(void);
    void glfwSetWindowShouldClose(GLFWwindow *window, int value);
}
#include "ps2_log.h"
#include "ps2_stubs.h"
#include "ps2_syscalls.h"
#include "game_overrides.h"
#include "ps2_runtime_macros.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_audio_mixer.h"
#include "runtime/ee_scheduler.h"
#include "ThreadNaming.h"
#include "Kernel/Stubs/Audio.h"
#include "Kernel/Stubs/GS.h"
#include "Kernel/Stubs/MPEG.h"
#include "ps2_host_backend.h"
#include "ps2_iop_host.h"
#include "ps2_fpu_host.h"
#include "runtime/ps2_keyboard.h"
#include "runtime/ps2_thread_stats.h"
#include "runtime/ps2_host_gamepad.h"
#include "runtime/ps2_video_timeline.h"
#include <cmath>
#include "ps2x/iop/iop_subsystem.h"

void ps2EnableVif1Async(); // ps2_memory.cpp: turns the VIF1 worker on for the game runner

#include <iostream>
#include <fstream>
#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <utility>
#include <cstdio>
#include <cstring>
#include <limits>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <atomic>
#include <thread>
#include "runtime/gs/gs_gpu_backend.h"
#include "runtime/ps2_host_settings.h"
#include "rlgl.h" // rlGetShaderIdDefault (the Area filter, session 28)
#include "runtime/ps2_disc.h"
#include "runtime/ps2_audio_wasapi.h"
#include "runtime/ps2_harmonix_synth.h"
#include <iterator>
#include <unordered_map>
#include <mutex>
#include <set>
#include <sstream>
#include <vector>
#include <string>

namespace ps2_stubs
{
    void resetSifState();
}

#define ELF_MAGIC 0x464C457F // "\x7FELF" in little endian
#define ET_EXEC 2            // Executable file
#define EM_MIPS 8            // MIPS architecture
#define PT_LOAD 1            // Loadable segment

// --- EE checkpoint suspend bookkeeping (session 9) ---------------------------------------
// A checkpoint inside dispatchGuestBranch unwinds the whole native stack by returning false;
// the generated code turns that into `return;` at every level and the scheduler resumes at
// ctx->pc. Frames above the suspension point must NOT interpret ctx->pc as "the callee
// finished" - with a recursive guest function (sub_243F98 <-> sub_248240 here) the suspended
// target can be equal to an outer frame's own entry PC or fallthrough PC, and that frame then
// swallows the suspension, discards the resume point and continues with the abandoned
// callee's registers. This serial makes the suspension explicit and unambiguous.
constinit thread_local uint64_t g_ps2GuestSuspendSerial = 0u;
constinit thread_local Ps2DispatchHistory g_ps2DispatchHistory; // ps2_runtime.h (session 33)
static std::atomic<uint64_t> g_suspendSwallowed{0u};
static std::atomic<uint64_t> g_suspendTotal{0u};
static std::atomic<uint64_t> g_suspendPropagated{0u};

// PS2X_CHECKPOINT_STRESS=<n>: also treat every n-th guest transfer as an EE safe point. The
// real checkpoint fires a few times a second, which makes the swallow below a once-a-minute
// event; this raises the density so a run either survives it or dies in seconds.
static uint32_t checkpointStressPeriod()
{
    static const uint32_t s_period = []()
    {
        const char *value = std::getenv("PS2X_CHECKPOINT_STRESS");
        const long parsed = value ? std::strtol(value, nullptr, 10) : 0;
        return parsed > 0 ? static_cast<uint32_t>(parsed) : 0u;
    }();
    return s_period;
}

// PS2X_SUSPEND_LEGACY=1: restore the pre-fix behaviour (frames above a suspension interpret
// ctx->pc themselves). Only useful next to PS2X_CHECKPOINT_STRESS, to show the defect.
static bool suspendLegacy()
{
    static const bool s_legacy = []()
    {
        const char *value = std::getenv("PS2X_SUSPEND_LEGACY");
        return value != nullptr && *value != 0 && *value != '0';
    }();
    return s_legacy;
}

// PS2X_TRACE_CALLS=<hex>[,<hex>...][;names=a,b,...]: print every guest call to those exact
// targets, with the song tick and the argument registers. Amplitude's Basic Training is driven by
// a script whose commands are 26 separate handler functions (tutorial_print, enable_next, ...), so
// watching the command stream would otherwise need a probe in 26 generated files and a rebuild.
struct TraceCallTarget
{
    uint32_t address;
    std::string name;
};

static const std::vector<TraceCallTarget> &traceCallTargets()
{
    static const std::vector<TraceCallTarget> s_targets = []()
    {
        std::vector<TraceCallTarget> out;
        const char *value = std::getenv("PS2X_TRACE_CALLS");
        if (!value || !*value)
            return out;
        std::string spec(value);
        std::string names;
        const size_t semi = spec.find(';');
        if (semi != std::string::npos)
        {
            const std::string tail = spec.substr(semi + 1);
            const size_t eq = tail.find('=');
            names = (eq == std::string::npos) ? tail : tail.substr(eq + 1);
            spec = spec.substr(0, semi);
        }
        size_t namePos = 0;
        size_t pos = 0;
        while (pos < spec.size())
        {
            size_t comma = spec.find(',', pos);
            if (comma == std::string::npos)
                comma = spec.size();
            const std::string token = spec.substr(pos, comma - pos);
            if (!token.empty())
            {
                TraceCallTarget target{};
                target.address = static_cast<uint32_t>(std::strtoul(token.c_str(), nullptr, 16));
                if (namePos <= names.size() && !names.empty())
                {
                    size_t nc = names.find(',', namePos);
                    if (nc == std::string::npos)
                        nc = names.size();
                    if (namePos < names.size())
                        target.name = names.substr(namePos, nc - namePos);
                    namePos = nc + 1;
                }
                if (target.address != 0u)
                    out.push_back(std::move(target));
            }
            pos = comma + 1;
        }
        std::cerr << "[trace] watching " << out.size() << " call targets" << std::endl;
        return out;
    }();
    return s_targets;
}

// The song clock the whole comparison is anchored on: *(0x440D44) then +344 as a float.
static float traceSongTick(const uint8_t *rdram)
{
    if (!rdram)
        return 0.0f;
    uint32_t object = 0u;
    std::memcpy(&object, rdram + (0x00440D44u & 0x01FFFFFFu), sizeof(object));
    if (object == 0u)
        return 0.0f;
    uint32_t bits = 0u;
    std::memcpy(&bits, rdram + ((object + 344u) & 0x01FFFFFFu), sizeof(bits));
    float tick = 0.0f;
    std::memcpy(&tick, &bits, sizeof(tick));
    return tick;
}

static uint32_t suspendTraceLimit()
{
    static const uint32_t s_limit = []()
    {
        const char *value = std::getenv("PS2X_SUSPEND_TRACE");
        if (!value || *value == 0 || *value == '0')
        {
            return 0u;
        }
        const long parsed = std::strtol(value, nullptr, 10);
        return parsed > 1 ? static_cast<uint32_t>(parsed) : 20u;
    }();
    return s_limit;
}

// Prints the three suspend counters periodically so that "no [suspend-swallow] lines" can be
// told apart from "the diagnostic never ran".
static void reportSuspendStats()
{
    static std::atomic<uint64_t> s_nextReport{1u};
    const uint64_t propagated = g_suspendPropagated.load(std::memory_order_relaxed);
    uint64_t due = s_nextReport.load(std::memory_order_relaxed);
    if (propagated < due)
    {
        return;
    }
    if (!s_nextReport.compare_exchange_strong(due, due * 4u, std::memory_order_relaxed))
    {
        return;
    }
    std::cerr << "[suspend-stats] checkpoints=" << std::dec
              << g_suspendTotal.load(std::memory_order_relaxed)
              << " propagatedFrames=" << propagated
              << " wouldHaveSwallowed=" << g_suspendSwallowed.load(std::memory_order_relaxed)
              << std::endl;
}

static constexpr int FB_WIDTH = 640;
static constexpr int FB_HEIGHT = 512;
static constexpr int DEFAULT_DISPLAY_HEIGHT = 448;
static constexpr uint32_t DEFAULT_FB_SIZE = FB_WIDTH * FB_HEIGHT * 4;
static constexpr uint32_t DEFAULT_FB_ADDR = (PS2_RAM_SIZE - DEFAULT_FB_SIZE - 0x10000u);
#if defined(PLATFORM_VITA)
static constexpr int HOST_WINDOW_WIDTH = 960;
static constexpr int HOST_WINDOW_HEIGHT = 544;
#else
static constexpr int HOST_WINDOW_WIDTH = FB_WIDTH;
static constexpr int HOST_WINDOW_HEIGHT = DEFAULT_DISPLAY_HEIGHT;
#endif
struct ElfHeader
{
    uint32_t magic;
    uint8_t elf_class;
    uint8_t endianness;
    uint8_t version;
    uint8_t os_abi;
    uint8_t abi_version;
    uint8_t padding[7];
    uint16_t type;
    uint16_t machine;
    uint32_t version2;
    uint32_t entry;
    uint32_t phoff;
    uint32_t shoff;
    uint32_t flags;
    uint16_t ehsize;
    uint16_t phentsize;
    uint16_t phnum;
    uint16_t shentsize;
    uint16_t shnum;
    uint16_t shstrndx;
};

struct ProgramHeader
{
    uint32_t type;
    uint32_t offset;
    uint32_t vaddr;
    uint32_t paddr;
    uint32_t filesz;
    uint32_t memsz;
    uint32_t flags;
    uint32_t align;
};

namespace
{
    constexpr uint32_t kGuestHeapDefaultBase = 0x00100000u;
    constexpr uint32_t kGuestHeapDefaultAlignment = 16u;
    constexpr uint32_t kGuestHeapSafetyPad = 0x1000u;
    constexpr uint32_t kGuestHeapDefaultLimit = 0x01F00000u;

    constexpr uint32_t COP0_CAUSE_EXCCODE_MASK = 0x0000007Cu;
    constexpr uint32_t COP0_CAUSE_BD = 0x80000000u;
    constexpr uint32_t COP0_STATUS_EXL = 0x00000002u;
    constexpr uint32_t COP0_STATUS_BEV = 0x00400000u;
    constexpr uint32_t EXCEPTION_VECTOR_GENERAL = 0x80000080u;
    constexpr uint32_t EXCEPTION_VECTOR_TLB_REFILL = 0x80000000u;
    constexpr uint32_t EXCEPTION_VECTOR_BOOT = 0xBFC00200u;

    bool computeFileCrc32(const std::string &path, uint32_t &crcOut)
    {
        std::ifstream file(path, std::ios::binary);
        if (!file.is_open())
        {
            return false;
        }

        static const std::array<uint32_t, 256> table = []
        {
            std::array<uint32_t, 256> values{};
            for (uint32_t i = 0; i < values.size(); ++i)
            {
                uint32_t value = i;
                for (uint32_t bit = 0; bit < 8; ++bit)
                {
                    value = (value & 1u) ? (0xEDB88320u ^ (value >> 1u)) : (value >> 1u);
                }
                values[i] = value;
            }
            return values;
        }();

        uint32_t crc = 0xFFFFFFFFu;
        std::array<uint8_t, 16 * 1024> buffer{};
        while (file.good())
        {
            file.read(reinterpret_cast<char *>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
            const std::streamsize count = file.gcount();
            for (std::streamsize i = 0; i < count; ++i)
            {
                crc = table[(crc ^ buffer[static_cast<size_t>(i)]) & 0xFFu] ^ (crc >> 8u);
            }
        }
        if (file.bad())
        {
            return false;
        }
        crcOut = ~crc;
        return true;
    }

    void pushDispatchPc(uint32_t pc)
    {
        Ps2DispatchHistory &h = g_ps2DispatchHistory;
        h.pcs[h.next] = pc;
        h.next = (h.next + 1u) % static_cast<uint32_t>(h.pcs.size());
        if (h.next == 0u)
        {
            h.wrapped = true;
        }
    }

    std::string formatDispatchHistory()
    {
        const Ps2DispatchHistory &h = g_ps2DispatchHistory;
        const uint32_t count = h.wrapped ? static_cast<uint32_t>(h.pcs.size()) : h.next;
        if (count == 0u)
        {
            return "(empty)";
        }

        std::ostringstream oss;
        bool first = true;
        for (uint32_t i = 0u; i < count; ++i)
        {
            const uint32_t idx = (h.next + h.pcs.size() - count + i) % static_cast<uint32_t>(h.pcs.size());
            if (!first)
            {
                oss << " -> ";
            }
            first = false;
            oss << "0x" << std::hex << h.pcs[idx];
        }
        return oss.str();
    }

    uint32_t selectExceptionVector(const R5900Context *ctx, bool tlbRefill)
    {
        if (ctx->cop0_status & COP0_STATUS_BEV)
        {
            return EXCEPTION_VECTOR_BOOT;
        }
        return tlbRefill ? EXCEPTION_VECTOR_TLB_REFILL : EXCEPTION_VECTOR_GENERAL;
    }

    void seedVu0IdleSuccess(R5900Context *ctx)
    {
        if (!ctx)
        {
            return;
        }

        ctx->vu0_clip_flags = 0;
        ctx->vu0_clip_flags2 = 0;
        ctx->vu0_mac_flags = 0;
        ctx->vu0_status = 0;
        ctx->vu0_q = 1.0f;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));
        ctx->vu0_vpu_stat = 0;
        ctx->vu0_vpu_stat2 = 0;
    }

    void copyVu0ContextToState(const R5900Context *ctx, VU1State &state)
    {
        std::memset(&state, 0, sizeof(state));

        for (uint32_t i = 0; i < 32u; ++i)
        {
            _mm_storeu_ps(state.vf[i], ctx->vu0_vf[i]);
        }
        for (uint32_t i = 0; i < 16u; ++i)
        {
            state.vi[i] = static_cast<int16_t>(ctx->vi[i]);
        }

        _mm_storeu_ps(state.acc, ctx->vu0_acc);
        state.q = ctx->vu0_q;
        state.p = ctx->vu0_p;
        state.i = ctx->vu0_i;
        alignas(16) uint32_t rWords[4]{};
        _mm_storeu_si128(reinterpret_cast<__m128i *>(rWords), _mm_castps_si128(ctx->vu0_r));
        state.r = 0x3F800000u | (rWords[0] & 0x007FFFFFu);
        state.pc = ctx->vu0_pc;
        state.mac = ctx->vu0_mac_flags;
        state.clip = ctx->vu0_clip_flags;
        state.status = ctx->vu0_status;
        state.itop = ctx->vu0_itop;
        state.dBitEnabled = (ctx->vu0_fbrst & (1u << 2)) != 0u;
        state.tBitEnabled = (ctx->vu0_fbrst & (1u << 3)) != 0u;

        state.vf[0][0] = 0.0f;
        state.vf[0][1] = 0.0f;
        state.vf[0][2] = 0.0f;
        state.vf[0][3] = 1.0f;
        state.vi[0] = 0;
    }

    void copyVu0StateToContext(const VU1State &state, R5900Context *ctx)
    {
        for (uint32_t i = 0; i < 32u; ++i)
        {
            ctx->vu0_vf[i] = _mm_loadu_ps(state.vf[i]);
        }
        for (uint32_t i = 0; i < 16u; ++i)
        {
            ctx->vi[i] = static_cast<uint16_t>(state.vi[i]);
        }

        ctx->vu0_acc = _mm_loadu_ps(state.acc);
        ctx->vu0_q = state.q;
        ctx->vu0_p = state.p;
        ctx->vu0_i = state.i;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(static_cast<int32_t>(state.r)));
        ctx->vu0_mac_flags = state.mac;
        ctx->vu0_clip_flags = state.clip;
        ctx->vu0_clip_flags2 = state.clip;
        ctx->vu0_status = static_cast<uint16_t>(state.status);
        ctx->vu0_itop = state.itop;
        ctx->vu0_pc = state.pc;
        ctx->vu0_tpc = state.pc;
        ctx->vu0_vpu_stat = (ctx->vu0_vpu_stat & 0xFF00u) | (state.stoppedByD ? (1u << 1) : 0u) | (state.stoppedByT ? (1u << 2) : 0u);
        ctx->vu0_vpu_stat2 = 0;

        ctx->vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
        ctx->vi[0] = 0;
    }

    void raiseCop0Exception(R5900Context *ctx, uint32_t exceptionCode, bool tlbRefill = false)
    {
        if (ctx->in_delay_slot)
        {
            ctx->cop0_epc = ctx->branch_pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~COP0_CAUSE_EXCCODE_MASK) |
                              ((exceptionCode << 2) & COP0_CAUSE_EXCCODE_MASK) |
                              COP0_CAUSE_BD;
        }
        else
        {
            ctx->cop0_epc = ctx->pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~(COP0_CAUSE_EXCCODE_MASK | COP0_CAUSE_BD)) |
                              ((exceptionCode << 2) & COP0_CAUSE_EXCCODE_MASK);
        }

        ctx->cop0_status |= COP0_STATUS_EXL;
        ctx->pc = selectExceptionVector(ctx, tlbRefill);
        ctx->in_delay_slot = false;
    }

    std::filesystem::path normalizeAbsolutePath(const std::filesystem::path &path)
    {
        if (path.empty())
        {
            return {};
        }

#if defined(PLATFORM_VITA)
        const std::string generic = path.generic_string();
        const std::size_t colon = generic.find(':');
        if (colon != std::string::npos && colon != 0u)
        {
            const std::size_t slash = generic.find_first_of("/\\");
            if (slash == std::string::npos || colon < slash)
            {
                return path.lexically_normal();
            }
        }
#endif

        std::error_code ec;
        const std::filesystem::path absolute = std::filesystem::absolute(path, ec);
        if (ec)
        {
            return path.lexically_normal();
        }
        return absolute.lexically_normal();
    }

    PS2Runtime::IoPaths &runtimeIoPaths()
    {
        static PS2Runtime::IoPaths paths = []()
        {
            PS2Runtime::IoPaths defaults;
            std::error_code ec;
            const std::filesystem::path cwd = std::filesystem::current_path(ec);
            defaults.elfDirectory = ec ? std::filesystem::path(".") : cwd.lexically_normal();
            defaults.hostRoot = defaults.elfDirectory;
            defaults.cdRoot = defaults.elfDirectory;
            defaults.mcRoot = defaults.elfDirectory / "mc0";
            return defaults;
        }();

        return paths;
    }

    std::string readGuestPrintableString(const uint8_t *rdram, uint32_t addr, size_t maxLen)
    {
        std::string out;
        if (!rdram || maxLen == 0)
        {
            return out;
        }

        out.reserve(std::min<size_t>(maxLen, 64));
        for (size_t i = 0; i < maxLen; ++i)
        {
            const char ch = static_cast<char>(rdram[(addr + static_cast<uint32_t>(i)) & PS2_RAM_MASK]);
            if (ch == '\0')
            {
                break;
            }
            if (ch >= 0x20 && ch < 0x7F)
            {
                out.push_back(ch);
            }
            else
            {
                out.push_back('.');
            }
        }
        return out;
    }
}

// PS2X_DUMP_FRAMES=<dir> saves every Nth presented frame as PNG (N from PS2X_DUMP_FRAMES_EVERY, default 60),
// so progress can be judged without capturing the window.
// PS2X_DUMP_VRAM=1 (with PS2X_DUMP_FRAMES): next to each dumped frame, also save the display
// framebuffer and both drawing contexts read straight from GS VRAM, to tell rendering problems
// apart from presentation problems.
static void DumpFramebufferFromVram(PS2Runtime *rt, const std::string &basePath, const char *label,
                                    uint32_t fbp, uint32_t fbw, uint32_t psm)
{
    constexpr uint32_t kWidth = 640u;
    constexpr uint32_t kHeight = 512u;
    if (fbw == 0u)
    {
        return;
    }
    std::vector<uint8_t> pixels(static_cast<size_t>(kWidth) * kHeight * 4u, 0u);
    for (uint32_t y = 0; y < kHeight; ++y)
    {
        for (uint32_t x = 0; x < kWidth; ++x)
        {
            // FRAME/DISPFB bases count 2048-word pages; VRAM addressing takes 64-word blocks.
            const uint32_t value = rt->gs().ReadVram(psm, fbp << 5u, fbw, x, y);
            uint8_t *out = pixels.data() + (static_cast<size_t>(y) * kWidth + x) * 4u;
            if (psm == 2u || psm == 10u) // PSMCT16 / PSMCT16S: 5-5-5-1
            {
                out[0] = static_cast<uint8_t>(((value >> 0) & 0x1Fu) << 3);
                out[1] = static_cast<uint8_t>(((value >> 5) & 0x1Fu) << 3);
                out[2] = static_cast<uint8_t>(((value >> 10) & 0x1Fu) << 3);
            }
            else
            {
                out[0] = static_cast<uint8_t>(value);
                out[1] = static_cast<uint8_t>(value >> 8);
                out[2] = static_cast<uint8_t>(value >> 16);
            }
            out[3] = 0xFFu;
        }
    }
    Image image{pixels.data(), static_cast<int>(kWidth), static_cast<int>(kHeight), 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
    const std::string path = basePath + "_" + label + "_fbp" + std::to_string(fbp) + "_psm" + std::to_string(psm) + ".png";
    ExportImage(image, path.c_str());
}

static void DumpVramFramebuffers(PS2Runtime *rt, const char *dir, uint64_t vsyncTick)
{
    static const bool s_enabled = []()
    {
        const char *value = std::getenv("PS2X_DUMP_VRAM");
        return value && *value && *value != '0';
    }();
    if (!s_enabled || !rt)
    {
        return;
    }
    const std::string basePath = std::string(dir) + "/frame_" + std::to_string(vsyncTick);
    const uint64_t dispfb1 = rt->memory().gs().dispfb1;
    DumpFramebufferFromVram(rt, basePath, "disp1", static_cast<uint32_t>(dispfb1 & 0x1FFu),
                            static_cast<uint32_t>((dispfb1 >> 9) & 0x3Fu), static_cast<uint32_t>((dispfb1 >> 15) & 0x1Fu));
    for (int context = 0; context < 2; ++context)
    {
        const GSFrameReg frame = rt->gs().getContextFrame(context);
        DumpFramebufferFromVram(rt, basePath, context == 0 ? "ctx1" : "ctx2", frame.fbp, frame.fbw, frame.psm);
    }
}

static bool DumpPresentedFrameIfRequested(PS2Runtime *rt, const std::vector<uint8_t> &rgba, uint32_t width, uint32_t height, uint64_t vsyncTick)
{
    static const char *const s_dir = std::getenv("PS2X_DUMP_FRAMES");
    if (!s_dir || !*s_dir || width == 0u || height == 0u || rgba.size() < static_cast<size_t>(width) * height * 4u)
    {
        return false;
    }
    static const uint32_t s_every = []()
    {
        const char *every = std::getenv("PS2X_DUMP_FRAMES_EVERY");
        const long value = every ? std::strtol(every, nullptr, 10) : 0;
        return value > 0 ? static_cast<uint32_t>(value) : 60u;
    }();
    // PS2X_DUMP_FRAMES_FROM / _TO (session 20): only frames in that vsync tick range.
    static const uint64_t s_from = std::getenv("PS2X_DUMP_FRAMES_FROM") ? std::strtoull(std::getenv("PS2X_DUMP_FRAMES_FROM"), nullptr, 10) : 0ull;
    static const uint64_t s_to = std::getenv("PS2X_DUMP_FRAMES_TO") ? std::strtoull(std::getenv("PS2X_DUMP_FRAMES_TO"), nullptr, 10) : ~0ull;
    if (vsyncTick < s_from || vsyncTick > s_to)
        return false;
    static uint32_t s_uploads = 0u;
    if ((s_uploads++ % s_every) != 0u)
    {
        return false;
    }

    // Framebuffer alpha is blending data, not display opacity.
    std::vector<uint8_t> opaque(rgba.begin(), rgba.begin() + static_cast<std::ptrdiff_t>(width) * height * 4);
    for (size_t i = 3; i < opaque.size(); i += 4)
    {
        opaque[i] = 0xFFu;
    }
    Image image{opaque.data(), static_cast<int>(width), static_cast<int>(height), 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
    const std::string path = std::string(s_dir) + "/frame_" + std::to_string(vsyncTick) + ".png";
    ExportImage(image, path.c_str());
    DumpVramFramebuffers(rt, s_dir, vsyncTick);
    return true;
}

// The window loop waits for each guest vsync instead of running on raylib's 60 fps timer (4 #149).
// Off for PS2X_UNCAPPED (nothing to wait for) and with PS2X_PRESENT_PACING=timer (the old way).
static bool presentPacedByGuest()
{
    static const bool s_paced = []()
    {
        const char *pacing = std::getenv("PS2X_PRESENT_PACING");
        if (pacing != nullptr && std::strcmp(pacing, "timer") == 0)
            return false;
        const char *uncapped = std::getenv("PS2X_UNCAPPED");
        return !(uncapped != nullptr && *uncapped != 0 && *uncapped != '0');
    }();
    return s_paced;
}

// PS2X_CATCHUP_TRACE=1 (diag, session 28): the last frames' present timeline, printed when the
// frame queue is found a refresh behind - what made a frame miss its refresh.
namespace catchuptrace
{
    struct Frame
    {
        uint64_t tick = 0;
        int64_t loopTop = 0, tickSeen = 0, flip = 0, stage0 = 0, uploaded = 0, drawn = 0, fenceDone = 0, swapBegin = 0,
                swapEnd = 0, vblank = 0, refreshPhase = 0, refreshPeriod = 0;
        bool prevFenceSignaled = true;
        int64_t pumpMax = 0, pumpMaxStart = 0, waitMax = 0, waitMaxStart = 0; // longest pump / loop wait while waiting
        int64_t pumpSum = 0; // session 32 (the capture): all of them
        int64_t holdNs = 0;  // session 34: the composed hold before the swap
        uint32_t pumps = 0;
    };
    Frame g_ring[16];
    unsigned g_next = 0;
    Frame g_cur;
    bool on()
    {
        static const bool s_on = []()
        {
            const char *value = std::getenv("PS2X_CATCHUP_TRACE");
            return (value != nullptr && *value != 0 && *value != '0') || capture::enabled();
        }();
        return s_on;
    }
    void commit()
    {
        if (!on())
            return;
        g_ring[g_next++ % 16u] = g_cur;
        g_cur = Frame{};
    }
    void timed(int64_t start, int64_t end, bool pump)
    {
        if (pump)
        {
            g_cur.pumpSum += end - start;
            ++g_cur.pumps;
        }
        int64_t &mx = pump ? g_cur.pumpMax : g_cur.waitMax;
        int64_t &at = pump ? g_cur.pumpMaxStart : g_cur.waitMaxStart;
        if (end - start > mx)
        {
            mx = end - start;
            at = start;
        }
    }
    void dump(const char *why)
    {
        if (!on())
            return;
        std::fprintf(stderr, "[catchup-trace] %s - the last frames, ms after their VBlank (refresh = where the panel's real "
                             "refresh sits after the VBlank):\n", why);
        for (unsigned i = 0; i < 16u; ++i)
        {
            const Frame &f = g_ring[(g_next + i) % 16u];
            if (f.tick == 0u || f.vblank == 0)
                continue;
            auto ms = [&](int64_t t) { return t != 0 ? static_cast<double>(t - f.vblank) * 1e-6 : -1.0; };
            double refresh = -1.0;
            if (f.refreshPeriod > 0)
            {
                int64_t d = (f.refreshPhase - f.vblank) % f.refreshPeriod;
                if (d < 0)
                    d += f.refreshPeriod;
                refresh = static_cast<double>(d) * 1e-6;
            }
            std::fprintf(stderr,
                         "[catchup-trace]   tick %llu: loop %.2f seen %.2f flip %.2f up %.2f drawn %.2f fence %.2f swap %.2f-%.2f "
                         "| next refresh %.2f | prev fence %s | longest pump %.2f at %.2f, wait %.2f at %.2f\n",
                         (unsigned long long)f.tick, ms(f.loopTop), ms(f.tickSeen), ms(f.flip), ms(f.uploaded), ms(f.drawn),
                         ms(f.fenceDone), ms(f.swapBegin), ms(f.swapEnd), refresh, f.prevFenceSignaled ? "done" : "PENDING",
                         static_cast<double>(f.pumpMax) * 1e-6, ms(f.pumpMaxStart), static_cast<double>(f.waitMax) * 1e-6,
                         ms(f.waitMaxStart));
        }
    }
}

// Session 32: the performance capture's record of this host frame (runtime/ps2_capture.h) - the
// catch-up trace's timeline (--capture turns it on) plus the GPU backend's counters.
static void captureFrame(bool skipped)
{
    if (!capture::enabled())
        return;
    const catchuptrace::Frame &c = catchuptrace::g_cur;
    capture::Frame f;
    f.serial = GSGpuBackendGpuTimerSerial();
    f.tick = c.tick;
    f.loopTop = c.loopTop;
    f.tickSeen = c.tickSeen;
    f.flip = c.flip;
    f.stage0 = c.stage0;
    f.uploaded = c.uploaded;
    f.drawn = c.drawn;
    f.fenceDone = c.fenceDone;
    f.swapBegin = c.swapBegin;
    f.swapEnd = c.swapEnd;
    f.vblank = c.vblank;
    f.pumpNs = c.pumpSum;
    f.pumpMaxNs = c.pumpMax;
    f.holdNs = c.holdNs;
    f.pumps = c.pumps;
    f.prevFenceDone = c.prevFenceSignaled;
    f.skipped = skipped;
    GSGpuBackendCaptureTotals(f.gs, capture::GsCount, f.gsExecMs);
    capture::frame(f);
}

// Session 28: the "Area" scaling filter - a box filter over the exact footprint of each screen pixel
// in the source texture (screen-space derivatives give it, textureSize the texel grid), so it scales
// down without shimmer (5x on a 1440p screen) and up with crisp, anti-aliased pixel edges. Loaded on
// first use; nullptr if it does not compile (the picture is then drawn bilinear).
static const Shader *hostAreaScaleShader()
{
    static Shader s_shader{};
    static bool s_tried = false, s_ok = false;
    if (!s_tried)
    {
        s_tried = true;
        static const char *kFragment = R"(#version 330
in vec2 fragTexCoord;
in vec4 fragColor;
uniform sampler2D texture0;
uniform vec4 colDiffuse;
uniform vec2 region; // the displayed part of the texture, as a fraction of it
out vec4 finalColor;
void main()
{
    vec2 size = vec2(textureSize(texture0, 0));
    vec2 p = fragTexCoord * size;
    vec2 ext = max(vec2(abs(dFdx(p.x)) + abs(dFdy(p.x)), abs(dFdx(p.y)) + abs(dFdy(p.y))), vec2(1e-4));
    vec2 p0 = p - 0.5 * ext;
    vec2 p1 = p + 0.5 * ext;
    ivec2 t0 = ivec2(floor(p0));
    ivec2 t1 = min(ivec2(ceil(p1)) - 1, t0 + ivec2(15));
    ivec2 maxT = max(ivec2(region * size) - 1, ivec2(0));
    vec4 sum = vec4(0.0);
    float wsum = 0.0;
    for (int y = t0.y; y <= t1.y; ++y)
    {
        float wy = max(min(p1.y, float(y + 1)) - max(p0.y, float(y)), 0.0);
        for (int x = t0.x; x <= t1.x; ++x)
        {
            float w = wy * max(min(p1.x, float(x + 1)) - max(p0.x, float(x)), 0.0);
            sum += w * texelFetch(texture0, clamp(ivec2(x, y), ivec2(0), maxT), 0);
            wsum += w;
        }
    }
    finalColor = (sum / max(wsum, 1e-6)) * fragColor * colDiffuse;
}
)";
        s_shader = LoadShaderFromMemory(nullptr, kFragment);
        s_ok = IsShaderValid(s_shader) && s_shader.id != rlGetShaderIdDefault();
        std::fprintf(stderr, "[display] area scaling filter %s\n", s_ok ? "ready" : "failed to compile - bilinear instead");
    }
    return s_ok ? &s_shader : nullptr;
}

// Session 28: the frame queue was found a whole refresh behind twice running (measured at the
// fence wait before the swap): the next frame is not shown, so the queue empties.
static bool g_presentSkipNext = false;
static int g_presentBehindFrames = 0;
// Session 28: when to check whether the GPU has finished the last presented frame (steady ns; 0 =
// nothing to check), and the latest time a "done" still counts as in time.
static int64_t g_frameDoneProbeAtNs = 0;
static int64_t g_frameDoneProbeByNs = 0;
static uint32_t g_frameDoneLate = 0, g_frameDoneChecks = 0; // for [latency]

// Main thread, from the waits between presents: the check, when it is due. A check that comes too
// late to tell (the thread woke after the refresh) only counts when the frame is still not done.
// PS2X_LATENCY_STATS: when the frame-done fence was first seen signalled, ms after the frame's flip
// (polled at each ~1 ms wake), as a histogram of 0.5 ms bins.
static int64_t g_frameDoneSeenFlipNs = 0;
static uint32_t g_frameDoneSeenBins[48] = {};

// PS2X_LATENCY_STATS: swap -> the post-swap frame fence seen signalled (polled the same way). A copy
// into the compositor's surface signals soon and steadily; a flip, when the display takes the frame.
static int64_t g_swapFenceFromNs = 0;
static uint32_t g_swapFenceBins[48] = {};
// Session 28: that frame's flip, and whether the compositor copies it (shown a refresh after its
// fence) rather than the display flipping to it (shown when its fence signals): the picture's
// latency for the audio/video sync (hostDisplayNoteVideoLatency).
static int64_t g_swapFenceFlipNs = 0;
static bool g_swapFenceComposed = false;
// Session 34: the window is composed and swaps with interval 0 (ApplyHostDisplaySettings): its copy
// is made at once, not at a vblank.
static bool g_windowSwapImmediate = false;

static void noteSwapFenceSignalled(int64_t signalNs)
{
    if (hostSettings().windowMode == HostSettings::WindowMode::Borderless)
        hostDisplayNoteSwapFenceDone(signalNs);
    ++g_swapFenceBins[std::clamp<int64_t>((signalNs - g_swapFenceFromNs) / 500000, 0, 47)];
    // A borderless window not yet known to be flipped or composed tells nothing about the picture.
    const bool undecided = hostSettings().windowMode == HostSettings::WindowMode::Borderless && !hostDisplayWindowFlipsDecided();
    if (g_swapFenceFlipNs != 0 && !undecided)
    {
        int64_t shown = signalNs - g_swapFenceFlipNs;
        int64_t vblank = 0, period = 0;
        if (g_swapFenceComposed && g_windowSwapImmediate && hostDisplayComposedGrid(vblank, period))
        {
            // Session 34: composed, the copy is done when the fence signals (at once with swap
            // interval 0); DWM takes it at its next refresh and shows it one refresh later - on
            // DWM's clock, the lock's (a multi-monitor desktop's panel can run on another).
            // Session 35: unlocked (the PS2's frame rate), DWM's own clock - it fell through to
            // "+ one refresh" below, half a refresh short on average.
            int64_t sinceVblank = (signalNs - vblank) % period;
            if (sinceVblank < 0)
                sinceVblank += period;
            shown += (period - sinceVblank) + period;
        }
        else if (g_swapFenceComposed && hostCompositorVblank(vblank, period))
            shown += period; // the copy was made at a vblank: shown one refresh later
        else if (!g_swapFenceComposed && hostRealVblank(vblank, period) && period > 0)
        {
            // Flipped: shown from the display's vblank just before the fence was seen (a poll sees
            // it up to ~1 ms late).
            int64_t phase = (signalNs - vblank) % period;
            if (phase < 0)
                phase += period;
            if (phase < 3000000)
                shown -= phase;
        }
        hostDisplayNoteVideoLatency(shown);
    }
    g_swapFenceFromNs = 0;
}

// PS2X_SWAPFENCE_PROBE=0 (test, session 34): never ask the driver about the post-swap fence between
// presents. With NVIDIA's threaded driver every such query waits for the driver's own thread - which,
// with swap interval 1 in a window, sits in the copy held for the monitor's vblank.
static bool swapFenceProbeOn()
{
    static const bool s_on = []()
    {
        const char *value = std::getenv("PS2X_SWAPFENCE_PROBE");
        return !(value != nullptr && *value == '0');
    }();
    return s_on;
}

static void frameDoneProbe()
{
    if (swapFenceProbeOn() && g_swapFenceFromNs != 0 && GSGpuBackendFrameFenceSignaled())
        noteSwapFenceSignalled(latency::nowNs());
    if (g_frameDoneSeenFlipNs != 0 && GSGpuBackendFrameDoneState() == 1)
    {
        const int64_t sinceFlip = latency::nowNs() - g_frameDoneSeenFlipNs;
        hostDisplayNoteFrameDoneSeen(sinceFlip);
        ++g_frameDoneSeenBins[std::clamp<int64_t>(sinceFlip / 500000, 0, 47)];
        g_frameDoneSeenFlipNs = 0;
    }
    if (g_frameDoneProbeAtNs == 0)
        return;
    const int64_t now = latency::nowNs();
    if (now < g_frameDoneProbeAtNs)
        return;
    const int state = GSGpuBackendFrameDoneState();
    const bool inTime = state == 1 && now <= g_frameDoneProbeByNs;
    if (state == 0 || inTime)
    {
        hostDisplayNoteFrameDone(inTime);
        ++g_frameDoneChecks;
        g_frameDoneLate += inTime ? 0u : 1u;
    }
    g_frameDoneProbeAtNs = 0;
}

// How long the waits may sleep before the check is due (at most `maxNs`).
static int64_t frameDoneProbeWaitNs(int64_t maxNs)
{
    if (g_frameDoneProbeAtNs == 0)
        return maxNs;
    return std::clamp<int64_t>(g_frameDoneProbeAtNs - latency::nowNs(), 0, maxNs);
}

// When the last swap (and, with vsync, its glFinish) returned - PS2X_PRESENT_TRACE's reference.
static std::chrono::steady_clock::time_point g_hostLastSwap = std::chrono::steady_clock::now();

// Host display settings, once per host frame on the main thread (session 18; ps2_host_settings.h).
static void ApplyHostDisplaySettings()
{
    HostSettings &hs = hostSettings();
    using Mode = HostSettings::WindowMode;
    static Mode s_applied = Mode::Windowed;

    // Alt+Enter: fullscreen (borderless, or exclusive if that is the chosen fullscreen) <-> window.
    static Mode s_lastFullscreen = Mode::Borderless;
    if ((IsKeyDown(KEY_LEFT_ALT) || IsKeyDown(KEY_RIGHT_ALT)) && IsKeyPressed(KEY_ENTER))
    {
        hs.windowMode = hs.windowMode == Mode::Windowed ? s_lastFullscreen : Mode::Windowed;
        hostSettingsSave();
    }
    {
        // PS2X_TEST_WINDOW_MODE_AT=<s>:<mode>,... (tests, session 28): switch the window mode at
        // those times (0 windowed, 1 borderless, 2 exclusive), as the player would in F1 > Video.
        static std::vector<std::pair<double, int>> s_plan = []()
        {
            std::vector<std::pair<double, int>> plan;
            if (const char *value = std::getenv("PS2X_TEST_WINDOW_MODE_AT"))
            {
                std::string text(value);
                size_t start = 0;
                while (start < text.size())
                {
                    const size_t end = std::min(text.find(',', start), text.size());
                    const std::string item = text.substr(start, end - start);
                    const size_t colon = item.find(':');
                    if (colon != std::string::npos)
                        plan.emplace_back(std::atof(item.c_str()), std::clamp(std::atoi(item.c_str() + colon + 1), 0, 2));
                    start = end + 1;
                }
            }
            return plan;
        }();
        while (!s_plan.empty() && GetTime() >= s_plan.front().first)
        {
            hs.windowMode = static_cast<Mode>(s_plan.front().second);
            std::fprintf(stderr, "[display] test: window mode %d at %.1f s\n", s_plan.front().second, GetTime());
            s_plan.erase(s_plan.begin());
        }
    }
    {
        // PS2X_TEST_WINDOW_SIZE_AT=<s>:<w>x<h>,... (tests, session 29): resize the window at those
        // times, as a player dragging its edge would.
        static std::vector<std::pair<double, std::pair<int, int>>> s_plan = []()
        {
            std::vector<std::pair<double, std::pair<int, int>>> plan;
            if (const char *value = std::getenv("PS2X_TEST_WINDOW_SIZE_AT"))
            {
                std::string text(value);
                size_t start = 0;
                while (start < text.size())
                {
                    const size_t end = std::min(text.find(',', start), text.size());
                    const std::string item = text.substr(start, end - start);
                    int w = 0, h = 0;
                    double when = 0.0;
                    if (std::sscanf(item.c_str(), "%lf:%dx%d", &when, &w, &h) == 3)
                        plan.push_back({when, {w, h}});
                    start = end + 1;
                }
            }
            return plan;
        }();
        while (!s_plan.empty() && GetTime() >= s_plan.front().first)
        {
            // A resize from code sets raylib's viewport at once (WM_SIZE is sent synchronously):
            // the GPU backend must re-read it before it next restores its cached one, as after the
            // mode switches below.
            SetWindowSize(s_plan.front().second.first, s_plan.front().second.second);
            GSGpuBackendInvalidateHostViewport();
            std::fprintf(stderr, "[display] test: window size %dx%d at %.1f s\n", s_plan.front().second.first,
                         s_plan.front().second.second, GetTime());
            s_plan.erase(s_plan.begin());
        }
    }
    if (hs.windowMode != Mode::Windowed)
        s_lastFullscreen = hs.windowMode;

    if (hs.windowMode != s_applied)
    {
        // Leave the current mode, remembering the windowed size, then enter the new one.
        if (s_applied == Mode::Windowed)
        {
            hs.windowWidth = GetScreenWidth();
            hs.windowHeight = GetScreenHeight();
        }
        if (s_applied == Mode::Exclusive && IsWindowFullscreen())
            ToggleFullscreen();
        if (s_applied == Mode::Borderless && IsWindowState(FLAG_BORDERLESS_WINDOWED_MODE))
            ToggleBorderlessWindowed();
        const int monitor = GetCurrentMonitor();
        switch (hs.windowMode)
        {
        case Mode::Windowed:
            if (hs.windowWidth >= 320 && hs.windowHeight >= 240)
                SetWindowSize(hs.windowWidth, hs.windowHeight);
            break;
        case Mode::Borderless:
            ToggleBorderlessWindowed();
            // Session 28: raylib's borderless mode also makes the window always-on-top
            // (GLFW_FLOATING), so it stayed over everything after an Alt+Tab. A borderless window
            // is a window: other programs come in front of it.
            if (IsWindowState(FLAG_WINDOW_TOPMOST))
                ClearWindowState(FLAG_WINDOW_TOPMOST);
            break;
        case Mode::Exclusive:
            // raylib's exclusive mode takes the window's size as the video mode: make it the
            // monitor's own, so it is the panel's native resolution.
            SetWindowSize(GetMonitorWidth(monitor), GetMonitorHeight(monitor));
            ToggleFullscreen();
            break;
        }
        s_applied = hs.windowMode;
        hostSettingsSave();
        GSGpuBackendInvalidateHostViewport();
    }
    else if (s_applied == Mode::Windowed && !IsWindowMinimized())
    {
        // Keep the last windowed size current, saved when it settles.
        static int s_w = 0, s_h = 0, s_stable = 0;
        const int w = GetScreenWidth(), h = GetScreenHeight();
        if (w != s_w || h != s_h)
        {
            s_w = w;
            s_h = h;
            s_stable = 0;
        }
        else if (++s_stable == 60 && (w != hs.windowWidth || h != hs.windowHeight))
        {
            hs.windowWidth = w;
            hs.windowHeight = h;
            hostSettingsSave();
        }
    }

    // Internal resolution: fixed, or enough GS pixels per window pixel ("match window") - a
    // 448-line picture on a 2160-line panel is 5x. PS2X_GPU_SCALE, if set, wins (measurements).
    static const bool s_envScale = std::getenv("PS2X_GPU_SCALE") != nullptr;
    if (!s_envScale)
    {
        uint32_t scale = static_cast<uint32_t>(std::clamp(hs.internalScale, 0, 8));
        if (scale == 0u)
        {
            // Only once the window's size has held for half a second: a change re-creates every
            // render target, and a window being dragged or settling after creation passes
            // through several sizes.
            static int s_lastHeight = 0, s_heldFrames = 0;
            const int height = std::max(1, GetRenderHeight());
            s_heldFrames = height == s_lastHeight ? s_heldFrames + 1 : 0;
            s_lastHeight = height;
            scale = s_heldFrames >= 30 ? static_cast<uint32_t>(std::clamp((height + 447) / 448, 1, 8))
                                       : GSGpuBackendScale();
        }
        {
            // PS2X_TEST_SCALE_AT=<s>:<scale>,... (tests, session 28): force the internal resolution
            // from those times on - what a window-mode switch does to "match window" (every target
            // re-created, depth restarted), without taking over the screen.
            static const std::vector<std::pair<double, uint32_t>> s_plan = []()
            {
                std::vector<std::pair<double, uint32_t>> plan;
                if (const char *value = std::getenv("PS2X_TEST_SCALE_AT"))
                {
                    std::string text(value);
                    size_t start = 0;
                    while (start < text.size())
                    {
                        const size_t end = std::min(text.find(',', start), text.size());
                        const std::string item = text.substr(start, end - start);
                        const size_t colon = item.find(':');
                        if (colon != std::string::npos)
                            plan.emplace_back(std::atof(item.c_str()), static_cast<uint32_t>(std::clamp(std::atoi(item.c_str() + colon + 1), 1, 8)));
                        start = end + 1;
                    }
                }
                return plan;
            }();
            for (const auto &[when, forced] : s_plan)
                if (GetTime() >= when)
                    scale = forced;
        }
        if (scale != GSGpuBackendScale())
            GSGpuBackendSetScale(scale);
    }

    // VSync (swap interval 1). Never in uncapped measurement runs - it would cap them.
    {
        static const bool s_uncapped = []()
        {
            const char *value = std::getenv("PS2X_UNCAPPED");
            return value != nullptr && *value != 0 && *value != '0';
        }();
        static int s_vsyncApplied = -1;
        // Session 34: a plain window is always composed by DWM, so it cannot tear - swap interval 0
        // there, the loop still paced on the display clock (and its frames placed by the composed
        // timing, hostDisplayComposedHoldNs). With interval 1 the driver held each copy for the
        // window's monitor's own vblank, which need not be DWM's clock (a multi-monitor PC: DWM at
        // 60.006 Hz, the window's panel at 59.999): the copy and the composition slid past each other every
        // ~2 minutes, and any GL query waited behind the held copy. PS2X_COMPOSED_NOVSYNC=0 = old.
        static const bool s_composedNoVsync = []()
        {
            const char *value = std::getenv("PS2X_COMPOSED_NOVSYNC");
            return !(value != nullptr && *value == '0');
        }();
        const bool composedWindow = hs.windowMode == HostSettings::WindowMode::Windowed && !IsWindowFullscreen();
        // Session 35: a borderless window the flip test found COMPOSED (the compositor copies it - it
        // cannot tear either). AMD's OpenGL swap with interval 1 blocked there until the next refresh:
        // 7.3 ms of the main thread's 16.7 every frame on the 120 Hz Ryzen laptop, so a frame with
        // more gems and tracks to draw missed its slot (normal play 3.7% hitches, freestyle 1.4%). Until
        // the test has decided (2 s after every window change) it runs with interval 1, which the test
        // needs. PS2X_BORDERLESS_NOVSYNC=0 = interval 1 always.
        static const bool s_borderlessNoVsync = []()
        {
            const char *value = std::getenv("PS2X_BORDERLESS_NOVSYNC");
            return !(value != nullptr && *value == '0');
        }();
        const bool composedBorderless = s_borderlessNoVsync && hs.windowMode == HostSettings::WindowMode::Borderless &&
                                        !IsWindowState(FLAG_FULLSCREEN_MODE) && hostDisplayWindowFlipsDecided() &&
                                        !hostDisplayWindowFlips();
        const int want = hs.vsync && !s_uncapped && !(s_composedNoVsync && (composedWindow || composedBorderless)) ? 1 : 0;
        if (want != s_vsyncApplied)
        {
            // raylib 5.5's SetWindowState toggles fullscreen whenever the flags passed differ from the
            // window's in FLAG_FULLSCREEN_MODE (the other flags only act when REQUESTED) - so asking
            // for vsync in exclusive fullscreen left fullscreen, and a saved "exclusive" setting came
            // up as a large window on the first frame (session 23). Pass the current bit through.
            if (want)
                SetWindowState(FLAG_VSYNC_HINT | (IsWindowState(FLAG_FULLSCREEN_MODE) ? FLAG_FULLSCREEN_MODE : 0u));
            else
                ClearWindowState(FLAG_VSYNC_HINT);
            s_vsyncApplied = want;
            g_windowSwapImmediate = want == 0 && hs.vsync && !s_uncapped;
            hostDisplaySetSwapImmediate(g_windowSwapImmediate);
            hostDisplayClockReset();
            if (hs.windowMode == HostSettings::WindowMode::Borderless)
                std::fprintf(stderr, "[display] borderless window: swap interval %d%s\n", want,
                             composedBorderless ? " (composed - the compositor syncs it)" : "");
        }
    }

    // Widescreen camera: widen the projection to the displayed aspect.
    const float aspect = hostDisplayAspect(GetScreenWidth(), GetScreenHeight());
    float widescreenFactor = hs.widescreenCamera ? (4.0f / 3.0f) / std::max(aspect, 0.1f) : 1.0f;
    {
        // PS2X_TEST_WS_FACTOR=<from>-<to>:<factor>,... (tests, session 29): force the widescreen
        // factor between those times - the extremes a window passes through while it changes mode.
        static const std::vector<std::pair<std::pair<double, double>, float>> s_plan = []()
        {
            std::vector<std::pair<std::pair<double, double>, float>> plan;
            if (const char *value = std::getenv("PS2X_TEST_WS_FACTOR"))
                for (const char *p = value; *p != 0;)
                {
                    double from = 0.0, to = 0.0;
                    float f = 1.0f;
                    if (std::sscanf(p, "%lf-%lf:%f", &from, &to, &f) == 3)
                        plan.push_back({{from, to}, f});
                    const char *comma = std::strchr(p, ',');
                    p = comma != nullptr ? comma + 1 : p + std::strlen(p);
                }
            return plan;
        }();
        for (const auto &[span, f] : s_plan)
            if (GetTime() >= span.first && GetTime() < span.second)
                widescreenFactor = f;
    }
    hostSetWidescreenFactor(widescreenFactor);

    // What is being played on, for the log and --diagnostics' summary (session 22).
    {
        static const char *kModeNames[] = {"Windowed", "Borderless", "Exclusive"};
        perfreport::setConfig(kModeNames[std::clamp(static_cast<int>(hs.windowMode), 0, 2)], GetRenderWidth(),
                              GetRenderHeight(), GSGpuBackendScale(), hs.vsync);
        static int s_displayFrames = 0;
        if (s_displayFrames++ % 120 == 0)
        {
            const int monitor = GetCurrentMonitor();
            perfreport::setDisplay(GetMonitorWidth(monitor), GetMonitorHeight(monitor), GetMonitorRefreshRate(monitor),
                                   GetMonitorName(monitor));
        }
    }
}

// `drawTex` is what the caller should draw: `tex` after a CPU-side upload, or the GPU backend's own
// presentation texture when it rendered the frame itself (session 16, 4 #149).
// The guest vsync tick whose frame UploadFrame last latched for presentation (main thread; session
// 19, AMPLITUDE_RECOMP.md 4 #173). The paced run loop waits for the tick to move past THIS - not
// past the tick it saw before its post-flip window: when that window ran long and the tick advanced
// inside it, the loop presented the newer frame, then found "a new tick" at once, skipped its wait
// (where the GS work normally runs ahead), presented the same frame again and was late again -
// bursts of repeat+skip that could last many seconds.
static uint64_t g_hostLatchedTick = std::numeric_limits<uint64_t>::max();

static void UploadFrame(Texture2D &tex, PS2Runtime *rt, uint32_t &outWidth, uint32_t &outHeight, Texture2D &drawTex)
{
    drawTex = tex;
    // The GPU rasterizer (PS2X_GS_BACKEND=gpu) executes on this thread, which owns the GL context:
    // run what the GameThread has recorded, and serve any sync it is waiting on, before taking
    // any GS lock below (AMPLITUDE_RECOMP.md 4 #137).
    GSGpuBackendPumpMainThread();
    static uint64_t s_lastPresentationTick = std::numeric_limits<uint64_t>::max();
    static bool s_hasLatchedInitialFrame = false;
    static uint32_t s_lastDisplayFbp = std::numeric_limits<uint32_t>::max();
    static uint32_t s_lastSourceFbp = std::numeric_limits<uint32_t>::max();
    static bool s_lastPreferred = false;
    static uint32_t s_lastWidth = 0u;
    static uint32_t s_lastHeight = 0u;
    static bool s_hasUploadedFrame = false;
    static std::vector<uint8_t> s_scratch;
    static std::vector<uint8_t> s_uploadBuffer(DEFAULT_FB_SIZE, 0u);

    const uint64_t currentTick = rt->eeScheduler().currentVSyncTick();
    // PS2X_PRESENT_STATS=1 (diag, session 16): per ~2 s, how the host loop's presents line up with
    // the guest's vsyncs - a repeat (same tick shown twice) or a skip (a tick never shown) is a
    // visible judder even when both sides run at a steady 60.
    {
        static const bool s_presentStats = []()
        {
            const char *value = std::getenv("PS2X_PRESENT_STATS");
            return value != nullptr && *value != 0 && *value != '0';
        }();
        if (s_presentStats)
        {
            static auto s_window = std::chrono::steady_clock::now();
            static uint64_t s_prevTick = currentTick;
            static uint32_t s_presents = 0, s_new = 0, s_repeat = 0, s_skip = 0, s_skipped = 0;
            ++s_presents;
            if (currentTick == s_prevTick)
                ++s_repeat;
            else if (currentTick == s_prevTick + 1u)
                ++s_new;
            else
            {
                ++s_skip;
                s_skipped += static_cast<uint32_t>(currentTick - s_prevTick - 1u);
            }
            s_prevTick = currentTick;
            const auto t = std::chrono::steady_clock::now();
            if (t - s_window >= std::chrono::seconds(2))
            {
                latency::deferPrint("[present] %u presents: new=%u repeat=%u skip=%u (%u ticks never shown) | display lock=%s period=%.4fms\n",
                             s_presents, s_new, s_repeat, s_skip, s_skipped, hostDisplayLocked() ? "on" : "off",
                             static_cast<double>(hostDisplayPeriodNs()) / 1.0e6);
                perfreport::addPresent(std::chrono::duration<double, std::milli>(t - s_window).count(), s_presents,
                                       s_new, s_repeat, s_skip, hostDisplayLocked(),
                                       static_cast<double>(hostDisplayPeriodNs()) / 1.0e6);
                s_window = t;
                s_presents = s_new = s_repeat = s_skip = s_skipped = 0;
            }
        }
    }
    g_hostLatchedTick = currentTick;
    const bool needsLatch = !s_hasLatchedInitialFrame || currentTick != s_lastPresentationTick;
    if (needsLatch)
    {
        rt->gs().latchHostPresentationFrame();
        s_lastPresentationTick = currentTick;
        s_hasLatchedInitialFrame = true;
    }
    // The GPU backend presented the frame into its own texture: draw that, nothing to upload.
    {
        uint32_t gpuTexture = 0u, gpuWidth = 0u, gpuHeight = 0u;
        if (GSGpuBackendPresentedTexture(gpuTexture, gpuWidth, gpuHeight))
        {
            drawTex = Texture2D{gpuTexture, FB_WIDTH, FB_HEIGHT, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
            outWidth = gpuWidth;
            outHeight = gpuHeight;
            s_lastWidth = gpuWidth;
            s_lastHeight = gpuHeight;
            return;
        }
    }
    if (!needsLatch && s_hasUploadedFrame)
    {
        outWidth = (s_lastWidth != 0u) ? s_lastWidth : FB_WIDTH;
        outHeight = (s_lastHeight != 0u) ? s_lastHeight : DEFAULT_DISPLAY_HEIGHT;
        return;
    }

    s_scratch.clear();
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t displayFbp = 0u;
    uint32_t sourceFbp = 0u;
    bool usedPreferredDisplaySource = false;
    if (!rt->gs().copyLatchedHostPresentationFrame(s_scratch,
                                                   width,
                                                   height,
                                                   &displayFbp,
                                                   &sourceFbp,
                                                   &usedPreferredDisplaySource))
    {
        // Nothing latched yet (boot): black, as a console shows it - not a debug magenta (session 20).
        Image blank = GenImageColor(FB_WIDTH, FB_HEIGHT, BLACK);
        UpdateTexture(tex, blank.data);
        UnloadImage(blank);
        outWidth = FB_WIDTH;
        outHeight = DEFAULT_DISPLAY_HEIGHT;
        s_lastWidth = outWidth;
        s_lastHeight = outHeight;
        s_hasUploadedFrame = true;
        return;
    }

    PS2_IF_AGRESSIVE_LOGS({
        static uint32_t s_uploadDebugCount = 0u;
        if (s_uploadDebugCount < 128u ||
            displayFbp != s_lastDisplayFbp ||
            sourceFbp != s_lastSourceFbp ||
            usedPreferredDisplaySource != s_lastPreferred ||
            width != s_lastWidth ||
            height != s_lastHeight)
        {
            std::cout << "[frame:upload] idx=" << s_uploadDebugCount
                      << " tick=" << currentTick
                      << " displayFbp=" << displayFbp
                      << " sourceFbp=" << sourceFbp
                      << " size=" << width << "x" << height
                      << " preferred=" << static_cast<uint32_t>(usedPreferredDisplaySource ? 1u : 0u)
                      << std::endl;
        }
        ++s_uploadDebugCount;
    });
    (void)DumpPresentedFrameIfRequested(rt, s_scratch, width, height, currentTick);
    s_lastDisplayFbp = displayFbp;
    s_lastSourceFbp = sourceFbp;
    s_lastPreferred = usedPreferredDisplaySource;
    s_lastWidth = width;
    s_lastHeight = height;

    std::fill(s_uploadBuffer.begin(), s_uploadBuffer.end(), 0u);
    if (!s_scratch.empty() && width != 0u && height != 0u)
    {
        const uint32_t copyWidth = std::min<uint32_t>(width, FB_WIDTH);
        const uint32_t copyHeight = std::min<uint32_t>(height, FB_HEIGHT);
        const size_t srcRowBytes = static_cast<size_t>(width) * 4u;
        const size_t dstRowBytes = static_cast<size_t>(FB_WIDTH) * 4u;
        const size_t copyRowBytes = static_cast<size_t>(copyWidth) * 4u;
        for (uint32_t y = 0; y < copyHeight; ++y)
        {
            const size_t srcOffset = static_cast<size_t>(y) * srcRowBytes;
            const size_t dstOffset = static_cast<size_t>(y) * dstRowBytes;
            if (srcOffset + copyRowBytes > s_scratch.size() ||
                dstOffset + copyRowBytes > s_uploadBuffer.size())
            {
                break;
            }
            std::memcpy(s_uploadBuffer.data() + dstOffset, s_scratch.data() + srcOffset, copyRowBytes);
        }
    }

    UpdateTexture(tex, s_uploadBuffer.data());
    outWidth = width;
    outHeight = height;
    s_hasUploadedFrame = true;
}

PS2Runtime::PS2Runtime()
{
    // PS2X_MISSING_POLICY=<0..3> selects the MissingFunctionPolicy at startup. The policies already
    // existed but nothing could choose one, so every run used the default (ContinueToTarget), which
    // leaves the bad target in ctx->pc and kills the thread. Policy 3 (SkipCallDebug) returns to the
    // fallthrough instead, which survives a guest that dispatches through a corrupt object - one
    // switch covering every call site, rather than a guard per site (see the notes, 2a).
    if (const char *policyText = std::getenv("PS2X_MISSING_POLICY"))
    {
        const unsigned long value = std::strtoul(policyText, nullptr, 10);
        if (value <= static_cast<unsigned long>(MissingFunctionPolicy::SkipCallDebug))
            setMissingFunctionPolicy(static_cast<MissingFunctionPolicy>(value));
    }

    m_iopHost = std::make_unique<PS2IopHostAdapter>(*this);
    m_iopSubsystem = std::make_unique<ps2x::iop::IopSubsystem>(*m_iopHost);
    m_eeScheduler = std::make_unique<EeScheduler>(*this);
#if defined(PS2X_IOP_ENABLE_PLUGINS) && PS2X_IOP_ENABLE_PLUGINS && \
    !defined(PLATFORM_VITA) && (defined(_WIN32) || defined(__linux__))
    if (const char *applicationDirectory = GetApplicationDirectory();
        applicationDirectory && applicationDirectory[0] != '\0')
    {
        m_iopSubsystem->setPluginSearchPaths({std::filesystem::path(applicationDirectory) / "iop_plugins"});
    }
#endif

    // Assign rather than memset: R5900Context's constructor zeroes itself and
    // then applies the COP0 reset values, which a memset here would discard.
    m_cpuContext = R5900Context{};

    // R0 is always zero in MIPS
    m_cpuContext.r[0] = _mm_set1_epi32(0);
    m_cpuContext.vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
    m_cpuContext.vu0_q = 1.0f;
    m_cpuContext.vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));

    // Stack pointer (SP) and global pointer (GP) will be set by the loaded ELF

    m_loadedModules.clear();
    m_guestHeapBlocks.clear();
    m_guestHeapBase = kGuestHeapDefaultBase;
    m_guestHeapEnd = kGuestHeapDefaultBase;
    m_guestHeapLimit = std::min(kGuestHeapDefaultLimit, PS2_RAM_SIZE);
    m_guestHeapSuggestedBase = kGuestHeapDefaultBase;
    m_guestHeapConfigured = false;
    m_runtimeArenaBlocks.clear();
    m_runtimeArenaLimit = PS2_RUNTIME_ARENA_LIMIT;
    m_runtimeArenaInitialized = false;
    m_runtimeArenaFallbackReported = false;
    m_cop0CountBase = 0u;
    m_asyncCallbackStackFloor = PS2_RUNTIME_CALLBACK_STACK_FLOOR;
    m_asyncCallbackStackTop = PS2_RUNTIME_CALLBACK_STACK_TOP;
}

void PS2Runtime::setDebugUiCallbacks(DebugUiCallback initCallback,
                                     DebugUiCallback drawCallback,
                                     DebugUiCallback shutdownCallback,
                                     void *userData)
{
    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }

    m_debugUiInitCallback = initCallback;
    m_debugUiDrawCallback = drawCallback;
    m_debugUiShutdownCallback = shutdownCallback;
    m_debugUiUserData = userData;
}

PS2Runtime::~PS2Runtime()
{
    try
    {
        requestStop();
        // The GIF thread calls into m_gs, which is destroyed before m_gifArbiter (session 17).
        m_gifArbiter.stopAsync();
        m_iopSubsystem.reset();
        m_iopHost.reset();
#if defined(PLATFORM_VITA)
        m_audioBackend.stopAll();
        m_audioBackend.setAudioReady(false);
#else
        if (IsAudioDeviceReady())
        {
            CloseAudioDevice();
            m_audioBackend.setAudioReady(false);
        }
#endif
        if (m_debugUiInitialized && m_debugUiShutdownCallback)
        {
            m_debugUiShutdownCallback(*this, m_debugUiUserData);
            m_debugUiInitialized = false;
        }

        if (IsWindowReady())
        {
            CloseWindow();
        }

        m_loadedModules.clear();
    }
    catch (const std::exception &e)
    {
        std::cerr << "[~PS2Runtime] cleanup exception: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "[~PS2Runtime] cleanup exception: unknown" << std::endl;
    }
}

void PS2Runtime::setIopPluginSearchPaths(std::vector<std::filesystem::path> paths)
{
    m_iopSubsystem->setPluginSearchPaths(std::move(paths));
}

ps2x::iop::RpcAbi PS2Runtime::selectIopRpcAbi(const ps2x::iop::RpcAbiRequest &request) const
{
    return m_iopSubsystem->selectRpcAbi(request);
}

ps2x::iop::RpcResult PS2Runtime::handleIopRpc(uint8_t *rdram, R5900Context *ctx, ps2x::iop::RpcRequest request)
{
    auto scope = m_iopHost->enterCall(ctx, rdram);
    request.callToken = scope.token();
    return m_iopSubsystem->handleRpc(request);
}

void PS2Runtime::notifyIopSifTransfer(uint8_t *rdram, const ps2x::iop::SifTransfer &transfer)
{
    auto scope = m_iopHost->enterCall(nullptr, rdram);
    m_iopSubsystem->onSifTransfer(transfer);
}

void PS2Runtime::resetIop()
{
    m_iopSubsystem->reset();
}

ps2x::iop::DebugSnapshot PS2Runtime::iopDebugSnapshot() const
{
    return m_iopSubsystem->debugSnapshot();
}

bool PS2Runtime::syncCoreSubsystems()
{
    uint8_t *const rdram = m_memory.getRDRAM();
    uint8_t *const gsVram = m_memory.getGSVRAM();
    if (!rdram || !gsVram)
    {
        return false;
    }

    if (m_boundRdram == rdram && m_boundGSVram == gsVram)
    {
        return true;
    }

    m_gs.init(gsVram, static_cast<uint32_t>(PS2_GS_VRAM_SIZE), &m_memory.gs());
    m_gifArbiter.setProcessPacketFn([this](const uint8_t *data, uint32_t size)
                                    { m_gs.processGIFPacket(data, size); });
    m_memory.setGifArbiter(&m_gifArbiter);
    // With PS2X_VIF1_ASYNC these run on the VIF1 worker (session 16): the D/T stop enables come
    // from FBRST as it was when the job was queued, and the EE's context is not touched.
    m_memory.setFbrstProvider([this]() -> uint32_t
                              {
                                  R5900Context *c = m_eeScheduler ? m_eeScheduler->currentContext() : nullptr;
                                  return (c ? c : &m_cpuContext)->vu0_fbrst; });
    m_memory.setVu1MscalCallback([this](uint32_t startPC, uint32_t top, uint32_t itop)
                                 {
                                     const bool onWorker = m_memory.onVif1Worker();
                                     R5900Context *cpuContext = nullptr;
                                     if (!onWorker)
                                     {
                                         cpuContext = m_eeScheduler ? m_eeScheduler->currentContext() : nullptr;
                                         if (!cpuContext)
                                             cpuContext = &m_cpuContext;
                                     }
                                     const uint32_t fbrst = onWorker ? m_memory.vif1JobFbrst() : cpuContext->vu0_fbrst;
                                     m_vu1.state().dBitEnabled = (fbrst & (1u << 10)) != 0u;
                                     m_vu1.state().tBitEnabled = (fbrst & (1u << 11)) != 0u;
                                     ps2xgfx::g_lastMscalPc = startPC; // TEMP diag
                                     ps2xgfx::g_lastMscalTop = top;
                                     if (ps2xgfx::vuInputCaptureEnabled())
                                     {   // TEMP diag (session 15): VU1 memory BEFORE the program runs
                                         const uint32_t n = std::min<uint32_t>(PS2_VU1_DATA_SIZE, 16384u);
                                         std::memcpy(ps2xgfx::g_vuPreSnapshot, m_memory.getVU1Data(), n);
                                         ps2xgfx::g_vuPreValid = n;
                                     }
                                     ps2xgfx::vu1Dump(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE,
                                                      m_memory.getVU1Data(), PS2_VU1_DATA_SIZE, startPC);
                                     m_vu1.execute(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE,
                                                   m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                                                   m_gs, &m_memory, startPC, top, itop, 65536);
                                     updateVpuStatAfterVu1(cpuContext); });
    m_memory.setVu1MscntCallback([this](uint32_t top, uint32_t itop)
                                 {
                                     const bool onWorker = m_memory.onVif1Worker();
                                     R5900Context *cpuContext = nullptr;
                                     if (!onWorker)
                                     {
                                         cpuContext = m_eeScheduler ? m_eeScheduler->currentContext() : nullptr;
                                         if (!cpuContext)
                                             cpuContext = &m_cpuContext;
                                     }
                                     const uint32_t fbrst = onWorker ? m_memory.vif1JobFbrst() : cpuContext->vu0_fbrst;
                                     m_vu1.state().dBitEnabled = (fbrst & (1u << 10)) != 0u;
                                     m_vu1.state().tBitEnabled = (fbrst & (1u << 11)) != 0u;
                                     m_vu1.resume(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE,
                                                  m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                                                  m_gs, &m_memory, top, itop, 65536);
                                     updateVpuStatAfterVu1(cpuContext); });
    resetIop();
    m_vu0.reset();
    m_vu1.reset();

    m_boundRdram = rdram;
    m_boundGSVram = gsVram;
    return true;
}

bool PS2Runtime::initialize(const char *title)
{
    try
    {
        if (!m_memory.initialize())
        {
            std::cerr << "Failed to initialize PS2 memory" << std::endl;
            return false;
        }

        if (!syncCoreSubsystems())
        {
            std::cerr << "Failed to bind runtime core subsystems" << std::endl;
            return false;
        }
        // VIF1 alongside the EE (session 16, PS2X_VIF1_ASYNC, default on): game runner only - unit
        // tests that bind the subsystems themselves stay synchronous (ps2_memory.cpp).
        ps2EnableVif1Async();
        // The window/present thread - named so ETW and the [thread] log line can find it.
        ThreadNaming::SetCurrentThreadName("MainThread");
#if defined(PS2X_IOP_ENABLE_PLUGINS) && PS2X_IOP_ENABLE_PLUGINS && \
    !defined(PLATFORM_VITA) && (defined(_WIN32) || defined(__linux__))
        std::string pluginError;
        if (!m_iopSubsystem->loadPlugins(&pluginError))
        {
            std::cerr << "Failed to load IOP plugins: " << pluginError << std::endl;
            return false;
        }
#endif
#if defined(PLATFORM_VITA)
        InitWindow(HOST_WINDOW_WIDTH, HOST_WINDOW_HEIGHT, title); // raylib vita does not support audio
#else
        // Host settings (F2 in the window; ps2x_settings.ini) - the window comes back at its last
        // windowed size, and in its fullscreen mode (applied by the run loop once it exists).
        hostSettingsLoad();
        hostSettingsApplyNetwork();
        // Physical pixels throughout (ps2_host_settings.h): per-monitor DPI aware, and NOT raylib's
        // FLAG_WINDOW_HIGHDPI, whose creation-time scale drew the picture too large after a
        // maximise or a move between monitors of different scaling.
        hostEnableDpiAwareness();
        // Session 23: ALWAYS_RUN - raylib otherwise waits in glfwWaitEvents while the window is
        // minimised (alt-tab out of exclusive fullscreen minimises it), and the whole game stops -
        // an online match included.
        SetConfigFlags(FLAG_WINDOW_RESIZABLE | FLAG_WINDOW_ALWAYS_RUN);
        {
            const HostSettings &hs = hostSettings();
            const bool saved = hs.windowWidth >= 320 && hs.windowHeight >= 240;
            InitWindow(saved ? hs.windowWidth : HOST_WINDOW_WIDTH, saved ? hs.windowHeight : HOST_WINDOW_HEIGHT, title);
            SetExitKey(KEY_NULL); // Escape asks first (ps2_host_menu.h), it no longer just closes
            if (!saved)
            {
                // First run: the default size in the monitor's own scale, centred on it.
                const float dpi = hostWindowDpiScale(GetWindowHandle());
                if (dpi > 1.01f)
                {
                    const int w = static_cast<int>(HOST_WINDOW_WIDTH * dpi);
                    const int h = static_cast<int>(HOST_WINDOW_HEIGHT * dpi);
                    const int monitor = GetCurrentMonitor();
                    SetWindowSize(w, h);
                    const Vector2 origin = GetMonitorPosition(monitor);
                    SetWindowPosition(static_cast<int>(origin.x) + std::max(0, (GetMonitorWidth(monitor) - w) / 2),
                                      static_cast<int>(origin.y) + std::max(0, (GetMonitorHeight(monitor) - h) / 2));
                }
            }
        }
        // Session 23: the mixer's own low-latency WASAPI stream first - raylib's device, opened
        // after it, then cannot hold the engine at its 10 ms period.
        ps2AudioMixer().startNative();
        InitAudioDevice();
        m_audioBackend.setAudioReady(IsAudioDeviceReady());
        // A continuous mixer alongside the one-shot backend: see ps2_audio_mixer.h. It owns the
        // low-latency output path the synth will feed; PS2X_AUDIO_TEST=1 proves it without one.
        ps2AudioMixer().start();
#endif
        // PS2X_UNCAPPED=1 (measurement only): pairs with the scheduler's uncapped VBlank ladder,
        // so the window loop cannot become the 60 fps limit instead.
        {
            // Paced by the guest's vsync in the run loop (presentPacedByGuest), so no raylib timer
            // on top - it would be a second clock to beat against. The timer only with
            // PS2X_PRESENT_PACING=timer.
            const char *uncapped = std::getenv("PS2X_UNCAPPED");
            const char *pacing = std::getenv("PS2X_PRESENT_PACING");
            const bool timer = pacing != nullptr && std::strcmp(pacing, "timer") == 0;
            const bool isUncapped = uncapped != nullptr && *uncapped != 0 && *uncapped != '0';
            SetTargetFPS(timer && !isUncapped ? 60 : 0);
        }
        if (m_debugUiInitCallback)
        {
            m_debugUiInitCallback(*this, m_debugUiUserData);
            m_debugUiInitialized = true;
        }

        return true;
    }
    catch (const std::exception &e)
    {
        std::cerr << "Failed to initialize PS2 runtime: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "Failed to initialize PS2 runtime: unknown exception" << std::endl;
    }

    return false;
}

// PS2X_GAME_PRINTF=<hex addr>[,<hex addr>...]: bind a host printf to the game's OWN logging
// function, which retail builds routinely compile out while keeping the varargs ABI shim.
//
// Amplitude's `sub_333B08` is exactly that shape: it spills $a1-$a7 and $f12-$f18 to the stack
// and returns without printing (AMPLITUDE_RECOMP.md 4 #115). Hundreds of call sites still hand it
// fully formed messages - "tried to load %s", "StreamBuffer.cpp - mReadHead = %x mWriteHead = %x
// mEndOfBuffer = %x", "ERROR!!! Thread problem in soft fx" - so replacing the stub turns the
// developers' own instrumentation back on. **A static recompiler can do this; an emulator cannot
// easily.** The corollary matters just as much: while the stub is in place, the silence of such a
// message is NOT evidence that its condition did not occur.
//
// The EE SDK passes the first eight integer arguments in $a0-$a7 ($4-$11) and the first four
// floats in $f12/$f14/$f16/$f18, which is what the stub's own spill sequence shows.
namespace
{
    std::string ps2xGuestPrintfString(const uint8_t *rdram, uint32_t addr)
    {
        const uint32_t physical = addr & 0x01FFFFFFu;
        if (addr == 0u || physical >= PS2_RAM_SIZE)
            return std::string("(null)");
        std::string out;
        for (uint32_t i = physical; i < PS2_RAM_SIZE && out.size() < 1024u; ++i)
        {
            const char c = static_cast<char>(rdram[i]);
            if (c == '\0')
                break;
            out.push_back(c);
        }
        return out;
    }

    void ps2xGuestPrintfHandler(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        const std::string format = ps2xGuestPrintfString(rdram, getRegU32(ctx, 4));
        std::string out;
        out.reserve(format.size() + 64u);

        int intArg = 5;  // $a1
        int fpArg = 12;  // $f12
        char buffer[600];

        for (size_t i = 0; i < format.size(); ++i)
        {
            if (format[i] != '%')
            {
                out.push_back(format[i]);
                continue;
            }
            if (i + 1u < format.size() && format[i + 1u] == '%')
            {
                out.push_back('%');
                ++i;
                continue;
            }
            size_t j = i + 1u;
            while (j < format.size() &&
                   std::strchr("-+ #0123456789.*hlLqjzt", format[j]) != nullptr)
            {
                ++j;
            }
            if (j >= format.size())
            {
                out.push_back('%');
                break;
            }
            // Drop length modifiers: the guest is 32-bit and the values are already widened.
            std::string spec;
            for (size_t k = i; k <= j; ++k)
            {
                const char c = format[k];
                if (c != 'h' && c != 'l' && c != 'L' && c != 'q' && c != 'j' && c != 'z' && c != 't')
                    spec.push_back(c);
            }
            const char conversion = format[j];
            buffer[0] = '\0';

            switch (conversion)
            {
            case 'd':
            case 'i':
            {
                const uint32_t value = (intArg <= 11) ? getRegU32(ctx, intArg) : 0u;
                ++intArg;
                std::snprintf(buffer, sizeof(buffer), spec.c_str(), static_cast<int>(value));
                break;
            }
            case 'u':
            case 'o':
            case 'x':
            case 'X':
            case 'c':
            {
                const uint32_t value = (intArg <= 11) ? getRegU32(ctx, intArg) : 0u;
                ++intArg;
                if (conversion == 'c')
                    std::snprintf(buffer, sizeof(buffer), spec.c_str(), static_cast<int>(value & 0xFFu));
                else
                    std::snprintf(buffer, sizeof(buffer), spec.c_str(), static_cast<unsigned int>(value));
                break;
            }
            case 'p':
            {
                const uint32_t value = (intArg <= 11) ? getRegU32(ctx, intArg) : 0u;
                ++intArg;
                std::snprintf(buffer, sizeof(buffer), "0x%08X", value);
                break;
            }
            case 's':
            {
                const uint32_t value = (intArg <= 11) ? getRegU32(ctx, intArg) : 0u;
                ++intArg;
                const std::string arg = ps2xGuestPrintfString(rdram, value);
                std::snprintf(buffer, sizeof(buffer), spec.c_str(), arg.c_str());
                break;
            }
            case 'f':
            case 'F':
            case 'e':
            case 'E':
            case 'g':
            case 'G':
            {
                float value = 0.0f;
                if (fpArg <= 18)
                {
                    value = ctx->f[fpArg];
                    fpArg += 2;
                }
                std::snprintf(buffer, sizeof(buffer), spec.c_str(), static_cast<double>(value));
                break;
            }
            default:
                std::snprintf(buffer, sizeof(buffer), "%s", spec.c_str());
                break;
            }
            out += buffer;
            i = j;
        }

        std::fputs("[game] ", stderr);
        std::fwrite(out.data(), 1, out.size(), stderr);
        if (out.empty() || out.back() != '\n')
            std::fputc('\n', stderr);
        std::fflush(stderr);

        // The stub it replaces returns immediately and no caller reads $v0.
        ctx->pc = getRegU32(ctx, 31);
    }

    void ps2xInstallGuestPrintf(PS2Runtime &runtime)
    {
        const char *value = std::getenv("PS2X_GAME_PRINTF");
        if (value == nullptr || *value == 0 || *value == '0')
            return;
        for (const char *cursor = value; *cursor;)
        {
            char *stop = nullptr;
            const unsigned long address = std::strtoul(cursor, &stop, 16);
            if (stop == cursor)
                break;
            if (runtime.replaceFunction(static_cast<uint32_t>(address), &ps2xGuestPrintfHandler))
            {
                std::cerr << "[game] printf bound at 0x" << std::hex << address << std::dec
                          << " - the game's own diagnostics are now live" << std::endl;
            }
            while (*stop == ',' || *stop == ' ')
                ++stop;
            cursor = stop;
        }
    }
}

bool PS2Runtime::loadELF(const std::string &elfPath)
{
    // Session 22: "cdrom0:\NAME" boots the executable from the game disc itself (ps2_disc.h) -
    // the release layout, where nothing is extracted and the caller has set the I/O paths. A host
    // path is the developer layout, as before.
    std::vector<uint8_t> image;
    std::string lowerPath = elfPath;
    std::transform(lowerPath.begin(), lowerPath.end(), lowerPath.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const bool fromDisc = ps2disc::current() != nullptr && lowerPath.rfind("cdrom", 0) == 0;
    if (fromDisc)
    {
        if (!ps2disc::current()->readFile(elfPath, image))
        {
            std::cerr << "Failed to read " << elfPath << " from the disc" << std::endl;
            return false;
        }
    }
    else
    {
        configureIoPathsFromElf(elfPath);
        std::ifstream file(elfPath, std::ios::binary);
        if (!file)
        {
            std::cerr << "Failed to open ELF file: " << elfPath << std::endl;
            return false;
        }
        image.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    }

    const std::streamoff fileSize = static_cast<std::streamoff>(image.size());
    if (fileSize < static_cast<std::streamoff>(sizeof(ElfHeader)))
    {
        std::cerr << "ELF file is too small: " << elfPath << std::endl;
        return false;
    }
    // Bounds-checked reads from the image (the checks below keep every range inside it).
    auto readAt = [&](uint64_t offset, void *dst, size_t size) -> bool
    {
        if (offset + size > image.size())
            return false;
        std::memcpy(dst, image.data() + offset, size);
        return true;
    };

    ElfHeader header{};
    if (!readAt(0u, &header, sizeof(header)))
    {
        std::cerr << "Failed to read ELF header from: " << elfPath << std::endl;
        return false;
    }

    if (header.magic != ELF_MAGIC)
    {
        std::cerr << "Invalid ELF magic number" << std::endl;
        return false;
    }

    if (header.elf_class != 1u || header.endianness != 1u)
    {
        std::cerr << "Unsupported ELF format (expected 32-bit little-endian)." << std::endl;
        return false;
    }

    if (header.machine != EM_MIPS || header.type != ET_EXEC)
    {
        std::cerr << "Not a MIPS executable ELF file" << std::endl;
        return false;
    }

    if (header.phnum != 0u && header.phentsize < sizeof(ProgramHeader))
    {
        std::cerr << "Unsupported ELF program-header entry size: " << header.phentsize << std::endl;
        return false;
    }

    const uint64_t programHeaderTableEnd =
        static_cast<uint64_t>(header.phoff) +
        static_cast<uint64_t>(header.phnum) * static_cast<uint64_t>(header.phentsize);
    if (programHeaderTableEnd > static_cast<uint64_t>(fileSize))
    {
        std::cerr << "ELF program-header table is out of range." << std::endl;
        return false;
    }

    m_cpuContext.pc = header.entry;
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);

    uint32_t maxLoadedRdramEnd = kGuestHeapDefaultBase;
    uint32_t minLoadedRdramStart = PS2_RAM_SIZE;
    uint32_t moduleBase = std::numeric_limits<uint32_t>::max();
    uint32_t moduleEnd = 0u;
    bool loadedAnySegment = false;

    for (uint16_t i = 0; i < header.phnum; i++)
    {
        const uint64_t phOffset =
            static_cast<uint64_t>(header.phoff) +
            static_cast<uint64_t>(i) * static_cast<uint64_t>(header.phentsize);
        if (phOffset + sizeof(ProgramHeader) > static_cast<uint64_t>(fileSize))
        {
            std::cerr << "ELF program header " << i << " is out of range." << std::endl;
            return false;
        }

        ProgramHeader ph{};
        if (!readAt(phOffset, &ph, sizeof(ph)))
        {
            std::cerr << "Failed to read ELF program header " << i << std::endl;
            return false;
        }

        if (ph.type != PT_LOAD || ph.memsz == 0u)
        {
            continue;
        }

        if (ph.filesz > ph.memsz)
        {
            std::cerr << "ELF segment " << i << " has filesz > memsz." << std::endl;
            return false;
        }

        const uint64_t segmentFileEnd = static_cast<uint64_t>(ph.offset) + static_cast<uint64_t>(ph.filesz);
        if (segmentFileEnd > static_cast<uint64_t>(fileSize))
        {
            std::cerr << "ELF segment " << i << " exceeds file bounds." << std::endl;
            return false;
        }

        const bool scratch =
            ph.vaddr >= PS2_SCRATCHPAD_BASE &&
            ph.vaddr < (PS2_SCRATCHPAD_BASE + PS2_SCRATCHPAD_SIZE);

        uint32_t physAddr = 0u;
        try
        {
            physAddr = m_memory.translateAddress(ph.vaddr);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Failed to translate ELF segment " << i
                      << " virtual address 0x" << std::hex << ph.vaddr
                      << std::dec << ": " << e.what() << std::endl;
            return false;
        }
        const uint64_t regionSize = scratch ? static_cast<uint64_t>(PS2_SCRATCHPAD_SIZE)
                                            : static_cast<uint64_t>(PS2_RAM_SIZE);
        const uint64_t segmentMemEnd = static_cast<uint64_t>(physAddr) + static_cast<uint64_t>(ph.memsz);
        if (segmentMemEnd > regionSize)
        {
            std::cerr << "ELF segment " << i << " exceeds "
                      << (scratch ? "scratchpad" : "RDRAM")
                      << " bounds (vaddr=0x" << std::hex << ph.vaddr
                      << " memsz=0x" << ph.memsz << std::dec << ")." << std::endl;
            return false;
        }

        uint8_t *destBase = scratch ? m_memory.getScratchpad() : m_memory.getRDRAM();
        if (!destBase)
        {
            std::cerr << "ELF segment " << i << " has no destination memory backing." << std::endl;
            return false;
        }

        uint8_t *dest = destBase + physAddr;
        if (ph.filesz > 0u)
        {
            if (!readAt(ph.offset, dest, ph.filesz))
            {
                std::cerr << "Failed to read ELF segment " << i << " payload." << std::endl;
                return false;
            }
        }

        if (ph.memsz > ph.filesz)
        {
            std::memset(dest + ph.filesz, 0, ph.memsz - ph.filesz);
        }

        RUNTIME_LOG("Loading segment: 0x" << std::hex << ph.vaddr
                                          << " - 0x" << (static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.memsz))
                                          << " (filesz: 0x" << ph.filesz
                                          << ", memsz: 0x" << ph.memsz << ")"
                                          << std::dec << std::endl);

        if (!scratch)
        {
            maxLoadedRdramEnd = std::max(maxLoadedRdramEnd, static_cast<uint32_t>(segmentMemEnd));
            minLoadedRdramStart = std::min(minLoadedRdramStart, physAddr);
        }

        if (ph.flags & 0x1u) // PF_X
        {
            const uint64_t execEnd = static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.filesz);
            if (execEnd <= std::numeric_limits<uint32_t>::max())
            {
                m_memory.registerCodeRegion(ph.vaddr, static_cast<uint32_t>(execEnd));
            }
        }

        loadedAnySegment = true;
        moduleBase = std::min(moduleBase, ph.vaddr);
        const uint64_t segmentVirtualEnd = static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.memsz);
        const uint32_t clampedVirtualEnd =
            (segmentVirtualEnd > std::numeric_limits<uint32_t>::max())
                ? std::numeric_limits<uint32_t>::max()
                : static_cast<uint32_t>(segmentVirtualEnd);
        moduleEnd = std::max(moduleEnd, clampedVirtualEnd);
    }

    if (!loadedAnySegment)
    {
        std::cerr << "ELF contains no loadable PT_LOAD segments." << std::endl;
        return false;
    }

    if (maxLoadedRdramEnd > PS2_RAM_SIZE)
    {
        maxLoadedRdramEnd = PS2_RAM_SIZE;
    }

    const uint32_t paddedEnd = (maxLoadedRdramEnd > (PS2_RAM_SIZE - kGuestHeapSafetyPad))
                                   ? PS2_RAM_SIZE
                                   : (maxLoadedRdramEnd + kGuestHeapSafetyPad);
    const uint32_t suggestedHeapBase = alignGuestHeapValue(paddedEnd, kGuestHeapDefaultAlignment);
    {
        std::lock_guard<std::mutex> lock(m_guestHeapMutex);
        if (!m_guestHeapConfigured)
        {
            const uint32_t hardLimit = std::min(kGuestHeapDefaultLimit, PS2_RAM_SIZE);
            m_guestHeapSuggestedBase = std::min(suggestedHeapBase, hardLimit);
            m_guestHeapBase = m_guestHeapSuggestedBase;
            m_guestHeapEnd = m_guestHeapSuggestedBase;
            m_guestHeapLimit = hardLimit;
        }
        if (!m_runtimeArenaInitialized)
        {
            // Keep the runtime arena below the image if an ELF loads under the usual 0x100000.
            m_runtimeArenaLimit = std::min(PS2_RUNTIME_ARENA_LIMIT, minLoadedRdramStart & ~0xFFFu);
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
        m_asyncCallbackStackFloor = PS2_RUNTIME_CALLBACK_STACK_FLOOR;
        m_asyncCallbackStackTop = PS2_RUNTIME_CALLBACK_STACK_TOP;
    }

    LoadedModule module;
    module.name = elfPath.substr(elfPath.find_last_of("/\\:") + 1);
    if (const size_t version = module.name.find(';'); version != std::string::npos)
        module.name.resize(version); // "SCUS_972.58;1" from the disc
    module.baseAddress = (moduleBase == std::numeric_limits<uint32_t>::max()) ? 0x00100000u : moduleBase;
    module.size = (moduleEnd > module.baseAddress) ? static_cast<size_t>(moduleEnd - module.baseAddress) : 0u;
    module.active = true;

    m_loadedModules.push_back(module);

    const uint32_t elfCrc32 = ps2disc::crc32(image.data(), image.size());
    const bool elfCrc32Valid = true;
    if (!elfCrc32Valid)
    {
        std::cerr << "[ps2xIOP] failed to compute ELF CRC32 for '" << elfPath << "'" << std::endl;
    }
    ps2x::iop::GameIdentity identity;
    identity.elfName = module.name;
    identity.entryPoint = m_cpuContext.pc;
    identity.crc32 = elfCrc32;
    std::string iopError;
    if (!m_iopSubsystem->configure(identity, &iopError))
    {
        std::cerr << "[ps2xIOP] failed to configure profile: " << iopError << std::endl;
        return false;
    }

    ps2_game_overrides::applyMatching(*this,
                                      module.name,
                                      m_cpuContext.pc,
                                      elfCrc32,
                                      elfCrc32Valid);

    ps2xInstallGuestPrintf(*this);

    RUNTIME_LOG("ELF file loaded successfully. Entry point: 0x" << std::hex << m_cpuContext.pc << std::dec);
    return true;
}

const PS2Runtime::IoPaths &PS2Runtime::getIoPaths()
{
    return runtimeIoPaths();
}

void PS2Runtime::setIoPaths(const IoPaths &paths)
{
    IoPaths normalized = paths;
    normalized.elfPath = normalizeAbsolutePath(normalized.elfPath);
    normalized.elfDirectory = normalizeAbsolutePath(normalized.elfDirectory);
    normalized.hostRoot = normalizeAbsolutePath(normalized.hostRoot);
    normalized.cdRoot = normalizeAbsolutePath(normalized.cdRoot);
    normalized.mcRoot = normalizeAbsolutePath(normalized.mcRoot);
    normalized.cdImage = normalizeAbsolutePath(normalized.cdImage);

    if (normalized.elfDirectory.empty() && !normalized.elfPath.empty())
    {
        normalized.elfDirectory = normalized.elfPath.parent_path();
    }

    if (normalized.hostRoot.empty())
    {
        normalized.hostRoot = normalized.elfDirectory;
    }
    if (normalized.cdRoot.empty())
    {
        normalized.cdRoot = normalized.elfDirectory;
    }
    if (normalized.mcRoot.empty())
    {
        normalized.mcRoot = normalized.elfDirectory / "mc0";
    }

    runtimeIoPaths() = normalized;
}

void PS2Runtime::configureIoPathsFromElf(const std::string &elfPath)
{
    IoPaths paths = runtimeIoPaths();
    paths.elfPath = normalizeAbsolutePath(std::filesystem::path(elfPath));
    if (!paths.elfPath.empty())
    {
        paths.elfDirectory = paths.elfPath.parent_path();
    }

    if (!paths.elfDirectory.empty())
    {
        paths.hostRoot = paths.elfDirectory;
        paths.cdRoot = paths.elfDirectory;
        paths.mcRoot = paths.elfDirectory / "mc0";
    }

    // Optional retail disc image. With it, CD searches report the disc's real sector layout.
    if (const char *cdImage = std::getenv("PS2X_CD_IMAGE"); cdImage && *cdImage)
    {
        paths.cdImage = std::filesystem::path(cdImage);
    }

    setIoPaths(paths);
}

namespace
{
    bool generatedFunctionTableSlot(uint32_t address, uint32_t &slot)
    {
        if ((address & 3u) != 0u || g_ps2RecompiledFunctionTableSlotCount == 0u)
        {
            return false;
        }

        if (address < g_ps2RecompiledFunctionTableBase || address >= g_ps2RecompiledFunctionTableEnd)
        {
            return false;
        }

        const uint32_t offset = address - g_ps2RecompiledFunctionTableBase;
        slot = offset >> 2;
        return slot < g_ps2RecompiledFunctionTableSlotCount;
    }
}

bool PS2Runtime::replaceFunction(uint32_t address, RecompiledFunction func)
{
    uint32_t slot = 0u;
    if (!generatedFunctionTableSlot(address, slot))
    {
        std::cerr << "[function-table] cannot replace guest PC 0x" << std::hex << address
                  << ": outside generated dense table [0x" << g_ps2RecompiledFunctionTableBase
                  << ", 0x" << g_ps2RecompiledFunctionTableEnd << ")"
                  << std::dec << std::endl;
        return false;
    }

    g_ps2RecompiledFunctionTable[slot] = func;
    return true;
}

bool PS2Runtime::registerFunction(uint32_t address, RecompiledFunction func)
{
    return replaceFunction(address, func);
}

bool PS2Runtime::hasFunction(uint32_t address) const
{
    uint32_t slot = 0u;
    return generatedFunctionTableSlot(address, slot) && g_ps2RecompiledFunctionTable[slot] != nullptr;
}

const char *describeGuestBranchKind(PS2Runtime::GuestBranchKind kind)
{
    switch (kind)
    {
    case PS2Runtime::GuestBranchKind::DirectJump:
        return "DirectJump";
    case PS2Runtime::GuestBranchKind::DirectCall:
        return "DirectCall";
    case PS2Runtime::GuestBranchKind::IndirectJump:
        return "IndirectJump";
    case PS2Runtime::GuestBranchKind::IndirectCall:
        return "IndirectCall";
    case PS2Runtime::GuestBranchKind::Return:
        return "Return";
    default:
        return "Unknown";
    }
}

PS2Runtime::RecompiledFunction PS2Runtime::lookupFunction(uint32_t address)
{
    pushDispatchPc(address);

    uint32_t slot = 0u;
    if (generatedFunctionTableSlot(address, slot))
    {
        RecompiledFunction fn = g_ps2RecompiledFunctionTable[slot];
        if (fn != nullptr)
        {
            return fn;
        }
    }

    std::cerr << "Error: No exact recompiled function for guest PC 0x" << std::hex << address
              << " tableBase=0x" << g_ps2RecompiledFunctionTableBase
              << " tableEnd=0x" << g_ps2RecompiledFunctionTableEnd
              << " codeRegion=" << (m_memory.isCodeAddress(address) ? "yes" : "no")
              << " trace=" << formatDispatchHistory()
              << std::dec << std::endl;

    static RecompiledFunction missingFunction = [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t badPc = ctx->pc;
        runtime->reportMissingFunction(rdram,
                                       ctx,
                                       badPc,
                                       0u,
                                       PS2Runtime::GuestBranchKind::IndirectJump,
                                       "dispatch");
    };

    return missingFunction;
}

void PS2Runtime::setMissingFunctionPolicy(MissingFunctionPolicy policy)
{
    m_missingFunctionPolicy.store(static_cast<uint32_t>(policy), std::memory_order_release);
}

PS2Runtime::MissingFunctionPolicy PS2Runtime::missingFunctionPolicy() const
{
    return static_cast<MissingFunctionPolicy>(m_missingFunctionPolicy.load(std::memory_order_acquire));
}

void PS2Runtime::resetMissingFunctionReportOnce()
{
    m_missingFunctionReported.store(false, std::memory_order_release);
}

void PS2Runtime::reportMissingFunction(uint8_t *rdram,
                                       R5900Context *ctx,
                                       uint32_t targetPc,
                                       uint32_t sourcePc,
                                       GuestBranchKind kind,
                                       const char *debugName)
{
    const MissingFunctionPolicy policy = missingFunctionPolicy();
    const bool firstReport = !m_missingFunctionReported.exchange(true, std::memory_order_acq_rel);

    // Only the very first missing target of a whole run used to be logged, so one report at the end
    // of a run hid every dispatch failure before it - session 8 had runs whose single report was the
    // crash that killed the frame loop, with nothing said about the minutes of loading before it.
    // Report each *distinct* target once (in full for the first), and carry a running total.
    static std::mutex s_missingTargetMutex;
    static std::set<uint32_t> s_missingTargets;
    static uint64_t s_missingTotal = 0u;
    bool newTarget = false;
    uint64_t missingTotal = 0u;
    {
        std::lock_guard<std::mutex> lock(s_missingTargetMutex);
        missingTotal = ++s_missingTotal;
        if (s_missingTargets.size() < 256u)
            newTarget = s_missingTargets.insert(targetPc).second;
    }

    const uint32_t pc = ctx->pc;
    const uint32_t ra = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[31], 0));
    const uint32_t sp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[29], 0));
    const uint32_t gp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[28], 0));
    const uint32_t a0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[4], 0));
    const uint32_t a1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[5], 0));
    const uint32_t a2 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[6], 0));
    const uint32_t a3 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[7], 0));
    const uint32_t s0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[16], 0));
    const uint32_t s1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[17], 0));
    const uint32_t v0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[2], 0));
    const uint32_t v1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[3], 0));

    auto readGuestU32At = [rdram](uint32_t addr, uint32_t &out) -> bool
    {
        // TODO this !rdram exist only because of test fix those test later
        if (!rdram || addr > PS2_RAM_SIZE - sizeof(uint32_t))
        {
            out = 0u;
            return false;
        }

        std::memcpy(&out, rdram + addr, sizeof(uint32_t));
        return true;
    };

    auto readGuestU32Offset = [&readGuestU32At](uint32_t base, uint32_t offset, uint32_t &out) -> bool
    {
        if (base > PS2_RAM_SIZE - sizeof(uint32_t) || offset > PS2_RAM_SIZE - sizeof(uint32_t) - base)
        {
            out = 0u;
            return false;
        }

        return readGuestU32At(base + offset, out);
    };

    uint32_t a0Word0 = 0u;
    uint32_t a0Word4 = 0u;
    uint32_t a0Word8 = 0u;
    uint32_t a0WordC = 0u;
    const bool a0Readable =
        readGuestU32Offset(a0, 0x00u, a0Word0) &&
        readGuestU32Offset(a0, 0x04u, a0Word4) &&
        readGuestU32Offset(a0, 0x08u, a0Word8) &&
        readGuestU32Offset(a0, 0x0cu, a0WordC);

    uint32_t s0Word0 = 0u;
    uint32_t s0Word4 = 0u;
    uint32_t s0Word8 = 0u;
    uint32_t s0WordC = 0u;
    const bool s0Readable =
        readGuestU32Offset(s0, 0x00u, s0Word0) &&
        readGuestU32Offset(s0, 0x04u, s0Word4) &&
        readGuestU32Offset(s0, 0x08u, s0Word8) &&
        readGuestU32Offset(s0, 0x0cu, s0WordC);

    uint32_t recordWord0 = 0u;
    uint32_t recordWord4 = 0u;
    uint32_t recordWord8 = 0u;
    uint32_t recordWordC = 0u;
    const bool recordReadable =
        s0Readable && s0Word4 != 0u &&
        readGuestU32Offset(s0Word4, 0x00u, recordWord0) &&
        readGuestU32Offset(s0Word4, 0x04u, recordWord4) &&
        readGuestU32Offset(s0Word4, 0x08u, recordWord8) &&
        readGuestU32Offset(s0Word4, 0x0cu, recordWordC);

    uint32_t vtableSlot0 = 0u;
    uint32_t vtableSlot4 = 0u;
    uint32_t vtableSlot8 = 0u;
    uint32_t vtableSlotC = 0u;
    const bool vtableReadable =
        a0Readable && a0Word0 != 0u &&
        readGuestU32Offset(a0Word0, 0x00u, vtableSlot0) &&
        readGuestU32Offset(a0Word0, 0x04u, vtableSlot4) &&
        readGuestU32Offset(a0Word0, 0x08u, vtableSlot8) &&
        readGuestU32Offset(a0Word0, 0x0cu, vtableSlotC);

    if (firstReport)
    {
        std::ostringstream oss;
        oss << "[guest-branch:missing-target] kind=" << describeGuestBranchKind(kind)
            << " op=" << (debugName ? debugName : "<unknown>")
            << " source=0x" << std::hex << sourcePc
            << " target=0x" << targetPc
            << " pc=0x" << pc
            << " ra=0x" << ra
            << " sp=0x" << sp
            << " gp=0x" << gp
            << " a0=0x" << a0
            << " a1=0x" << a1
            << " a2=0x" << a2
            << " a3=0x" << a3
            << " s0=0x" << s0
            << " s1=0x" << s1
            << " v0=0x" << v0
            << " v1=0x" << v1
            << " a0Readable=" << (a0Readable ? "yes" : "no")
            << " a0[0]=0x" << a0Word0
            << " a0[4]=0x" << a0Word4
            << " a0[8]=0x" << a0Word8
            << " a0[c]=0x" << a0WordC
            << " s0Readable=" << (s0Readable ? "yes" : "no")
            << " s0[0]=0x" << s0Word0
            << " s0[4]=0x" << s0Word4
            << " s0[8]=0x" << s0Word8
            << " s0[c]=0x" << s0WordC
            << " recordReadable=" << (recordReadable ? "yes" : "no")
            << " record[0]=0x" << recordWord0
            << " record[4]=0x" << recordWord4
            << " record[8]=0x" << recordWord8
            << " record[c]=0x" << recordWordC
            << " vtableReadable=" << (vtableReadable ? "yes" : "no")
            << " vtbl[0]=0x" << vtableSlot0
            << " vtbl[4]=0x" << vtableSlot4
            << " vtbl[8]=0x" << vtableSlot8
            << " vtbl[c]=0x" << vtableSlotC
            << " codeRegion=" << (m_memory.isCodeAddress(targetPc) ? "yes" : "no")
            << " policy=" << static_cast<uint32_t>(policy);
        if (m_eeScheduler)
        {
            if (const GuestThread *thread = std::as_const(*m_eeScheduler).currentThread())
            {
                oss << " thread=" << std::dec << thread->id << " invocations=[";
                for (const GuestInvocation &invocation : thread->invocations)
                {
                    oss << static_cast<uint32_t>(invocation.kind) << "/tag=0x" << std::hex << invocation.tag << std::dec << " ";
                }
                oss << "]" << std::hex;
            }
        }
        oss << " trace=" << formatDispatchHistory()
            << std::dec;

        // TEMP diag (PS2X_MISSING_DUMP=1): the words around the target and the guest stack, with
        // the ones that look like code addresses marked. Those are the frames that led here.
        static const bool s_dumpGuestState = []()
        {
            const char *value = std::getenv("PS2X_MISSING_DUMP");
            return value != nullptr && *value != '0' && *value != '\0';
        }();
        if (s_dumpGuestState && rdram != nullptr)
        {
            auto isCode = [this](uint32_t value)
            { return m_memory.isCodeAddress(value); };

            oss << std::hex;
            const uint32_t targetBase = targetPc & ~0xFu;
            oss << "\n  target 0x" << targetBase << ":";
            for (uint32_t offset = 0; offset < 0x40u; offset += 4u)
            {
                uint32_t word = 0u;
                if (!readGuestU32At(targetBase + offset, word))
                    break;
                oss << " " << word;
            }

            oss << "\n  stack 0x" << sp << ":";
            for (uint32_t offset = 0; offset < 0x100u; offset += 4u)
            {
                uint32_t word = 0u;
                if (!readGuestU32At(sp + offset, word))
                    break;
                if (isCode(word))
                    oss << " +0x" << word;
            }

            uint32_t s0Base = s0 & ~0xFu;
            oss << "\n  s0 0x" << s0Base << ":";
            for (uint32_t offset = 0; offset < 0x40u; offset += 4u)
            {
                uint32_t word = 0u;
                if (!readGuestU32At(s0Base + offset, word))
                    break;
                oss << " " << word;
            }
            oss << std::dec;
        }

        static std::mutex s_missingFunctionLogMutex;
        {
            std::lock_guard<std::mutex> lock(s_missingFunctionLogMutex);
            std::cerr << oss.str() << std::endl;
        }
    }
    else if (newTarget)
    {
        // One line per distinct target after the first. The full dump above is long, and what
        // matters for a second target is that it happened at all, and where it came from.
        std::ostringstream oss;
        oss << "[guest-branch:missing-target] #" << std::dec << missingTotal
            << " kind=" << describeGuestBranchKind(kind)
            << " op=" << (debugName ? debugName : "<unknown>")
            << std::hex
            << " source=0x" << sourcePc
            << " target=0x" << targetPc
            << " ra=0x" << ra
            << " a0=0x" << a0
            << " codeRegion=" << (m_memory.isCodeAddress(targetPc) ? "yes" : "no")
            << std::dec;
        static std::mutex s_missingFunctionShortLogMutex;
        {
            std::lock_guard<std::mutex> lock(s_missingFunctionShortLogMutex);
            std::cerr << oss.str() << std::endl;
        }
    }

    if (firstReport && policy == MissingFunctionPolicy::BreakOnce)
    {
#if defined(_MSC_VER)
        __debugbreak();
#endif // TODO others breakpoints
    }

    if (ctx)
    {
        ctx->pc = targetPc;
    }

    if (policy == MissingFunctionPolicy::Stop)
    {
        requestStop();
    }
}

namespace
{
    // PS2X_CALL_PROFILE=<seconds>: every interval, print the most-called guest functions with their
    // callers. Shows what a stuck-but-running loop (e.g. a loading screen) is polling.
    const uint32_t g_callProfileSeconds = []()
    {
        const char *value = std::getenv("PS2X_CALL_PROFILE");
        const long seconds = value ? std::strtol(value, nullptr, 10) : 0;
        return seconds > 0 ? static_cast<uint32_t>(seconds) : 0u;
    }();

    // The dispatcher's env switches, read once at startup: as function-local statics they cost a
    // guard check each on every guest call, ~1% of the EE thread with the rest of the per-call
    // bookkeeping (session 17).
    const uint32_t g_checkpointStress = checkpointStressPeriod();
    const bool g_dispatchTracing = g_callProfileSeconds != 0u || !traceCallTargets().empty();
}

// Session 33: the inline call path (ps2_runtime_inline.h) runs unless a diagnostic needs every call
// to come through dispatchGuestBranchSlow.
extern const bool g_ps2DispatchFastPath =
    !g_dispatchTracing && g_checkpointStress == 0u && !suspendLegacy() && !AGRESSIVE_LOGS;

// PS2X_CALL_PROFILE and PS2X_TRACE_CALLS, for a call about to be dispatched.
static void traceGuestCall(uint8_t *rdram, R5900Context *ctx, uint32_t targetPc, uint32_t sourcePc)
{
    if (g_callProfileSeconds != 0u)
    {
        static std::mutex s_profileMutex;
        static std::unordered_map<uint64_t, uint64_t> s_calls; // (target << 32) | source
        static auto s_windowStart = std::chrono::steady_clock::now();
        std::lock_guard<std::mutex> lock(s_profileMutex);
        ++s_calls[(static_cast<uint64_t>(targetPc) << 32) | sourcePc];
        const auto now = std::chrono::steady_clock::now();
        if (now - s_windowStart >= std::chrono::seconds(g_callProfileSeconds))
        {
            std::vector<std::pair<uint64_t, uint64_t>> sorted(s_calls.begin(), s_calls.end());
            std::sort(sorted.begin(), sorted.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
            std::cerr << "[call-profile] " << g_callProfileSeconds << "s window, " << sorted.size() << " call sites" << std::endl;
            for (size_t i = 0; i < sorted.size() && i < 400u; ++i)
            {
                std::cerr << "[call-profile]   " << std::dec << sorted[i].second
                          << " target=0x" << std::hex << static_cast<uint32_t>(sorted[i].first >> 32)
                          << " from=0x" << static_cast<uint32_t>(sorted[i].first) << std::dec << std::endl;
            }
            s_calls.clear();
            s_windowStart = now;
        }
    }

    const std::vector<TraceCallTarget> &watched = traceCallTargets();
    for (const TraceCallTarget &entry : watched)
    {
        if (entry.address != targetPc)
            continue;
        std::ostringstream oss;
        oss << "[trace] " << (entry.name.empty() ? "?" : entry.name.c_str())
            << " tick=" << traceSongTick(rdram)
            << std::hex
            << " target=0x" << targetPc
            << " from=0x" << sourcePc
            << " a0=0x" << static_cast<uint32_t>(_mm_extract_epi32(ctx->r[4], 0))
            << " a1=0x" << static_cast<uint32_t>(_mm_extract_epi32(ctx->r[5], 0))
            << " a2=0x" << static_cast<uint32_t>(_mm_extract_epi32(ctx->r[6], 0))
            << " a3=0x" << static_cast<uint32_t>(_mm_extract_epi32(ctx->r[7], 0))
            << std::dec;
        static std::mutex s_traceMutex;
        {
            std::lock_guard<std::mutex> lock(s_traceMutex);
            std::cerr << oss.str() << std::endl;
        }
        break;
    }
}

bool PS2Runtime::dispatchGuestBranchSlow(uint8_t *rdram,
                                         R5900Context *ctx,
                                         uint32_t targetPc,
                                         uint32_t sourcePc,
                                         uint32_t fallthroughPc,
                                         GuestBranchKind kind,
                                         const char *debugName)
{
    ctx->pc = targetPc;
    const bool isCall = (kind == GuestBranchKind::DirectCall || kind == GuestBranchKind::IndirectCall);

    if (g_dispatchTracing && isCall)
        traceGuestCall(rdram, ctx, targetPc, sourcePc);

#if AGRESSIVE_LOGS
    // TEMP diagnostic: report the first transfer made with $sp inside the runtime pool region,
    // where no guest stack should ever be.
    {
        const uint32_t sp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[29], 0));
        static std::atomic<bool> s_badSpReported{false};
        if (sp >= PS2_RUNTIME_POOL_BASE && sp < 0x00100000u && !s_badSpReported.exchange(true))
        {
            std::cerr << "[bad-sp] sp=0x" << std::hex << sp
                      << " source=0x" << sourcePc << " target=0x" << targetPc
                      << " ra=0x" << static_cast<uint32_t>(_mm_extract_epi32(ctx->r[31], 0))
                      << " op=" << (debugName ? debugName : "<unknown>")
                      << " trace=" << formatDispatchHistory() << std::dec << std::endl;
        }
    }
#endif

    // Every inter-function transfer is also a deterministic EE safe point.
    // Backward edges inside generated functions use eeCheckpointDue(), while
    // this charge bounds straight-line call chains that have no local loop.
    if (m_eeScheduler && m_eeScheduler->checkpointDue(EeScheduler::kGuestDispatchCycles))
    {
        eeCheckpointFired();
        return false;
    }

    if (g_checkpointStress != 0u)
    {
        static thread_local uint32_t s_stressCounter = 0u;
        if (++s_stressCounter >= g_checkpointStress)
        {
            s_stressCounter = 0u;
            ++g_ps2GuestSuspendSerial;
            g_suspendTotal.fetch_add(1u, std::memory_order_relaxed);
            return false;
        }
    }

    // One table lookup (it was hasFunction, then lookupFunction computing the slot again).
    uint32_t slot = 0u;
    const RecompiledFunction targetFn =
        generatedFunctionTableSlot(targetPc, slot) ? g_ps2RecompiledFunctionTable[slot] : nullptr;

    if (!isCall)
    {
        if (targetFn == nullptr)
        {
            reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);
        }

        ctx->pc = targetPc;
        ++g_ps2GuestSuspendSerial; // an unwind: the scheduler resumes at ctx->pc
        return false;
    }

    if (targetFn == nullptr)
    {
        return dispatchMissingCall(rdram, ctx, targetPc, sourcePc, fallthroughPc, kind, debugName);
    }

    pushDispatchPc(targetPc); // lookupFunction's crash-report history
    const uint32_t entryPc = ctx->pc;
    const uint64_t suspendSerialBefore = g_ps2GuestSuspendSerial;
    targetFn(rdram, ctx, this);

    if (g_ps2GuestSuspendSerial != suspendSerialBefore)
    {
        noteCalleeSuspended(ctx, targetPc, sourcePc, entryPc, fallthroughPc, kind, debugName);
        if (!suspendLegacy())
        {
            return false;
        }
    }

    if (isStopRequested() || ctx->pc == 0u)
    {
        ++g_ps2GuestSuspendSerial;
        return false;
    }

    // A callee that never touched ctx->pc (a stub, or a function that fell off its end) is the
    // only remaining "it returned normally" case, because every real unwind below us has been
    // marked by now.
    if (ctx->pc == entryPc)
    {
        ctx->pc = fallthroughPc;
    }

    if (ctx->pc == fallthroughPc)
    {
        return true;
    }

    ++g_ps2GuestSuspendSerial;
    return false;
}

// A call whose target has no generated function, after its checkpoint was taken.
bool PS2Runtime::dispatchMissingCall(uint8_t *rdram,
                                     R5900Context *ctx,
                                     uint32_t targetPc,
                                     uint32_t sourcePc,
                                     uint32_t fallthroughPc,
                                     GuestBranchKind kind,
                                     const char *debugName)
{
    const bool isCall = (kind == GuestBranchKind::DirectCall || kind == GuestBranchKind::IndirectCall);
    reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);

    const MissingFunctionPolicy policy = missingFunctionPolicy();

    if (policy == MissingFunctionPolicy::SkipCallDebug && isCall)
    {
        ctx->pc = fallthroughPc;
        return true;
    }

    if (policy == MissingFunctionPolicy::ContinueToTarget)
    {
        ctx->pc = targetPc;
        return true;
    }

    ++g_ps2GuestSuspendSerial;
    return false;
}

// A callee suspended at an EE safe point: the counters and the swallow diagnostic (session 9).
void PS2Runtime::noteCalleeSuspended(const R5900Context *ctx,
                                     uint32_t targetPc,
                                     uint32_t sourcePc,
                                     uint32_t entryPc,
                                     uint32_t fallthroughPc,
                                     GuestBranchKind kind,
                                     const char *debugName)
{
    g_suspendPropagated.fetch_add(1u, std::memory_order_relaxed);
    // Something below us hit an EE safe point, so the whole subtree was abandoned and
    // ctx->pc is the address the scheduler must resume at - not a return address and not
    // a "callee finished" signal. Propagate the unwind untouched.
    const uint32_t limit = suspendTraceLimit();
    if (limit != 0u && (ctx->pc == entryPc || ctx->pc == fallthroughPc))
    {
        const uint64_t seen = g_suspendSwallowed.fetch_add(1u, std::memory_order_relaxed);
        if (seen < limit)
        {
            std::cerr << "[suspend-swallow] #" << std::dec << (seen + 1u)
                      << std::hex
                      << " source=0x" << sourcePc
                      << " target=0x" << targetPc
                      << " entry=0x" << entryPc
                      << " fallthrough=0x" << fallthroughPc
                      << " resumePc=0x" << ctx->pc
                      << " (" << (ctx->pc == entryPc ? "entry" : "fallthrough") << " match)"
                      << " op=" << (debugName ? debugName : "<unknown>")
                      << " kind=" << describeGuestBranchKind(kind)
                      << std::dec << std::endl;
        }
    }
    else if (ctx->pc == entryPc || ctx->pc == fallthroughPc)
    {
        g_suspendSwallowed.fetch_add(1u, std::memory_order_relaxed);
    }
    if (limit != 0u)
    {
        reportSuspendStats();
    }
}

void PS2Runtime::SignalException(R5900Context *ctx, PS2Exception exception)
{
    if (exception == EXCEPTION_INTEGER_OVERFLOW)
    {
        HandleIntegerOverflow(ctx);
        return;
    }

    raiseCop0Exception(ctx, static_cast<uint32_t>(exception),
                       exception == EXCEPTION_TLB_REFILL);
}

namespace
{
    // PS2X_VU0_DUMP=<prefix> (session 16): writes <prefix>_<generation>.code (4 KB of VU0 micro
    // memory) the first time a microprogram runs after each code upload, and prints the entry PCs
    // VCALLMS uses - what a native VU0 backend needs to know is static.
    const char *const g_vu0DumpPrefix = std::getenv("PS2X_VU0_DUMP");

    void vu0DumpIfNew(const uint8_t *code, uint64_t generation, uint32_t startPC)
    {
        static uint64_t s_lastGeneration = ~0ull;
        static uint32_t s_entries[64];
        static unsigned s_entryCount = 0;
        static uint64_t s_calls = 0;
        ++s_calls;
        if (generation != s_lastGeneration)
        {
            s_lastGeneration = generation;
            s_entryCount = 0;
            char path[512];
            std::snprintf(path, sizeof(path), "%s_%llu.code", g_vu0DumpPrefix, (unsigned long long)generation);
            if (FILE *f = std::fopen(path, "wb"))
            {
                std::fwrite(code, 1, PS2_VU0_CODE_SIZE, f);
                std::fclose(f);
            }
            std::fprintf(stderr, "[vu0dump] generation %llu -> %s\n", (unsigned long long)generation, path);
        }
        for (unsigned i = 0; i < s_entryCount; ++i)
            if (s_entries[i] == startPC)
                return;
        if (s_entryCount < 64u)
        {
            s_entries[s_entryCount++] = startPC;
            std::fprintf(stderr, "[vu0dump] generation %llu entry 0x%03X (call %llu)\n",
                         (unsigned long long)generation, startPC, (unsigned long long)s_calls);
        }
    }
}

void PS2Runtime::executeVU0Microprogram(uint8_t *rdram, R5900Context *ctx, uint32_t address)
{
    (void)rdram;

    uint8_t *const vu0Code = m_memory.getVU0Code();
    uint8_t *const vu0Data = m_memory.getVU0Data();
    const uint32_t startPC = address & ~0x7u;
    if (g_vu0DumpPrefix != nullptr && vu0Code != nullptr)
        vu0DumpIfNew(vu0Code, m_memory.getVU0CodeGeneration(), startPC);

    if (!vu0Code || !vu0Data || startPC + 8u > PS2_VU0_CODE_SIZE)
    {
        seedVu0IdleSuccess(ctx);
        return;
    }

    // No m_vu0.reset() (session 18): copyVu0ContextToState clears and fills the whole register state
    // and execute() resets the scheduler itself - reset() did both a second time (two ~3 KB clears
    // per VCALLMS, ~70k a second: ~3% of the EE thread). The cycle counter it zeroed is only ever
    // used relative to itself (run's budget).
    copyVu0ContextToState(ctx, m_vu0.state());
    m_vu0.execute(vu0Code, PS2_VU0_CODE_SIZE,
                  vu0Data, PS2_VU0_DATA_SIZE,
                  m_gs, &m_memory,
                  startPC, 0u, ctx->vu0_itop, 4096);
    // What a non-interlocked QMFC2/CFC2 sees until the next interlocking COP2 instruction: the
    // registers from before this subroutine (see R5900Context::vu0_micro_busy).
    std::memcpy(ctx->vu0_vf_at_call, ctx->vu0_vf, sizeof(ctx->vu0_vf_at_call));
    std::memcpy(ctx->vi_at_call, ctx->vi, sizeof(ctx->vi_at_call));
    ctx->vu0_micro_busy = 1u;
    copyVu0StateToContext(m_vu0.state(), ctx);
}

void PS2Runtime::updateVpuStatAfterVu1(R5900Context *cpuContext)
{
    const uint32_t bits = (m_vu1.state().stoppedByD ? 0x0200u : 0u) | (m_vu1.state().stoppedByT ? 0x0400u : 0u);
    if (cpuContext != nullptr)
    {
        cpuContext->vu0_vpu_stat = (cpuContext->vu0_vpu_stat & ~0x0600u) | bits;
        return;
    }
    // On the VIF1 worker the EE's context is off limits. Amplitude's microcode never sets a D or T
    // bit (VuOverlay::kHasStopBits is clear on all of it), so there is nothing to record; say so if
    // that ever changes rather than race the EE for its context.
    static bool s_warned = false;
    if (bits != 0u && !s_warned)
    {
        s_warned = true;
        std::fprintf(stderr, "[vif1async] VU1 stopped on a D/T bit on the worker; VPU-STAT not updated\n");
    }
}

void PS2Runtime::vu0StartMicroProgram(uint8_t *rdram, R5900Context *ctx, uint32_t address)
{
    // VCALLMS and VCALLMSR both route here.
    executeVU0Microprogram(rdram, ctx, address);
}

void PS2Runtime::handleSyscall(uint8_t *rdram, R5900Context *ctx)
{
    handleSyscall(rdram, ctx, 0);
}

void PS2Runtime::handleSyscall(uint8_t *rdram, R5900Context *ctx, uint32_t encodedSyscallId)
{
    if (ctx->in_delay_slot)
    {
        throw std::runtime_error("Attempted to execute a syscall inside a branch delay slot! "
                                 "This breaks the atomic basic block model and is structurally unsupported by the emulator.");
    }

    const uint32_t syscallId = (encodedSyscallId != 0u)
                                   ? encodedSyscallId
                                   : getRegU32(ctx, 3); // $v1 / $3 is the EE kernel syscall number

    if (ps2_syscalls::dispatchNumericSyscall(syscallId, rdram, ctx, this))
    {
        return;
    }

    // God help you
    ps2_syscalls::TODO(rdram, ctx, this, encodedSyscallId);
}

void PS2Runtime::handleBreak(uint8_t *rdram, R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_BREAKPOINT);
}

void PS2Runtime::drainCompletedDmacHandlers(uint8_t *rdram)
{
    for (uint32_t cause : m_memory.consumeCompletedDmacCauses())
    {
        ps2_syscalls::dispatchDmacHandlersForCause(rdram, this, cause);
    }
}

void PS2Runtime::handleTrap(uint8_t *rdram, R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_TRAP);
}

void PS2Runtime::handleTLBR(uint8_t *rdram, R5900Context *ctx)
{
    uint32_t vpn = 0;
    uint32_t pfn = 0;
    uint32_t mask = 0;
    bool valid = false;

    const uint32_t index = ctx->cop0_index & 0x3Fu;
    if (!m_memory.tlbRead(index, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    // Preserve low ASID bits in EntryHi.
    ctx->cop0_entryhi = (ctx->cop0_entryhi & 0x00000FFFu) | (vpn & 0xFFFFF000u);
    ctx->cop0_entrylo0 = (ctx->cop0_entrylo0 & ~0x03FFFFC2u) |
                         ((pfn & 0x000FFFFFu) << 6) |
                         (valid ? 0x2u : 0u);
    ctx->cop0_pagemask = mask & 0x01FFE000u;
}

void PS2Runtime::handleTLBWI(uint8_t *rdram, R5900Context *ctx)
{
    const uint32_t index = ctx->cop0_index & 0x3Fu;
    const uint32_t vpn = ctx->cop0_entryhi & 0xFFFFF000u;
    const uint32_t pfn = (ctx->cop0_entrylo0 >> 6) & 0x000FFFFFu;
    const uint32_t mask = ctx->cop0_pagemask & 0x01FFE000u;
    const bool valid = (ctx->cop0_entrylo0 & 0x2u) != 0u;

    if (!m_memory.tlbWrite(index, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
    }
}

void PS2Runtime::handleTLBWR(uint8_t *rdram, R5900Context *ctx)
{
    const uint32_t entryCount = static_cast<uint32_t>(m_memory.tlbEntryCount());
    if (entryCount == 0)
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    const uint32_t wired = std::min(ctx->cop0_wired, entryCount - 1);
    uint32_t random = ctx->cop0_random % entryCount;
    if (random < wired)
    {
        random = wired;
    }

    const uint32_t vpn = ctx->cop0_entryhi & 0xFFFFF000u;
    const uint32_t pfn = (ctx->cop0_entrylo0 >> 6) & 0x000FFFFFu;
    const uint32_t mask = ctx->cop0_pagemask & 0x01FFE000u;
    const bool valid = (ctx->cop0_entrylo0 & 0x2u) != 0u;

    if (!m_memory.tlbWrite(random, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    // Keep COP0 bookkeeping in sync with the selected slot.
    ctx->cop0_index = (ctx->cop0_index & ~0x3Fu) | (random & 0x3Fu);
    ctx->cop0_random = (random <= wired) ? (entryCount - 1) : (random - 1);
}

void PS2Runtime::handleTLBP(uint8_t *rdram, R5900Context *ctx)
{
    const int32_t index = m_memory.tlbProbe(ctx->cop0_entryhi & 0xFFFFF000u);
    if (index >= 0)
    {
        ctx->cop0_index = (ctx->cop0_index & ~0x8000003Fu) |
                          (static_cast<uint32_t>(index) & 0x3Fu);
    }
    else
    {
        // MIPS sets probe failure bit (P) in Index[31].
        ctx->cop0_index |= 0x80000000u;
    }
}

void PS2Runtime::clearLLBit(R5900Context *ctx)
{
    // LL/SC reservation is tracked separately from COP0 Status.
    ctx->llbit = 0;
    ctx->lladdr = 0;
}

uint32_t PS2Runtime::alignGuestHeapValue(uint32_t value, uint32_t alignment)
{
    if (alignment == 0)
    {
        return value;
    }

    const uint32_t mask = alignment - 1u;
    if (value > (std::numeric_limits<uint32_t>::max() - mask))
    {
        return std::numeric_limits<uint32_t>::max();
    }
    return (value + mask) & ~mask;
}

bool PS2Runtime::isGuestHeapAlignmentValid(uint32_t alignment)
{
    return alignment != 0u && (alignment & (alignment - 1u)) == 0u;
}

uint32_t PS2Runtime::normalizeGuestHeapAlignment(uint32_t alignment)
{
    if (!isGuestHeapAlignmentValid(alignment))
    {
        return kGuestHeapDefaultAlignment;
    }
    return std::max(alignment, kGuestHeapDefaultAlignment);
}

uint32_t PS2Runtime::clampGuestHeapBase(uint32_t guestBase) const
{
    uint32_t normalized = guestBase;
    if (normalized >= PS2_RAM_SIZE)
    {
        normalized &= PS2_RAM_MASK;
    }
    const uint32_t hardLimit = std::min(kGuestHeapDefaultLimit, PS2_RAM_SIZE);
    return std::min(normalized, hardLimit);
}

uint32_t PS2Runtime::clampGuestHeapLimit(uint32_t guestLimit) const
{
    if (guestLimit == 0u)
    {
        return std::min(kGuestHeapDefaultLimit, PS2_RAM_SIZE);
    }
    // Runtime-owned guest memory sits below the ELF image, so an explicit limit may reach the end of RAM.
    return std::min(guestLimit, PS2_RAM_SIZE);
}

void PS2Runtime::resetGuestHeapLocked(uint32_t guestBase, uint32_t guestLimit)
{
    uint32_t base = alignGuestHeapValue(clampGuestHeapBase(guestBase), kGuestHeapDefaultAlignment);
    uint32_t limit = clampGuestHeapLimit(guestLimit);
    if (base == 0u)
    {
        const uint32_t fallbackBase = (m_guestHeapSuggestedBase != 0u) ? m_guestHeapSuggestedBase : kGuestHeapDefaultBase;
        base = alignGuestHeapValue(clampGuestHeapBase(fallbackBase), kGuestHeapDefaultAlignment);
    }

    if (limit <= base)
    {
        base = alignGuestHeapValue(clampGuestHeapBase(m_guestHeapSuggestedBase), kGuestHeapDefaultAlignment);
        limit = clampGuestHeapLimit(0u);
    }

    if (limit <= base)
    {
        base = 0u;
        limit = 0u;
    }

    m_guestHeapBlocks.clear();
    if (limit > base)
    {
        m_guestHeapBlocks.push_back({base, limit - base, true});
    }

    m_guestHeapBase = base;
    m_guestHeapEnd = base;
    m_guestHeapLimit = limit;
    m_guestHeapConfigured = true;
}

void PS2Runtime::ensureGuestHeapInitializedLocked()
{
    if (m_guestHeapConfigured)
    {
        return;
    }

    const uint32_t suggested = (m_guestHeapSuggestedBase == 0u) ? kGuestHeapDefaultBase : m_guestHeapSuggestedBase;
    resetGuestHeapLocked(suggested, clampGuestHeapLimit(0u));
}

void PS2Runtime::ensureRuntimeArenaInitializedLocked()
{
    if (m_runtimeArenaInitialized)
    {
        return;
    }

    m_runtimeArenaBlocks.clear();
    if (m_runtimeArenaLimit > PS2_RUNTIME_ARENA_BASE)
    {
        m_runtimeArenaBlocks.push_back({PS2_RUNTIME_ARENA_BASE, m_runtimeArenaLimit - PS2_RUNTIME_ARENA_BASE, true});
    }
    m_runtimeArenaInitialized = true;
}

void PS2Runtime::noteGuestHeapAllocationLocked(uint32_t guestAddr, uint32_t size)
{
    const uint64_t allocEnd = static_cast<uint64_t>(guestAddr) +
                              static_cast<uint64_t>(alignGuestHeapValue(size, kGuestHeapDefaultAlignment));
    m_guestHeapEnd = std::max(m_guestHeapEnd, static_cast<uint32_t>(std::min<uint64_t>(allocEnd, PS2_RAM_SIZE)));
}

int32_t PS2Runtime::findGuestHeapBlockIndexLocked(const std::vector<GuestHeapBlock> &blocks, uint32_t guestAddr)
{
    const uint32_t normalizedAddr = guestAddr & PS2_RAM_MASK;
    for (size_t i = 0; i < blocks.size(); ++i)
    {
        const GuestHeapBlock &block = blocks[i];
        if (!block.free && block.addr == normalizedAddr)
        {
            return static_cast<int32_t>(i);
        }
    }
    return -1;
}

uint32_t PS2Runtime::allocateGuestBlockLocked(std::vector<GuestHeapBlock> &blocks, uint32_t size, uint32_t alignment)
{
    if (size == 0u)
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    if (size > (std::numeric_limits<uint32_t>::max() - (kGuestHeapDefaultAlignment - 1u)))
    {
        return 0u;
    }

    const uint32_t allocSize = alignGuestHeapValue(size, kGuestHeapDefaultAlignment);
    if (allocSize == 0u)
    {
        return 0u;
    }

    for (size_t i = 0; i < blocks.size(); ++i)
    {
        const GuestHeapBlock block = blocks[i];
        if (!block.free)
        {
            continue;
        }

        const uint64_t blockStart = block.addr;
        const uint64_t blockEnd = blockStart + static_cast<uint64_t>(block.size);
        const uint32_t alignedAddr = alignGuestHeapValue(block.addr, normalizedAlignment);
        if (alignedAddr < block.addr)
        {
            continue;
        }

        const uint64_t alignedStart = alignedAddr;
        if (alignedStart > blockEnd)
        {
            continue;
        }

        const uint64_t allocEnd = alignedStart + static_cast<uint64_t>(allocSize);
        if (allocEnd > blockEnd)
        {
            continue;
        }

        const uint32_t prefixSize = static_cast<uint32_t>(alignedStart - blockStart);
        const uint32_t suffixSize = static_cast<uint32_t>(blockEnd - allocEnd);

        std::vector<GuestHeapBlock> replacement;
        replacement.reserve(3);
        if (prefixSize > 0u)
        {
            replacement.push_back({block.addr, prefixSize, true});
        }
        replacement.push_back({alignedAddr, allocSize, false});
        if (suffixSize > 0u)
        {
            replacement.push_back({static_cast<uint32_t>(allocEnd), suffixSize, true});
        }

        blocks.erase(blocks.begin() + static_cast<std::ptrdiff_t>(i));
        blocks.insert(blocks.begin() + static_cast<std::ptrdiff_t>(i),
                      replacement.begin(),
                      replacement.end());

        return alignedAddr;
    }

    return 0u;
}

void PS2Runtime::coalesceGuestHeapLocked(std::vector<GuestHeapBlock> &blocks)
{
    if (blocks.empty())
    {
        return;
    }

    size_t i = 1;
    while (i < blocks.size())
    {
        GuestHeapBlock &prev = blocks[i - 1];
        GuestHeapBlock &curr = blocks[i];
        const uint64_t prevEnd = static_cast<uint64_t>(prev.addr) + static_cast<uint64_t>(prev.size);
        if (prev.free && curr.free && prevEnd == curr.addr)
        {
            prev.size += curr.size;
            blocks.erase(blocks.begin() + static_cast<std::ptrdiff_t>(i));
            continue;
        }
        ++i;
    }
}

bool PS2Runtime::freeGuestBlockLocked(std::vector<GuestHeapBlock> &blocks, uint32_t guestAddr)
{
    const int32_t index = findGuestHeapBlockIndexLocked(blocks, guestAddr);
    if (index < 0)
    {
        return false;
    }

    blocks[static_cast<size_t>(index)].free = true;
    coalesceGuestHeapLocked(blocks);
    return true;
}

void PS2Runtime::configureGuestHeap(uint32_t guestBase, uint32_t guestLimit)
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    uint32_t normalizedBase = alignGuestHeapValue(clampGuestHeapBase(guestBase), kGuestHeapDefaultAlignment);
    if (normalizedBase == 0u)
    {
        normalizedBase = (m_guestHeapSuggestedBase != 0u) ? m_guestHeapSuggestedBase : kGuestHeapDefaultBase;
    }
    m_guestHeapSuggestedBase = normalizedBase;
    resetGuestHeapLocked(normalizedBase, guestLimit);
}

uint32_t PS2Runtime::guestMalloc(uint32_t size, uint32_t alignment)
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();
    const uint32_t guestAddr = allocateGuestBlockLocked(m_guestHeapBlocks, size, alignment);
    if (guestAddr != 0u)
    {
        noteGuestHeapAllocationLocked(guestAddr, size);
    }
    return guestAddr;
}

uint32_t PS2Runtime::readCop0Count(R5900Context *ctx)
{
    const uint32_t count = m_cop0CountBase + static_cast<uint32_t>(m_eeScheduler->eeCycle());
    if (ctx)
    {
        ctx->cop0_count = count;
    }
    return count;
}

void PS2Runtime::writeCop0Count(R5900Context *ctx, uint32_t value)
{
    m_cop0CountBase = value - static_cast<uint32_t>(m_eeScheduler->eeCycle());
    if (ctx)
    {
        ctx->cop0_count = value;
    }
}

uint32_t PS2Runtime::runtimeGuestMalloc(uint32_t size, uint32_t alignment)
{
    if (size == 0u)
    {
        return 0u;
    }

    {
        std::lock_guard<std::mutex> lock(m_guestHeapMutex);
        ensureRuntimeArenaInitializedLocked();
        const uint32_t guestAddr = allocateGuestBlockLocked(m_runtimeArenaBlocks, size, alignment);
        if (guestAddr != 0u)
        {
            return guestAddr;
        }
        if (!m_runtimeArenaFallbackReported)
        {
            m_runtimeArenaFallbackReported = true;
            std::cerr << "[runtime] runtime arena 0x" << std::hex << PS2_RUNTIME_ARENA_BASE << "-0x" << m_runtimeArenaLimit
                      << " cannot fit 0x" << size << " bytes; using the guest heap, which a game with its own allocator may also be using"
                      << std::dec << std::endl;
        }
    }
    return guestMalloc(size, alignment);
}

uint32_t PS2Runtime::guestCalloc(uint32_t count, uint32_t size, uint32_t alignment)
{
    if (count == 0u || size == 0u)
    {
        return 0u;
    }
    if (count > (std::numeric_limits<uint32_t>::max() / size))
    {
        return 0u;
    }

    const uint32_t totalSize = count * size;
    const uint32_t guestAddr = guestMalloc(totalSize, alignment);
    if (guestAddr != 0u)
    {
        uint8_t *rdram = m_memory.getRDRAM();
        if (rdram)
        {
            uint32_t physAddr = guestAddr & PS2_RAM_MASK;
            if (physAddr + totalSize <= PS2_RAM_SIZE)
                std::memset(rdram + physAddr, 0, totalSize);
        }
    }

    return guestAddr;
}

uint32_t PS2Runtime::guestRealloc(uint32_t guestAddr, uint32_t newSize, uint32_t alignment)
{
    if (guestAddr == 0u)
    {
        return guestMalloc(newSize, alignment);
    }
    if (newSize == 0u)
    {
        guestFree(guestAddr);
        return 0u;
    }

    if (newSize > (std::numeric_limits<uint32_t>::max() - (kGuestHeapDefaultAlignment - 1u)))
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    const uint32_t requestedSize = alignGuestHeapValue(newSize, kGuestHeapDefaultAlignment);

    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();

    const int32_t index = findGuestHeapBlockIndexLocked(m_guestHeapBlocks, guestAddr);
    if (index < 0)
    {
        return 0u;
    }

    const size_t blockIndex = static_cast<size_t>(index);
    const uint32_t oldAddr = m_guestHeapBlocks[blockIndex].addr;
    const uint32_t oldSize = m_guestHeapBlocks[blockIndex].size;

    if (requestedSize <= oldSize)
    {
        if (requestedSize < oldSize)
        {
            const uint32_t tailAddr = oldAddr + requestedSize;
            const uint32_t tailSize = oldSize - requestedSize;
            m_guestHeapBlocks[blockIndex].size = requestedSize;
            m_guestHeapBlocks.insert(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(blockIndex + 1u),
                                     GuestHeapBlock{tailAddr, tailSize, true});
            coalesceGuestHeapLocked(m_guestHeapBlocks);
        }
        return oldAddr;
    }

    if (blockIndex + 1u < m_guestHeapBlocks.size())
    {
        GuestHeapBlock &next = m_guestHeapBlocks[blockIndex + 1u];
        const uint64_t blockEnd = static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].addr) +
                                  static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].size);
        if (next.free && blockEnd == next.addr)
        {
            const uint64_t combined = static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].size) +
                                      static_cast<uint64_t>(next.size);
            if (combined >= requestedSize)
            {
                const uint32_t extraNeeded = requestedSize - m_guestHeapBlocks[blockIndex].size;
                m_guestHeapBlocks[blockIndex].size = requestedSize;
                if (next.size == extraNeeded)
                {
                    m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(blockIndex + 1u));
                }
                else
                {
                    next.addr += extraNeeded;
                    next.size -= extraNeeded;
                }
                m_guestHeapEnd = std::max(m_guestHeapEnd, oldAddr + requestedSize);
                return oldAddr;
            }
        }
    }

    const uint32_t newAddr = allocateGuestBlockLocked(m_guestHeapBlocks, newSize, normalizedAlignment);
    if (newAddr == 0u)
    {
        return 0u;
    }
    noteGuestHeapAllocationLocked(newAddr, newSize);

    uint8_t *rdram = m_memory.getRDRAM();
    if (rdram)
    {
        const uint32_t copyBytes = std::min(oldSize, newSize);
        uint32_t dstPhys = newAddr & PS2_RAM_MASK;
        uint32_t srcPhys = oldAddr & PS2_RAM_MASK;
        if (dstPhys + copyBytes <= PS2_RAM_SIZE && srcPhys + copyBytes <= PS2_RAM_SIZE)
            std::memmove(rdram + dstPhys, rdram + srcPhys, copyBytes);
    }

    freeGuestBlockLocked(m_guestHeapBlocks, oldAddr);
    return newAddr;
}

void PS2Runtime::guestFree(uint32_t guestAddr)
{
    if (guestAddr == 0u)
    {
        return;
    }

    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    if (freeGuestBlockLocked(m_runtimeArenaBlocks, guestAddr))
    {
        return;
    }
    ensureGuestHeapInitializedLocked();
    freeGuestBlockLocked(m_guestHeapBlocks, guestAddr);
}

uint32_t PS2Runtime::guestHeapBase() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapBase : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::guestHeapEnd() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapEnd : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::guestHeapLimit() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapLimit : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::reserveAsyncCallbackStack(uint32_t size, uint32_t alignment)
{
    if (size == 0u)
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    const uint32_t allocSize = alignGuestHeapValue(size, kGuestHeapDefaultAlignment);
    if (allocSize == 0u)
    {
        return 0u;
    }

    std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
    uint32_t top = m_asyncCallbackStackTop;
    if (top > PS2_RAM_SIZE)
    {
        top = PS2_RAM_SIZE;
    }
    top &= ~(kGuestHeapDefaultAlignment - 1u);

    if (top <= allocSize)
    {
        return 0u;
    }

    uint32_t base = top - allocSize;
    base &= ~(normalizedAlignment - 1u);
    if (base < m_asyncCallbackStackFloor || base >= top)
    {
        return 0u;
    }

    m_asyncCallbackStackTop = base;
    return top - 0x10u;
}

uint8_t PS2Runtime::Load8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    m_spinSawSpecialLoad.store(true, std::memory_order_relaxed); // see eeSpinCheckpoint
    try
    {
        return m_memory.read8(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint16_t PS2Runtime::Load16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    m_spinSawSpecialLoad.store(true, std::memory_order_relaxed); // see eeSpinCheckpoint
    try
    {
        return m_memory.read16(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint32_t PS2Runtime::Load32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    m_spinSawSpecialLoad.store(true, std::memory_order_relaxed); // see eeSpinCheckpoint
    try
    {
        return m_memory.read32(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint64_t PS2Runtime::Load64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    m_spinSawSpecialLoad.store(true, std::memory_order_relaxed); // see eeSpinCheckpoint
    try
    {
        return m_memory.read64(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

__m128i PS2Runtime::Load128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    m_spinSawSpecialLoad.store(true, std::memory_order_relaxed); // see eeSpinCheckpoint
    try
    {
        return m_memory.read128(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return _mm_setzero_si128();
    }
}

void PS2Runtime::Store8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint8_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 1u, value, 0u, "WRITE8", ctx);
    try
    {
        m_memory.write8(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint16_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 2u, value, 0u, "WRITE16", ctx);
    try
    {
        m_memory.write16(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}


void PS2Runtime::Store32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint32_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 4u, value, 0u, "WRITE32", ctx);
    try
    {
        m_memory.write32(vaddr, value);
        drainCompletedDmacHandlers(rdram);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint64_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 8u, value, 0u, "WRITE64", ctx);
    try
    {
        m_memory.write64(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, __m128i value)
{
    alignas(16) uint64_t _parts[2];
    _mm_storeu_si128(reinterpret_cast<__m128i *>(_parts), value);
    ps2TraceGuestWrite(rdram, vaddr, 16u, _parts[0], _parts[1], "WRITE128", ctx);
    try
    {
        m_memory.write128(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::kickGifDmaChainFromMMIO(uint8_t *rdram,
                                         R5900Context *ctx,
                                         uint32_t dPcrValue,
                                         uint32_t dStatValue,
                                         uint32_t tadr,
                                         uint32_t chcr)
{
    constexpr uint32_t D_PCR = 0x1000E020u;
    constexpr uint32_t D_STAT = 0x1000E010u;
    constexpr uint32_t GIF_TADR = 0x1000A030u;
    constexpr uint32_t GIF_CHCR = 0x1000A000u;

    ps2TraceGuestWrite(rdram, D_PCR, 4u, dPcrValue, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(D_PCR, dPcrValue);
    ps2TraceGuestWrite(rdram, D_STAT, 4u, dStatValue, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(D_STAT, dStatValue);
    ps2TraceGuestWrite(rdram, GIF_TADR, 4u, tadr, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(GIF_TADR, tadr);
    ps2TraceGuestWrite(rdram, GIF_CHCR, 4u, chcr, 0u, "WRITE32", ctx);
    m_memory.vif1SyncIfPending(); // PATH3 straight into the GS: the VIF1 worker must be idle
    if (m_memory.tryProcessNativeGifImageUploadChain(m_gs, tadr, chcr))
    {
        drainCompletedDmacHandlers(rdram);
        return;
    }
    if (m_memory.tryProcessNativeGifPackedChain(m_gs, tadr, chcr))
    {
        drainCompletedDmacHandlers(rdram);
        return;
    }
    m_memory.writeIORegister(GIF_CHCR, chcr);
    m_memory.processPendingTransfers();
    drainCompletedDmacHandlers(rdram);
}

void PS2Runtime::requestStop()
{
    m_stopRequested.store(true, std::memory_order_relaxed);
    if (m_eeScheduler)
    {
        m_eeScheduler->requestStop();
    }
}

bool PS2Runtime::isStopRequested() const
{
    return m_stopRequested.load(std::memory_order_relaxed);
}

EeScheduler &PS2Runtime::eeScheduler()
{
    return *m_eeScheduler;
}

const EeScheduler &PS2Runtime::eeScheduler() const
{
    return *m_eeScheduler;
}

void PS2Runtime::postEeEvent(EeEvent event)
{
    m_eeScheduler->postEvent(event);
}

// eeCheckpointDue (inline, ps2_runtime_inline.h) found a checkpoint due: a backward edge inside a
// generated function suspends the same way a dispatch does.
bool PS2Runtime::eeCheckpointFired() noexcept
{
    ++g_ps2GuestSuspendSerial;
    g_suspendTotal.fetch_add(1u, std::memory_order_relaxed);
    return true;
}

bool PS2Runtime::eeSpinCheckpoint() noexcept
{
    // The flag covers this pass only (the first pass after entering the loop may also see a load
    // made before it, which just costs one ordinary checkpoint).
    const bool sawSpecialLoad = m_spinSawSpecialLoad.exchange(false, std::memory_order_relaxed);
    if (!sawSpecialLoad && (m_eeScheduler->spinSkipEnabled() || ps2EeTurbo()))
        m_eeScheduler->skipSpinCycles();
    return eeCheckpointDue();
}

[[noreturn]] void PS2Runtime::eeWaitVSyncTicks(uint32_t ticks, uint32_t resumePc)
{
    const uint64_t currentTick = m_eeScheduler->currentVSyncTick();
    const uint64_t waitTicks = std::max<uint64_t>(1u, ticks);
    m_eeScheduler->waitVSync(currentTick + waitTicks - 1u,
                             0,
                             [resumePc](R5900Context &context)
                             {
                                 context.pc = resumePc;
                             });
}

void PS2Runtime::addEeExitHandler(int threadId, uint32_t function, uint32_t argument)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    m_eeExitHandlers[threadId].push_back({function, argument});
}

std::vector<PS2Runtime::EeExitHandlerRegistration> PS2Runtime::takeEeExitHandlers(int threadId)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    auto it = m_eeExitHandlers.find(threadId);
    if (it == m_eeExitHandlers.end())
    {
        return {};
    }
    auto handlers = std::move(it->second);
    m_eeExitHandlers.erase(it);
    return handlers;
}

void PS2Runtime::removeEeExitHandlers(int threadId)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    m_eeExitHandlers.erase(threadId);
}

bool PS2Runtime::findEeSyscallOverride(uint32_t syscallNumber, uint32_t &handler) const
{
    std::lock_guard lock(m_eeKernelStateMutex);
    const auto it = m_eeSyscallOverrides.find(syscallNumber);
    if (it == m_eeSyscallOverrides.end())
    {
        return false;
    }
    handler = it->second;
    return true;
}

void PS2Runtime::setEeSyscallOverride(uint8_t *rdram, uint32_t syscallNumber, uint32_t handler)
{
    constexpr uint32_t kTableBase = 0x80011F80u & 0x1FFFFFFFu;
    constexpr uint32_t kMirrorLimit = 0x00080000u;
    const int64_t offset = static_cast<int64_t>(static_cast<int32_t>(syscallNumber)) * 4;
    const int64_t address = static_cast<int64_t>(kTableBase) + offset;

    std::lock_guard lock(m_eeKernelStateMutex);
    if (handler == 0u)
    {
        m_eeSyscallOverrides.erase(syscallNumber);
    }
    else
    {
        m_eeSyscallOverrides[syscallNumber] = handler;
    }
    if (!rdram || address < 0 || address + 4 > kMirrorLimit)
    {
        return;
    }
    const uint32_t guestAddress = static_cast<uint32_t>(address);
    std::memcpy(rdram + guestAddress, &handler, sizeof(handler));
    if (handler == 0u)
    {
        m_eeSyscallMirrorAddresses.erase(guestAddress);
    }
    else
    {
        m_eeSyscallMirrorAddresses.insert(guestAddress);
    }
}

void PS2Runtime::initializeEeKernelState(uint8_t *rdram)
{
    if (!rdram)
    {
        return;
    }
    constexpr uint32_t kTableGuestBase = 0x80011F80u;
    constexpr uint32_t kTableBase = kTableGuestBase & 0x1FFFFFFFu;
    constexpr uint32_t kMirrorLimit = 0x00080000u;
    constexpr uint32_t kProbeBase = 0x000002F0u;

    std::lock_guard lock(m_eeKernelStateMutex);
    for (const uint32_t address : m_eeSyscallMirrorAddresses)
    {
        const uint32_t zero = 0u;
        std::memcpy(rdram + address, &zero, sizeof(zero));
    }
    m_eeSyscallMirrorAddresses.clear();
    const uint32_t high = kTableGuestBase >> 16;
    const uint32_t low = kTableGuestBase & 0xFFFFu;
    std::memcpy(rdram + kProbeBase, &high, sizeof(high));
    std::memcpy(rdram + kProbeBase + 8u, &low, sizeof(low));
    m_eeSyscallMirrorAddresses.insert(kProbeBase);
    m_eeSyscallMirrorAddresses.insert(kProbeBase + 8u);

    for (const auto &[syscallNumber, handler] : m_eeSyscallOverrides)
    {
        const int64_t offset = static_cast<int64_t>(static_cast<int32_t>(syscallNumber)) * 4;
        const int64_t address = static_cast<int64_t>(kTableBase) + offset;
        if (address < 0 || address + 4 > kMirrorLimit)
        {
            continue;
        }
        const uint32_t guestAddress = static_cast<uint32_t>(address);
        std::memcpy(rdram + guestAddress, &handler, sizeof(handler));
        m_eeSyscallMirrorAddresses.insert(guestAddress);
    }
}

void PS2Runtime::HandleIntegerOverflow(R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_INTEGER_OVERFLOW);
}

// --- TEMP diagnostic helpers (revert via ps2_runtime.cpp.bak2) ---
// Kept at file scope: PS2_IF_AGRESSIVE_LOGS is a single-argument macro, so any
// comma at brace level inside it splits the invocation.
static const char *ps2x_diag_status(unsigned v)
{
    switch (v)
    {
    case 0: return "Running";
    case 1: return "Ready";
    case 2: return "Waiting";
    case 3: return "WaitSusp";
    case 4: return "Suspended";
    case 5: return "Dormant";
    default: return "?";
    }
}
static const char *ps2x_diag_wait(unsigned v)
{
    switch (v)
    {
    case 0: return "None";
    case 1: return "Sleep";
    case 2: return "Semaphore";
    case 3: return "EventFlag";
    case 4: return "VSync";
    case 5: return "External";
    case 6: return "Mpeg";
    default: return "?";
    }
}

void PS2Runtime::run()
{
    m_stopRequested.store(false, std::memory_order_relaxed);
    ps2_stubs::resetSifState();
    resetIop();
    ps2_stubs::resetAudioStubState();
    ps2_stubs::resetMpegStubState();
    initializeEeKernelState(m_memory.getRDRAM());
    capture::setGuestRam(m_memory.getRDRAM()); // session 32: the song being played, for the capture
    m_cpuContext.r[4] = _mm_setzero_si128();
    m_cpuContext.r[5] = _mm_setzero_si128();
    m_cpuContext.r[29] = _mm_set_epi64x(0, static_cast<int64_t>(PS2_RAM_SIZE - 0x10u));
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);
    m_debugRa.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[31], 0)), std::memory_order_relaxed);
    m_debugSp.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[29], 0)), std::memory_order_relaxed);
    m_debugGp.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[28], 0)), std::memory_order_relaxed);

    RUNTIME_LOG("Starting execution at address 0x" << std::hex << m_cpuContext.pc << std::dec);

    // A blank image to use as a framebuffer
    Image blank = GenImageColor(FB_WIDTH, FB_HEIGHT, BLANK);
    Texture2D frameTex = LoadTextureFromImage(blank);
    UnloadImage(blank);

    std::atomic<bool> gameThreadFinished{false};

    std::thread gameThread([&]()
                           {
        ThreadNaming::SetCurrentThreadName("GameThread");
        hostPlaceHotThread("GameThread");
        hostLogThreadStack("GameThread");
        try
        {
            // The R5900 FPU's float mode for all guest code (4 #168); re-applied every VBlank.
            ps2FpuApplyGuestMode();
            if (ps2FpuCensusLevel() > 0)
            {
                // PS2X_FPU_EXC_CENSUS: guest threads all run on this host thread.
                static EeScheduler *s_censusScheduler = nullptr;
                s_censusScheduler = m_eeScheduler.get();
                ps2FpuCensusArmCurrentThread([]() -> uint32_t
                                             {
                    R5900Context *c = s_censusScheduler ? s_censusScheduler->currentContext() : nullptr;
                    return c ? c->pc : 0u; });
            }
            m_eeScheduler->reset(m_memory.getRDRAM(), m_cpuContext);
            m_eeScheduler->run();
            uint32_t pc = m_debugPc.load(std::memory_order_relaxed);
            RUNTIME_LOG("Game thread returned. PC=0x" << std::hex << pc
                      << " RA=0x" << static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[31], 0)) << std::dec << std::endl);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Error during program execution: " << e.what() << std::endl;
        }
        catch (...)
        {
            std::cerr << "Error during program execution: unknown exception" << std::endl;
        }
        gameThreadFinished.store(true, std::memory_order_release); });

    uint64_t tick = 0;
    auto censusNext = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!isStopRequested() && !gameThreadFinished.load(std::memory_order_acquire))
    {
        if (ps2FpuCensusLevel() > 0 && std::chrono::steady_clock::now() >= censusNext)
        {
            censusNext += std::chrono::seconds(10);
            ps2FpuCensusDump("10 s");
        }
        PS2_IF_AGRESSIVE_LOGS({
            tick++;
            if ((tick % 120) == 0)
            {
                uint64_t curDma = m_memory.dmaStartCount();
                uint64_t curGif = m_memory.gifCopyCount();
                uint64_t curGs = m_memory.gsWriteCount();
                uint64_t curVif = m_memory.vifWriteCount();
                const GSRegisters &gs = m_memory.gs();
                const uint32_t dbgPc = m_debugPc.load(std::memory_order_relaxed);
                const uint32_t dbgRa = m_debugRa.load(std::memory_order_relaxed);
                const uint32_t dbgSp = m_debugSp.load(std::memory_order_relaxed);
                const uint32_t dbgGp = m_debugGp.load(std::memory_order_relaxed);
                const auto eeSnapshot = m_eeScheduler->snapshot();

                RUNTIME_LOG("[run:tick] tick=" << tick
                                               << " pc=0x" << std::hex << dbgPc
                                               << " ra=0x" << dbgRa
                                               << " sp=0x" << dbgSp
                                               << " gp=0x" << dbgGp
                                               << " dispfb1=0x" << gs.dispfb1
                                               << " display1=0x" << gs.display1
                                               << std::dec
                                               << " activeThreads=" << eeSnapshot.threads.size()
                                               << " dma=" << curDma
                                               << " gif=" << curGif
                                               << " gsw=" << curGs
                                               << " vif=" << curVif
                                               << std::endl);

                // --- TEMP: EE thread state diagnostic (revert via ps2_runtime.cpp.bak2) ---
                // Distinguishes "spinning in guest code" from "blocked in a wait that
                // never gets signalled". m_cpuContext is NOT the live context - the
                // scheduler keeps per-thread contexts - so read the snapshot instead.
                {
                    for (const auto &th : eeSnapshot.threads)
                    {
                        const unsigned st = static_cast<unsigned>(th.status);
                        const unsigned wr = static_cast<unsigned>(th.waitReason);
                        std::fprintf(stderr,
                                     "[ee] tick=%llu id=%d pc=0x%08X status=%s wait=%s waitId=%d susp=%d wake=%u\n",
                                     (unsigned long long)tick, th.id, th.pc,
                                     ps2x_diag_status(st),
                                     ps2x_diag_wait(wr),
                                     th.waitId, th.suspendCount, th.wakeupCount);
                    }
                    std::fprintf(stderr, "[ee] tick=%llu sema=%zu evf=%zu\n",
                                 (unsigned long long)tick, eeSnapshot.semaphores.size(), eeSnapshot.eventFlags.size());
                    std::fflush(stderr);
                }


            }
        });
        uint32_t presentWidth = FB_WIDTH;
        uint32_t presentHeight = DEFAULT_DISPLAY_HEIGHT;
        // Pace the window by the GUEST's vsync (session 16, 4 #149): wait for the next VBlank tick,
        // then present it - each guest frame shown exactly once. raylib's own 60 fps timer ran on a
        // different clock, and whenever the two phases crossed, the loop saw frames alternately
        // early and late: bursts of repeats and skips in equal numbers (19/20, 26/27 per 2 s). Keep
        // pumping while waiting: a producer may be waiting on this thread's queue to reach the
        // VBlank at all. PS2X_PRESENT_PACING=timer restores the old pacing.
        if (presentPacedByGuest())
        {
            static uint64_t s_lastPresentedTick = std::numeric_limits<uint64_t>::max();
            // PS2X_PRESENT_OLDTICK=1: the pre-#173 rule (the tick seen before the post-flip window).
            static const bool s_oldTickRule = []()
            {
                const char *value = std::getenv("PS2X_PRESENT_OLDTICK");
                return value != nullptr && *value != 0 && *value != '0';
            }();
            const uint64_t shownTick = s_oldTickRule ? s_lastPresentedTick : g_hostLatchedTick;
            const auto waitStart = std::chrono::steady_clock::now();
            catchuptrace::g_cur.loopTop = latency::nowNs();
            while (m_eeScheduler->currentVSyncTick() == shownTick && !isStopRequested() &&
                   std::chrono::steady_clock::now() - waitStart < std::chrono::milliseconds(50))
            {
                const int64_t p0 = catchuptrace::on() ? latency::nowNs() : 0;
                frameDoneProbe();
                GSGpuBackendPumpMainThread();
                const int64_t p1 = catchuptrace::on() ? latency::nowNs() : 0;
                // Session 23: woken at once by the VBlank (hostLoopWake), else every ~1 ms to pump.
                hostLoopWait(frameDoneProbeWaitNs(1000000));
                frameDoneProbe();
                if (catchuptrace::on())
                {
                    catchuptrace::timed(p0, p1, true);
                    catchuptrace::timed(p1, latency::nowNs(), false);
                }
            }
            s_lastPresentedTick = m_eeScheduler->currentVSyncTick();
            // ...and then let the vertical blank run: the game flips (writes DISPFB) in its VBlank
            // handler or just after it, so latching the instant the tick changes raced the flip -
            // sometimes the new front buffer, sometimes the old one. That made the frame shown for
            // a tick vary run to run (dumps stopped repeating) and could show a stale frame.
            // PS2X_PRESENT_DELAY_US (default 2000) - well inside the 16.7 ms frame.
            static const auto s_delay = []()
            {
                const char *value = std::getenv("PS2X_PRESENT_DELAY_US");
                return std::chrono::microseconds(value ? std::strtoul(value, nullptr, 10) : 2000ul);
            }();
            const auto tickSeen = std::chrono::steady_clock::now();
            const auto flipDeadline = tickSeen + s_delay;
            // Session 23: the game flips in its VBlank handler, +0.03 ms (max 1.3 ms) after the
            // VBlank (PS2X_LATENCY_STATS) - so present once DISPFB has been written for this tick
            // (and 0.1 ms more, for the second read circuit's register); the delay is only the
            // timeout for a frame the game does not flip. PS2X_PRESENT_WAIT_FLIP=0 = the fixed delay.
            static const bool s_waitFlip = []()
            {
                const char *value = std::getenv("PS2X_PRESENT_WAIT_FLIP");
                return !(value != nullptr && *value == '0');
            }();
            const uint64_t tickToShow = m_eeScheduler->currentVSyncTick();
            while (std::chrono::steady_clock::now() < flipDeadline && !isStopRequested())
            {
                if (s_waitFlip && latency::lastFlipTick() >= tickToShow)
                {
                    const int64_t settled = latency::lastFlipNs() + 100000;
                    while (latency::nowNs() < settled)
                        std::this_thread::yield();
                    break;
                }
                frameDoneProbe();
                const int64_t p0 = catchuptrace::on() ? latency::nowNs() : 0;
                GSGpuBackendPumpMainThread();
                if (catchuptrace::on())
                    catchuptrace::timed(p0, latency::nowNs(), true);
                hostLoopWait(frameDoneProbeWaitNs(1000000)); // woken by the flip
            }
            latency::stage(0);
            if (catchuptrace::on())
            {
                catchuptrace::g_cur.tick = tickToShow;
                catchuptrace::g_cur.tickSeen = std::chrono::duration_cast<std::chrono::nanoseconds>(tickSeen.time_since_epoch()).count();
                catchuptrace::g_cur.flip = latency::lastFlipTick() >= tickToShow ? latency::lastFlipNs() : 0;
                catchuptrace::g_cur.stage0 = latency::nowNs();
                catchuptrace::g_cur.vblank = latency::vblankTimeNs(tickToShow);
                hostRealVblank(catchuptrace::g_cur.refreshPhase, catchuptrace::g_cur.refreshPeriod);
            }
            // PS2X_PRESENT_TRACE=1 (TEMP diag, session 18): when a present repeats or skips a guest
            // frame, the timings of the last few host frames - which stage slipped.
            static const bool s_presentTrace = []()
            {
                const char *value = std::getenv("PS2X_PRESENT_TRACE");
                return value != nullptr && *value != 0 && *value != '0';
            }();
            if (s_presentTrace)
            {
                struct HostFrame
                {
                    uint64_t tick;
                    double waitMs, delayMs, sinceSwapMs, prevDrawMs;
                };
                static HostFrame s_ring[6]{};
                static uint32_t s_n = 0;
                static uint64_t s_prevTick = 0;
                static auto s_prevDelayEnd = std::chrono::steady_clock::now();
                const auto now = std::chrono::steady_clock::now();
                const uint64_t tickNow = m_eeScheduler->currentVSyncTick();
                HostFrame &f = s_ring[s_n++ % 6u];
                f.tick = tickNow;
                f.waitMs = std::chrono::duration<double, std::milli>(tickSeen - waitStart).count();
                f.delayMs = std::chrono::duration<double, std::milli>(now - tickSeen).count();
                f.sinceSwapMs = std::chrono::duration<double, std::milli>(waitStart - g_hostLastSwap).count();
                f.prevDrawMs = std::chrono::duration<double, std::milli>(g_hostLastSwap - s_prevDelayEnd).count();
                s_prevDelayEnd = now;
                if (s_prevTick != 0u && tickNow != s_prevTick + 1u)
                {
                    std::fprintf(stderr, "[present-trace] tick %llu after %llu:", (unsigned long long)tickNow,
                                 (unsigned long long)s_prevTick);
                    for (uint32_t i = 0; i < 6u && i < s_n; ++i)
                    {
                        const HostFrame &h = s_ring[(s_n - 1u - i) % 6u];
                        std::fprintf(stderr, " [t%llu prevDraw+swap %.2f wait %.2f delay %.2f]", (unsigned long long)h.tick,
                                     h.prevDrawMs, h.waitMs, h.delayMs);
                    }
                    std::fprintf(stderr, "\n");
                }
                s_prevTick = tickNow;
            }
        }
        // PS2X_TEST_HOST_STALL=<ms>,<seconds> (test, session 19): sleep <ms> on the main thread every
        // <seconds> - a controlled hiccup, to measure how many frames one costs and how fast the
        // paced loop recovers (4 #173).
        {
            static int s_stallMs = -1, s_stallPeriod = 0;
            static auto s_nextStall = std::chrono::steady_clock::now();
            if (s_stallMs < 0)
            {
                s_stallMs = 0;
                if (const char *value = std::getenv("PS2X_TEST_HOST_STALL"))
                {
                    s_stallMs = std::atoi(value);
                    const char *comma = std::strchr(value, ',');
                    s_stallPeriod = comma ? std::atoi(comma + 1) : 5;
                    s_nextStall = std::chrono::steady_clock::now() + std::chrono::seconds(20);
                }
            }
            if (s_stallMs > 0 && std::chrono::steady_clock::now() >= s_nextStall)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(s_stallMs));
                s_nextStall = std::chrono::steady_clock::now() + std::chrono::seconds(std::max(1, s_stallPeriod));
            }
        }
        GSGpuBackendGpuTimerBegin();
        Texture2D drawTex = frameTex;
        latency::stage(1);
        UploadFrame(frameTex, this, presentWidth, presentHeight, drawTex);
        latency::stage(2);
        catchuptrace::g_cur.uploaded = latency::nowNs();
        // Session 23: a frame that missed its refresh leaves the next one waiting behind it, and
        // every frame after that - each shown a whole refresh late (~28 ms from the flip instead of
        // ~5), stable, since the frame fence keeps one in the queue. When this frame is ready early
        // (the lead is short) but the previous one is still queued for the refresh it was meant
        // for, twice running, skip showing this one: the queue empties and the next is on time.
        // At most once per 3 s; stuck again within that, the lead goes back to its widest.
        {
            static const bool s_uncappedLoop = []()
            {
                const char *value = std::getenv("PS2X_UNCAPPED");
                return value != nullptr && *value != 0 && *value != '0';
            }();
            static int64_t s_recoveries[5] = {0, 0, 0, 0, 0}; // the last five, newest first
            static int64_t s_giveUpUntil = 0;
            // Session 28: decided at the fence wait before the swap (below), not here: checked right
            // after the upload, the previous frame's fence was often "pending" for well under 1 ms
            // more (exclusive 4K: twice running now and then - a good frame thrown away, the user's
            // Komputer Kontroller stutter), while a queue really a refresh behind keeps it pending
            // ~14 ms after the VBlank. Spinning here to tell them apart cost the main thread ~20%.
            catchuptrace::g_cur.prevFenceSignaled = swapFenceProbeOn() ? GSGpuBackendFrameFenceSignaled() : true;
            if (hostSettings().vsync && !s_uncappedLoop && hostDisplayDirectFlipSettled(latency::nowNs()) &&
                g_presentSkipNext)
            {
                g_presentSkipNext = false;
                const int64_t now = latency::nowNs();
                if (now >= s_giveUpUntil && now - s_recoveries[0] >= 1000000000ll)
                {
                    if (s_recoveries[4] != 0 && now - s_recoveries[4] < 10000000000ll)
                    {
                        // Stuck again and again (a GPU that cannot keep up, say): leave the queue
                        // alone for 10 s, at the widest lead.
                        s_giveUpUntil = now + 10000000000ll;
                        for (int64_t &r : s_recoveries)
                            r = 0;
                        hostDisplayWidenLead();
                        std::fprintf(stderr, "[present] frame queue keeps falling behind - not catching up for 10 s\n");
                    }
                    else
                    {
                        for (int i = 4; i > 0; --i)
                            s_recoveries[i] = s_recoveries[i - 1];
                        s_recoveries[0] = now;
                        std::fprintf(stderr, "[present] frame queue a refresh behind - one frame not shown to catch up\n");
                        captureFrame(true);
                        catchuptrace::commit();
                        catchuptrace::dump("catch-up");
                        continue;
                    }
                }
            }
            else if (!hostSettings().vsync || s_uncappedLoop)
                g_presentSkipNext = false;
        }

        BeginDrawing();
        ClearBackground(BLACK);
        const float srcWidth = static_cast<float>(std::max<uint32_t>(1u, presentWidth));
        const float srcHeight = static_cast<float>(std::max<uint32_t>(1u, presentHeight));
        const float screenWidth = static_cast<float>(GetScreenWidth());
        const float screenHeight = static_cast<float>(GetScreenHeight());
        // The picture is shown at the chosen DISPLAY aspect (4:3 like a TV, 16:9, or the window's),
        // not at its pixel aspect - a 640x448 frame has non-square pixels (session 18). Letterboxed.
        const float displayAspect = hostDisplayAspect(GetScreenWidth(), GetScreenHeight());
        float dstWidth = screenWidth;
        float dstHeight = screenWidth / displayAspect;
        if (dstHeight > screenHeight)
        {
            dstHeight = screenHeight;
            dstWidth = screenHeight * displayAspect;
        }
        const int scaleFilter = std::clamp(hostSettings().scaleFilter, 0, 2);
        const Shader *areaShader = scaleFilter == 2 ? hostAreaScaleShader() : nullptr;
        {
            static unsigned int s_filteredTex = 0u;
            static int s_filteredMode = -1;
            const int mode = (scaleFilter == 2 && areaShader == nullptr) ? 1 : scaleFilter;
            if (drawTex.id != s_filteredTex || mode != s_filteredMode)
            {
                // Area reads exact texels itself (texelFetch); without its shader, bilinear.
                SetTextureFilter(drawTex, mode == 1 ? TEXTURE_FILTER_BILINEAR : TEXTURE_FILTER_POINT);
                s_filteredTex = drawTex.id;
                s_filteredMode = mode;
            }
        }
        const Rectangle srcRect{0.0f, 0.0f, srcWidth, srcHeight};
        const Rectangle dstRect{
            (screenWidth - dstWidth) * 0.5f,
            (screenHeight - dstHeight) * 0.5f,
            dstWidth,
            dstHeight};
        if (areaShader != nullptr)
        {
            // The displayed part of the texture (the GPU's presentation texture is 640x512 x scale,
            // the picture its top-left srcWidth x srcHeight GS pixels): the filter never averages in
            // what lies past it.
            static int s_regionLoc = -2;
            if (s_regionLoc == -2)
                s_regionLoc = GetShaderLocation(*areaShader, "region");
            const float region[2] = {srcWidth / static_cast<float>(std::max(1, drawTex.width)),
                                     srcHeight / static_cast<float>(std::max(1, drawTex.height))};
            SetShaderValue(*areaShader, s_regionLoc, region, SHADER_UNIFORM_VEC2);
            BeginShaderMode(*areaShader);
        }
        DrawTexturePro(drawTex, srcRect, dstRect, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
        if (areaShader != nullptr)
            EndShaderMode();
        ps2KeyboardDrawOverlay(screenWidth, screenHeight);
        if (capture::enabled())
        {
            // Session 32: F9 = "a stutter just now" in the capture; a note says the capture is on.
            // PS2X_CAPTURE_MARK_AT=<s>,... (tests): F9 at those times.
            static std::vector<double> s_markAt = []()
            {
                std::vector<double> times;
                if (const char *value = std::getenv("PS2X_CAPTURE_MARK_AT"))
                    for (const char *p = value; *p != 0;)
                    {
                        times.push_back(std::atof(p));
                        const char *comma = std::strchr(p, ',');
                        p = comma != nullptr ? comma + 1 : p + std::strlen(p);
                    }
                return times;
            }();
            const bool markTest = !s_markAt.empty() && GetTime() >= s_markAt.front();
            if (markTest)
                s_markAt.erase(s_markAt.begin());
            if (IsKeyPressed(KEY_F9) || markTest)
                capture::mark();
            if (const char *note = capture::overlayText())
            {
                const int size = std::max(16, GetRenderHeight() / 45);
                const int width = MeasureText(note, size);
                const int x = static_cast<int>(screenWidth) - width - 24;
                DrawRectangle(x - 10, 8, width + 20, size + 12, Color{0, 0, 0, 180});
                DrawText(note, x, 14, size, Color{255, 200, 90, 255});
            }
        }
        if (ps2disc::Disc *disc = ps2disc::current(); disc != nullptr && disc->waitingForMedia())
        {
            // Session 22: a drive that cannot read (the disc was taken out, or is dirty) - the game
            // waits for it, as a console would, and says so.
            const std::string text = "Please insert the " + std::string(ps2disc::expectedGame().title) +
                                     " disc into drive " + disc->description();
            const float scale = screenHeight / 720.0f;
            const int fontSize = static_cast<int>(28.0f * (scale < 1.0f ? 1.0f : scale));
            const int width = MeasureText(text.c_str(), fontSize);
            const int x = (static_cast<int>(screenWidth) - width) / 2;
            const int y = static_cast<int>(screenHeight * 0.45f);
            DrawRectangle(x - fontSize, y - fontSize / 2, width + 2 * fontSize, fontSize * 2, Color{0, 0, 0, 200});
            DrawText(text.c_str(), x, y, fontSize, Color{255, 230, 120, 255});
        }
        if (m_debugUiInitialized && m_debugUiDrawCallback)
        {
            m_debugUiDrawCallback(*this, m_debugUiUserData);
        }
        // With vsync on: at most one frame queued ahead of the display (GSGpuBackendFenceFrame).
        static const bool s_uncappedRun = []()
        {
            const char *value = std::getenv("PS2X_UNCAPPED");
            return value != nullptr && *value != 0 && *value != '0';
        }();
        const bool pacedSwap = hostSettings().vsync && !s_uncappedRun;
        GSGpuBackendSetFlipThrottle(!s_uncappedRun); // session 33: the game waits for a GPU behind it
        latency::stage(3);
        const int64_t drawnNs = latency::nowNs();
        int64_t heldNs = drawnNs; // after the hold (session 34): the fence wait is measured from here
        bool holding = false;
        if (pacedSwap)
        {
            // Session 34: a composed window's frame (or a 120/240 Hz flip's) is handed over a fixed
            // time after its VBlank (hostDisplayComposedHoldNs), not whenever it happens to be ready.
            const int64_t hold = hostDisplayComposedHoldNs();
            const int64_t vblankNs = latency::vblankTimeNs(g_hostLatchedTick);
            holding = hold > 0;
            // At the PS2's rate on a fixed-refresh display: the display slot this frame goes to
            // (hostDisplayFixedRateSwapNs); otherwise the hold's even time.
            const int64_t swapAt = hold > 0 && vblankNs != 0 ? hostDisplayFixedRateSwapNs(vblankNs + hold) : 0;
            if (hold > 0 && vblankNs != 0 && drawnNs < swapAt && swapAt - drawnNs < 50000000)
            {
                // The hold goes on executing the GS work the game records meanwhile (the next frame's),
                // as the wait for the VBlank does. Sleeping through it left that work for after the
                // next VBlank - each frame's work, and so the hold, grew: on a 120 Hz laptop the hold
                // sat at its cap and 5% of frames were still late (25 + 8 ms frames, ~3 a second).
                // Not in its last 1.5 ms, so the swap is not held up. PS2X_COMPOSED_HOLD_PUMP=0 = off.
                static const bool s_holdPump = []()
                {
                    const char *value = std::getenv("PS2X_COMPOSED_HOLD_PUMP");
                    return !(value != nullptr && *value == '0');
                }();
                const int64_t pumpUntil = swapAt - 1500000;
                if (s_holdPump && latency::nowNs() < pumpUntil)
                {
                    rlDrawRenderBatchActive(); // this frame's picture first (raylib batches until EndDrawing)
                    for (int64_t now = latency::nowNs(); now < pumpUntil; now = latency::nowNs())
                    {
                        GSGpuBackendPumpMainThread();
                        const int64_t left = pumpUntil - latency::nowNs();
                        if (left > 0)
                            hostLoopWait(std::min<int64_t>(left, 1000000));
                    }
                }
                hostSleepUntilNs(swapAt);
                heldNs = latency::nowNs();
                catchuptrace::g_cur.holdNs = heldNs - drawnNs;
            }
            GSGpuBackendWaitFrameFence();
        }
        const int64_t fenceDoneNs = latency::nowNs();
        catchuptrace::g_cur.drawn = drawnNs;
        catchuptrace::g_cur.fenceDone = fenceDoneNs;
        if (g_swapFenceFromNs != 0 && fenceDoneNs - heldNs > 500000)
            noteSwapFenceSignalled(fenceDoneNs); // still pending here: waited for, so to the microsecond
        if (pacedSwap && hostDisplayDirectFlipSettled(fenceDoneNs))
        {
            // The previous frame left the queue more than a third of a frame after this VBlank: it
            // was shown a refresh late. Twice running, the next frame is skipped (see above).
            // Session 28: "late" is relative to the lead. A frame on time left the queue at its own
            // VBlank + lead, a frame ago; one a refresh behind leaves ~lead after THIS VBlank - 6 ms
            // was right for the long lead (~15.7 ms) only, and never fired with a short one.
            const int64_t vblankNs = latency::vblankTimeNs(g_hostLatchedTick);
            const int64_t lateAfterNs = std::clamp<int64_t>(hostDisplayPresentLeadNs() - hostDisplayPeriodNs() / 2, 1000000, 6000000);
            // With the hold (session 34) the swap is already where it is aimed: still waiting there
            // for the previous frame means it is a refresh behind.
            const bool behind = vblankNs != 0 && fenceDoneNs - heldNs > 1000000 && (holding || fenceDoneNs - vblankNs > lateAfterNs);
            if (behind && g_presentBehindFrames == 0)
                hostDisplayNoteMissedRefresh();
            g_presentBehindFrames = behind ? g_presentBehindFrames + 1 : 0;
            if (g_presentBehindFrames >= 2)
            {
                g_presentBehindFrames = 0;
                g_presentSkipNext = true;
            }
        }
        latency::stage(4);
        GSGpuBackendGpuTimerEnd(); // before the swap: the swap's own wait for VBlank is not work
        const int64_t latencySwapBegin = latency::on() ? latency::nowNs() : 0;
        catchuptrace::g_cur.swapBegin = latency::nowNs();
        {
            // PS2X_BACKBUFFER_SHOT=<png>@<seconds> (tests, session 28): this window's own picture,
            // read back from its backbuffer just before the swap - never the desktop. F11 (the
            // player's bug snapshot) takes the same picture, plus a GS dump of the next frames.
            static const char *s_shot = std::getenv("PS2X_BACKBUFFER_SHOT");
            static bool s_shotDone = false;
            static std::string s_snapPng;
            static double s_snapToastUntil = 0.0;
            static std::vector<double> s_snapTestAt = []()
            {
                // Tests: F11 at those times (seconds, comma-separated).
                std::vector<double> times;
                if (const char *value = std::getenv("PS2X_SNAPSHOT_AT"))
                    for (const char *p = value; *p != 0;)
                    {
                        times.push_back(std::atof(p));
                        const char *comma = std::strchr(p, ',');
                        p = comma != nullptr ? comma + 1 : p + std::strlen(p);
                    }
                return times;
            }();
            const bool snapTest = !s_snapTestAt.empty() && GetTime() >= s_snapTestAt.front();
            if (snapTest)
                s_snapTestAt.erase(s_snapTestAt.begin());
            if ((IsKeyPressed(KEY_F11) || snapTest) && s_snapPng.empty())
            {
                std::error_code ec;
                const std::string userData = ps2disc::userDataDirectory();
                const std::filesystem::path dir = std::filesystem::path(std::u8string(userData.begin(), userData.end())) / "snapshots";
                std::filesystem::create_directories(dir, ec);
                char stamp[32];
                const std::time_t now = std::time(nullptr);
                std::tm tm{};
                localtime_s(&tm, &now);
                std::strftime(stamp, sizeof(stamp), "snap-%Y%m%d-%H%M%S", &tm);
                const std::u8string base8 = (dir / stamp).u8string();
                const std::string base(base8.begin(), base8.end());
                s_snapPng = base + ".png";
                const bool armed = ps2xgfx::gifSnapshotArm(base, 2);
                std::fprintf(stderr, "[snapshot] F11: %s (picture%s), tick %llu\n", base.c_str(),
                             armed ? " + GS dump of the next 2 frames" : " only - a dump is still running",
                             (unsigned long long)g_hostLatchedTick);
                s_snapToastUntil = GetTime() + 2.5;
            }
            else if (GetTime() < s_snapToastUntil) // from the next frame: not in the picture itself
            {
                const char *text = "Snapshot saved (F11) - in the snapshots folder";
                const int size = std::max(18, GetRenderHeight() / 40);
                DrawRectangle(8, 8, MeasureText(text, size) + 16, size + 12, Color{0, 0, 0, 180});
                DrawText(text, 16, 14, size, Color{120, 220, 255, 255});
            }
            std::string shotPath;
            if (!s_snapPng.empty())
            {
                shotPath = s_snapPng;
                s_snapPng.clear();
            }
            else if (s_shot != nullptr && !s_shotDone)
            {
                const std::string spec(s_shot);
                const size_t at = spec.rfind('@');
                const double when = at != std::string::npos ? std::atof(spec.c_str() + at + 1) : 10.0;
                if (GetTime() >= when)
                {
                    s_shotDone = true;
                    shotPath = spec.substr(0, at);
                }
            }
            if (!shotPath.empty())
            {
                {
                    const int w = GetRenderWidth(), h = GetRenderHeight();
                    rlDrawRenderBatchActive(); // raylib batches the picture until EndDrawing
                    if (unsigned char *pixels = rlReadScreenPixels(w, h))
                    {
                        Image image{pixels, w, h, 1, PIXELFORMAT_UNCOMPRESSED_R8G8B8A8};
                        const std::string &path = shotPath;
                        std::fprintf(stderr, "[shot] backbuffer %dx%d -> %s (%s)\n", w, h, path.c_str(),
                                     ExportImage(image, path.c_str()) ? "saved" : "FAILED");
                        UnloadImage(image);
                    }
                }
            }
        }
        {
            // PS2X_TEST_TICK_PIXEL=1 (tests, session 34): the guest tick shown, as the colour of an
            // 8x8 block at the window's top-left (red = tick % 256, green = tick / 256 % 256) - read
            // back from the desktop (Amplitude/s34_tools/screen_ticks.py), it tells which game frames the
            // DISPLAY showed: a frame dropped or shown twice by the compositor is invisible from here.
            static const bool s_tickPixel = []()
            {
                const char *value = std::getenv("PS2X_TEST_TICK_PIXEL");
                return value != nullptr && *value == '1';
            }();
            if (s_tickPixel)
                DrawRectangle(0, 0, 8, 8, Color{static_cast<unsigned char>(g_hostLatchedTick & 0xFFu),
                                                static_cast<unsigned char>((g_hostLatchedTick >> 8) & 0xFFu), 128, 255});
        }
        if (pacedSwap && hostDisplayAdaptiveLead())
        {
            // Session 28: when the GPU is done with this frame (the adaptive lead follows it).
            rlDrawRenderBatchActive();
            GSGpuBackendMarkFrameDone();
        }
        EndDrawing();
        catchuptrace::g_cur.swapEnd = latency::nowNs();
        captureFrame(false);
        catchuptrace::commit();
        {
            const int64_t swapEnd = latency::nowNs();
            if (latency::on())
            {
                latency::present(g_hostLatchedTick, latencySwapBegin, swapEnd);
                latency::stage(5);
                latency::stagesDone(g_hostLatchedTick);
            }
            // Session 23: how long this frame took from the game's flip to the swap sets how close
            // to the display refresh the next guest VBlank is placed (hostDisplayNotePresent).
            const int64_t flipNs = latency::vblankTimeNs(g_hostLatchedTick);
            if (pacedSwap && flipNs != 0)
                hostDisplayNotePresent(drawnNs - flipNs, fenceDoneNs - heldNs);
            // Session 28: is the GPU done with this frame 1.5 ms before the refresh meant to show it?
            // Checked from the wait loops above (frameDoneProbe), never waited for.
            const int64_t lead = pacedSwap && flipNs != 0 && hostDisplayAdaptiveLead() && hostDisplayDirectFlipSettled(swapEnd)
                                     ? hostDisplayPresentLeadNs()
                                     : 0;
            g_frameDoneProbeAtNs = lead > 0 ? flipNs + lead - 1500000 : 0;
            g_frameDoneProbeByNs = lead > 0 ? flipNs + lead - 500000 : 0;
            static int64_t s_probeWindowNs = 0;
            g_frameDoneSeenFlipNs = lead > 0 ? flipNs : 0; // when the GPU is seen done (the lead follows it)
            if (latency::on())
            {
                if (swapEnd - s_probeWindowNs > 2000000000ll)
                {
                    uint32_t total = 0;
                    for (uint32_t n : g_frameDoneSeenBins)
                        total += n;
                    auto pct = [&](double q)
                    {
                        uint32_t sum = 0;
                        for (int i = 0; i < 48; ++i)
                        {
                            sum += g_frameDoneSeenBins[i];
                            if (sum >= q * total)
                                return (i + 1) * 0.5;
                        }
                        return 24.0;
                    };
                    double maxMs = 0.0;
                    for (int i = 47; i >= 0; --i)
                        if (g_frameDoneSeenBins[i] != 0u)
                        {
                            maxMs = (i + 1) * 0.5;
                            break;
                        }
                    if (total != 0u)
                        latency::deferPrint("[latency] GPU check: %u frames, %u not done 1.5 ms before their refresh | present lead %.2f ms | "
                                            "GPU done seen <= p50 %.1f p90 %.1f p99 %.1f max %.1f ms after the flip (%u)\n",
                                            g_frameDoneChecks, g_frameDoneLate, hostDisplayPresentLeadNs() * 1e-6, pct(0.5), pct(0.9),
                                            pct(0.99), maxMs, total);
                    s_probeWindowNs = swapEnd;
                    g_frameDoneChecks = g_frameDoneLate = 0;
                    for (uint32_t &n : g_frameDoneSeenBins)
                        n = 0;
                }
            }
        }
        if (pacedSwap)
        {
            GSGpuBackendFenceFrame();
            g_swapFenceFromNs = latency::nowNs(); // when it signals: frameDoneProbe, or the wait before the next swap
            g_swapFenceFlipNs = latency::vblankTimeNs(g_hostLatchedTick);
            g_swapFenceComposed = !((hostSettings().windowMode == HostSettings::WindowMode::Exclusive && IsWindowFullscreen()) ||
                                    (hostSettings().windowMode == HostSettings::WindowMode::Borderless && hostDisplayWindowFlips()));
        }
        if (pacedSwap && latency::on())
        {
            static int64_t s_windowNs = 0;
            const int64_t now = latency::nowNs();
            if (now - s_windowNs > 2000000000ll)
            {
                uint32_t total = 0, sum = 0;
                for (uint32_t n : g_swapFenceBins)
                    total += n;
                double p10 = 0.0, p50 = 0.0, p90 = 0.0;
                for (int i = 0; i < 48 && total != 0u; ++i)
                {
                    sum += g_swapFenceBins[i];
                    if (p10 == 0.0 && sum >= total / 10u)
                        p10 = (i + 1) * 0.5;
                    if (p50 == 0.0 && sum >= total / 2u)
                        p50 = (i + 1) * 0.5;
                    if (p90 == 0.0 && sum >= total * 9u / 10u)
                        p90 = (i + 1) * 0.5;
                }
                if (total != 0u)
                    latency::deferPrint("[latency] swap -> frame fence seen <= p10 %.1f p50 %.1f p90 %.1f ms (%u frames)\n", p10, p50, p90, total);
                for (uint32_t &n : g_swapFenceBins)
                    n = 0;
                s_windowNs = now;
            }
        }
        GSGpuBackendAfterPresent(); // session 28: ready-made textures, allocated where there is time
        {
            // EndDrawing polled the window events, where raylib re-sets its GL viewport on a resize.
            // The GPU backend caches that viewport (session 20): tell it when anything moved.
            static int s_viewportKey[5] = {-1, -1, -1, -1, -1};
            const int key[5] = {GetScreenWidth(), GetScreenHeight(), GetRenderWidth(), GetRenderHeight(),
                                IsWindowFullscreen() ? 1 : 0};
            if (std::memcmp(key, s_viewportKey, sizeof(key)) != 0)
            {
                std::memcpy(s_viewportKey, key, sizeof(key));
                GSGpuBackendInvalidateHostViewport();
            }
        }
        {
            const bool s_uncapped = s_uncappedRun;
            g_hostLastSwap = std::chrono::steady_clock::now();
            const int64_t swapNs = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                       g_hostLastSwap.time_since_epoch()).count();
            // The mode's refresh rate is only a hint next to DWM's timing, and querying it
            // (EnumDisplaySettings via GLFW) was 1.5% of the main thread every frame (session 18).
            static int s_refreshHz = 0;
            static unsigned s_refreshAge = 0;
            if (s_refreshHz <= 0 || ++s_refreshAge >= 60u)
            {
                s_refreshHz = GetMonitorRefreshRate(GetCurrentMonitor());
                s_refreshAge = 0;
            }
            {
                static int s_lastState = -1;
                const int state = (IsWindowFullscreen() ? 1 : 0) | (IsWindowState(FLAG_FULLSCREEN_MODE) ? 2 : 0) |
                                  (IsWindowState(FLAG_BORDERLESS_WINDOWED_MODE) ? 4 : 0) | (static_cast<int>(hostSettings().windowMode) << 3);
                if (state != s_lastState)
                {
                    s_lastState = state;
                    hostDisplayResetWindowFlips(); // composed or flipped: found out again
                    hostDisplayResetVideoLatency();
                    std::fprintf(stderr, "[display] window: IsWindowFullscreen=%d FULLSCREEN_MODE=%d BORDERLESS=%d setting=%d screen %dx%d render %dx%d\n",
                                 state & 1, (state >> 1) & 1, (state >> 2) & 1, state >> 3, GetScreenWidth(), GetScreenHeight(),
                                 GetRenderWidth(), GetRenderHeight());
                }
            }
            // Frames go straight to the display: exclusive fullscreen, or (session 28) a borderless
            // window the driver flips rather than the compositor copying (hostDisplayWindowFlips).
            const bool directFlip = (hostSettings().windowMode == HostSettings::WindowMode::Exclusive && IsWindowFullscreen()) ||
                                    (hostSettings().windowMode == HostSettings::WindowMode::Borderless && hostDisplayWindowFlips());
            hostDisplayClockUpdate(swapNs, static_cast<double>(s_refreshHz), hostSettings().vsync && !s_uncapped, directFlip);
        }

        // Session 23: the per-frame bookkeeping runs AFTER the swap, not between the flip and the
        // present - display-settings upkeep (with its periodic EnumDisplaySettings / monitor-name
        // queries), keyboard, stats, audio volume. Before, it sat on the present path and now and
        // then held it up to 10 ms (PS2X_LATENCY_STATS present stages, 'pre-upload').
        ApplyHostDisplaySettings();
        hostVblankClockStart(GetWindowHandle()); // follows the window between monitors
        ps2KeyboardHostFrame();
        ps2HostGamepadFrame();
        ps2HostGamepadSetRumbleDelayMs(hostRumbleDelayMs()); // session 28: with the music as heard
        ps2ThreadStatsTick();
        if (latency::on())
        {
            const PS2AudioMixer &mixer = ps2AudioMixer();
            latency::audioOutput(mixer.outputPathLatencyMs(),
                                 mixer.sampleRate() ? 1000.0 * mixer.devicePeriodFrames() / mixer.sampleRate() : 0.0,
                                 mixer.nativeOutput() ? "own WASAPI stream" : "raylib/miniaudio");
        }
        latency::audioProbeTick();
        latency::report();
        latency::flushDeferred(); // the present path's diagnostic lines, written now
        ps2AudioMixer().reportLateCallbacks();
        { // F2 audio (session 21): the host volume after the SPU2's output, and muting in the background.
            const HostSettings &hs = hostSettings();
            const float level = static_cast<float>(hs.volume) / 100.0f;
            float want = (hs.muteUnfocused && !IsWindowFocused()) ? 0.0f : level * level;
            // Session 23: under the launcher the title music plays at a quarter (-12 dB), and the
            // boot logos behind it are silent; the level glides (~0.4 s) when it changes.
            {
                static float s_launcherGain = -1.0f;
                static auto s_last = std::chrono::steady_clock::now();
                const auto nowTp = std::chrono::steady_clock::now();
                const float dt = std::chrono::duration<float>(nowTp - s_last).count();
                s_last = nowTp;
                // Session 24: an intro played in view (skip intro off) is heard at full level.
                const float target = !ps2LauncherActive()        ? 1.0f
                                     : ps2LauncherTitleReached() ? 0.25f
                                     : ps2LauncherBootHidden()   ? 0.0f
                                                                 : 1.0f;
                if (s_launcherGain < 0.0f)
                    s_launcherGain = target;
                const float step = std::clamp(dt, 0.0f, 0.1f) * 2.5f;
                s_launcherGain = s_launcherGain < target ? std::min(target, s_launcherGain + step)
                                                         : std::max(target, s_launcherGain - step);
                want *= s_launcherGain;
            }
            ps2wasapi::setExclusive(hs.audioExclusive); // session 28: the Audio tab's switch, live
            {
                // Session 28: the sound with the picture; [avsync] when the plan moves (or every 2 s
                // with PS2X_LATENCY_STATS).
                hostAvSyncUpdate(); // session 35: the picture delay
                const HostAvSync av = hostAvSync();
                ps2wasapi::setExtraDelayMs(av.holdBackMs);
                static double s_loggedHold = -1.0, s_loggedCap = -1.0;
                static auto s_lastLog = std::chrono::steady_clock::now();
                const auto nowTp = std::chrono::steady_clock::now();
                const bool moved = av.known && (std::fabs(av.holdBackMs - s_loggedHold) >= 1.0 || std::fabs(std::min(av.earlyCapMs, 10.0) - s_loggedCap) >= 1.0);
                if ((moved && nowTp - s_lastLog > std::chrono::seconds(5)) || (latency::on() && nowTp - s_lastLog > std::chrono::seconds(2)))
                {
                    s_lastLog = nowTp;
                    s_loggedHold = av.holdBackMs;
                    s_loggedCap = std::min(av.earlyCapMs, 10.0);
                    std::fprintf(stderr, "[avsync] picture %.1f ms after the flip (offset %d, held %d frames), sound path %.1f ms -> notes up "
                                         "to %.1f ms early (now %.1f), held back %.1f ms (now %.1f)%s\n",
                                 av.videoMs, hs.avOffsetMs, av.pictureDelayFrames, av.audioMs, std::min(av.earlyCapMs, 10.0),
                                 ps2SynthCompensationMs(), av.holdBackMs, ps2wasapi::extraDelayMs(),
                                 av.known ? "" : " - picture not measured yet");
                }
            }
            if (want != ps2AudioMixer().outputVolume())
                ps2AudioMixer().setOutputVolume(want);
        }
        // Session 24 (the user's idea): the first start played the whole intro, like a console; from
        // now on the game goes straight to its title. Once - a player who turns it off keeps it off.
        if (ps2IntroTakeFirstBootDone())
        {
            HostSettings &hs = hostSettings();
            const bool turnedOn = !hs.skipIntroMovie;
            hs.introSeen = true;
            hs.skipIntroMovie = true;
            hostSettingsSave();
            std::fprintf(stderr, "[intro] first start reached the title%s\n",
                         turnedOn ? " - later starts go straight to it (Settings > Game > Skip the intro)" : "");
        }

        // Session 23: the close button / Alt+F4 asks first (the menu's quit dialog); without the
        // menu (no debug UI) it closes as before.
        if (WindowShouldClose())
        {
            if (ps2HostMenuAvailable() && !ps2HostMenuQuitConfirmed())
            {
                glfwSetWindowShouldClose(glfwGetCurrentContext(), 0);
                ps2HostMenuRequestQuit();
            }
            else
            {
                RUNTIME_LOG("[run] window close requested, breaking out of loop");
                requestStop();
                break;
            }
        }
        if (ps2HostMenuQuitConfirmed())
        {
            RUNTIME_LOG("[run] quit confirmed, breaking out of loop");
            requestStop();
            break;
        }
    }

    requestStop();
    // Session 33: keep executing the GS work while the game thread winds down. It may be waiting
    // for this thread - Submit at the recording cap (a GPU far behind: the queue was full), or a GS
    // sync - and a bare join then waited forever (a GPU-bound run hung at its close).
    const auto stopAt = std::chrono::steady_clock::now();
    while (!gameThreadFinished.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() - stopAt < std::chrono::seconds(10))
    {
        GSGpuBackendPumpMainThread();
        hostLoopWait(1000000);
    }
    if (gameThread.joinable())
    {
        gameThread.join();
    }

    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }
    UnloadTexture(frameTex);
    ps2HostGamepadShutdown();
    hostVblankClockStop();
    CloseWindow();

    ps2FpuCensusDump("exit");
    RUNTIME_LOG("[run] exiting loop");
}
