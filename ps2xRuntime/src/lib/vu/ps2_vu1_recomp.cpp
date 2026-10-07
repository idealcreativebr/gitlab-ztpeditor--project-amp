// Dispatch for the recompiled VU1 microprograms. See ps2_vu1_recomp.h for the correctness
// argument; this file is only about deciding *when* a compiled overlay may be used.
//
// The VIF uploads microcode as overlays, several of which share VU addresses, so "which program is
// loaded" is not a question about one address - it is a question about what the whole code image
// currently holds. Whenever the VU1 code generation changes, every known overlay is hashed where
// it is meant to live; the ones that match own their pair range in a table indexed by PC. An
// overlay that is not resident, microcode that was patched, or anything the generator declined to
// cover simply runs on the interpreter, which stays the reference implementation.

#include "ps2_vu1_recomp.h"
#include "runtime/ps2_gfx_census.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace
{
    // Read once. A function-local static costs a guard check on every call, and this sits on the
    // path taken for every microprogram (notes #52).
    bool envFlag(const char *name, bool fallback)
    {
        const char *value = std::getenv(name);
        if (value == nullptr || *value == 0)
            return fallback;
        return *value != '0';
    }

    const bool g_recompEnabled = envFlag("PS2X_VU_RECOMP", true);
    const bool g_recompStats = envFlag("PS2X_VU_RECOMP_STATS", false);
    // PS2X_VU_NATIVE=0 selects vu_emit.py's overlays (the interpreter's execUpper/execLower per
    // instruction) instead of vu_native.py's native SIMD ones. Same dispatch, same verify.
    // Default ON since the end of session 16 (4 #138: bit-exact over 1.6M+ verified programs, VU0
    // and VU1, synchronous and on the VIF1 worker). PS2X_VU_NATIVE=0 is the old call-per-
    // instruction path (vu_emit.py), kept as the A/B and verify reference.
    bool g_useNative = envFlag("PS2X_VU_NATIVE", true); // not const: PS2X_VU_TRACE_DIFF flips it
    // PS2X_VU_NATIVE_POISON=1: the verify's POSITIVE CONTROL (4 #123). After every native run,
    // flip one bit of VF01.x. Only meaningful together with PS2X_VU_RECOMP_VERIFY, where the native
    // run is the scratch copy - a verify that reports 0 mismatches with this on is not running.
    const bool g_nativePoison = envFlag("PS2X_VU_NATIVE_POISON", false);

    const VuOverlay *overlayTable() { return g_useNative ? g_vuNativeOverlays : g_vuOverlays; }
    unsigned overlayCount() { return g_useNative ? g_vuNativeOverlayCount : g_vuOverlayCount; }

    constexpr uint32_t kVu1CodeSize = 0x4000u;
    constexpr uint32_t kVu1Pairs = kVu1CodeSize / 8u;

    uint64_t fnv1a64(const uint8_t *data, uint32_t size)
    {
        uint64_t hash = 0xCBF29CE484222325ULL;
        for (uint32_t i = 0; i < size; ++i)
        {
            hash ^= data[i];
            hash *= 0x100000001B3ULL;
        }
        return hash;
    }

    struct OwnerTable
    {
        const uint8_t *code = nullptr;
        uint64_t generation = ~0ULL;
        bool built = false;
        bool anyStopBits = false;
        uint32_t residentOverlays = 0;
        VuProgramFn owner[kVu1Pairs] = {};
    };

    OwnerTable g_owners;
    // VU0 microprograms (VCALLMS) through the native overlays marked kVu0Safe, matched against VU0
    // micro memory. PS2X_VU0_NATIVE=0 leaves VU0 on the interpreter.
    OwnerTable g_owners0;
    constexpr uint32_t kVu0CodeSize = 0x1000u;
    const bool g_vu0Native = envFlag("PS2X_VU0_NATIVE", true);

    void rebuildVu0(const uint8_t *code, uint64_t generation)
    {
        std::memset(g_owners0.owner, 0, sizeof(g_owners0.owner));
        g_owners0.residentOverlays = 0;
        g_owners0.anyStopBits = false;
        for (unsigned i = 0; i < g_vuNativeOverlayCount; ++i)
        {
            const VuOverlay &overlay = g_vuNativeOverlays[i];
            if ((overlay.traits & VuOverlay::kVu0Safe) == 0u || overlay.vuAddress + overlay.byteSize > kVu0CodeSize)
                continue;
            if (fnv1a64(code + overlay.vuAddress, overlay.byteSize) != overlay.hash)
                continue;
            ++g_owners0.residentOverlays;
            if ((overlay.traits & VuOverlay::kHasStopBits) != 0u)
                g_owners0.anyStopBits = true;
            for (uint32_t pair = overlay.vuAddress / 8u; pair < (overlay.vuAddress + overlay.byteSize) / 8u; ++pair)
                g_owners0.owner[pair] = overlay.fn;
        }
        g_owners0.code = code;
        g_owners0.generation = generation;
        g_owners0.built = true;
        if (g_recompStats)
        {
            std::fprintf(stderr, "[vurecomp] VU0 generation %llu: %u native overlays resident\n",
                         (unsigned long long)generation, g_owners0.residentOverlays);
        }
    }

    uint64_t g_statRuns = 0;
    uint64_t g_statEnded = 0;
    uint64_t g_statBail = 0;
    uint64_t g_statBudget = 0;
    uint64_t g_statNoOwner = 0;

    void rebuild(const uint8_t *code, uint64_t generation)
    {
        std::memset(g_owners.owner, 0, sizeof(g_owners.owner));
        g_owners.residentOverlays = 0;
        g_owners.anyStopBits = false;
        const VuOverlay *table = overlayTable();
        const unsigned count = overlayCount();
        for (unsigned i = 0; i < count; ++i)
        {
            const VuOverlay &overlay = table[i];
            if (overlay.vuAddress + overlay.byteSize > kVu1CodeSize)
                continue;
            if (fnv1a64(code + overlay.vuAddress, overlay.byteSize) != overlay.hash)
                continue;
            ++g_owners.residentOverlays;
            if ((overlay.traits & VuOverlay::kHasStopBits) != 0u)
                g_owners.anyStopBits = true;
            const uint32_t first = overlay.vuAddress / 8u;
            const uint32_t count = overlay.byteSize / 8u;
            // PS2X_VU_NATIVE_SKIP=<hex>[,<hex>...]: run these overlays on the call-per-instruction
            // code even with PS2X_VU_NATIVE=1 - bisects a native mismatch to one overlay.
            VuProgramFn fn = overlay.fn;
            if (g_useNative)
            {
                static const char *s_skip = std::getenv("PS2X_VU_NATIVE_SKIP");
                char key[8];
                std::snprintf(key, sizeof(key), "%04X", overlay.vuAddress);
                if (s_skip != nullptr && std::strstr(s_skip, key) != nullptr)
                {
                    for (unsigned j = 0; j < g_vuOverlayCount; ++j)
                        if (g_vuOverlays[j].vuAddress == overlay.vuAddress && g_vuOverlays[j].hash == overlay.hash)
                            fn = g_vuOverlays[j].fn;
                }
            }
            for (uint32_t pair = first; pair < first + count; ++pair)
                g_owners.owner[pair] = fn;
        }
        g_owners.code = code;
        g_owners.generation = generation;
        g_owners.built = true;
        if (g_recompStats)
        {
            std::fprintf(stderr, "[vurecomp] generation %llu: %u/%u %s overlays resident\n",
                         (unsigned long long)generation, g_owners.residentOverlays,
                         count, g_useNative ? "native" : "call-per-instruction");
        }
    }
}

namespace
{
    // Says once, per reason, why a microprogram was left to the interpreter. Without it a silent
    // fallback looks exactly like a recompiler that is not linked in.
    void declined(const char *reason)
    {
        if (!g_recompStats)
            return;
        static const char *s_seen[8] = {};
        for (const char *&slot : s_seen)
        {
            if (slot == reason)
                return;
            if (slot == nullptr)
            {
                slot = reason;
                std::fprintf(stderr, "[vurecomp] declined: %s\n", reason);
                return;
            }
        }
    }
}

bool VU1RecompAccess::tryRun(VU1Interpreter &vu, const uint8_t *vuCode, uint32_t codeSize,
                             PS2Memory *memory, uint64_t budgetEnd, bool &programEnded)
{
    if (!g_recompEnabled || memory == nullptr || vuCode == nullptr)
        return false;
    const bool isVu0 = vu.m_unit == VU1Interpreter::Unit::VU0;
    if (isVu0)
    {
        if (!g_useNative || !g_vu0Native || codeSize != kVu0CodeSize || vuCode != memory->getVU0Code())
            return false;
    }
    else
    {
        if (codeSize != kVu1CodeSize)
            return false;
        if (vuCode != memory->getVU1Code())
        {
            declined("vuCode is not the memory's VU1 code buffer");
            return false;
        }
    }
    // A branch left pending by a partial run, and the tail of a program that already hit its E
    // bit, are states the generated code does not model. Both are rare; the interpreter has them.
    if (vu.m_state.branchPending || vu.m_state.ebit || vu.m_state.haltAfterDelaySlot)
    {
        declined("entered with a branch or E bit still pending");
        return false;
    }
    if (vu.m_stopRequested)
    {
        declined("a stop was already requested");
        return false;
    }

    OwnerTable &owners = isVu0 ? g_owners0 : g_owners;
    const uint64_t generation = isVu0 ? memory->getVU0CodeGeneration() : memory->getVU1CodeGeneration();
    if (!owners.built || owners.code != vuCode || owners.generation != generation)
    {
        if (isVu0)
            rebuildVu0(vuCode, generation);
        else
            rebuild(vuCode, generation);
    }
    if (owners.residentOverlays == 0)
    {
        if (!isVu0)
            declined("no known overlay hashes match the loaded microcode");
        return false;
    }
    // The D/T stop bits only matter if the resident microcode actually sets one; Amplitude's never
    // does, so its FBRST = 0x404 is inert. The generator records this per overlay rather than the
    // runtime assuming it.
    if (owners.anyStopBits && (vu.m_state.dBitEnabled || vu.m_state.tBitEnabled))
    {
        declined("FBRST enables a stop bit that the resident microcode uses");
        return false;
    }

    bool ranAny = false;
    // Two ways a compiled overlay can hand control back without having advanced: a PC the
    // generator classified as a branch delay slot has no `case` of its own, and two overlays can
    // in principle bounce a PC between them. Neither should happen, but neither may hang the
    // emulator either, so both are caught here and the interpreter takes over.
    for (unsigned hops = 0; hops < 8192u; ++hops)
    {
        if (vu.m_cycle >= budgetEnd || vu.m_stopRequested)
            break;
        const uint32_t pc = vu.m_state.pc;
        if (pc + 8u > codeSize)
            break;
        const VuProgramFn fn = owners.owner[pc / 8u];
        if (fn == nullptr)
        {
            if (g_recompStats && !ranAny)
                ++g_statNoOwner;
            break;
        }

        vu.m_rcActive = true;
        // The kick may predate this call (a resume, the interpreter, VU memory written since).
        if (vu.m_xgkick.active)
            kickGuardUpdate(vu);
        const VuExit exit = fn(vu, budgetEnd);
        vu.m_rcActive = false;
        vu.m_rcImmediateFlags = false;
        if (g_nativePoison && g_useNative)
        {
            uint32_t bits = 0u;
            std::memcpy(&bits, &vu.m_state.vf[1][0], sizeof(bits));
            bits ^= 1u;
            std::memcpy(&vu.m_state.vf[1][0], &bits, sizeof(bits));
        }
        if (exit == VuExit::Exited && vu.m_state.pc == pc)
        {
            if (g_recompStats)
                ++g_statBail;
            break;
        }
        ranAny = true;
        if (g_recompStats)
            ++g_statRuns;

        if (exit == VuExit::Ended)
        {
            if (g_recompStats)
                ++g_statEnded;
            programEnded = true;
            return true;
        }
        if (exit == VuExit::Exited)
            continue;
        if (g_recompStats)
        {
            if (exit == VuExit::Budget)
                ++g_statBudget;
            else
                ++g_statBail;
        }
        break;
    }

    if (g_recompStats && (g_statRuns % 200000ull) == 0ull && g_statRuns != 0ull)
    {
        std::fprintf(stderr, "[vurecomp] calls=%llu ended=%llu budget=%llu bail=%llu noowner=%llu"
                     " fmacSlow=%llu syncs=%llu\n",
                     (unsigned long long)g_statRuns, (unsigned long long)g_statEnded,
                     (unsigned long long)g_statBudget, (unsigned long long)g_statBail,
                     (unsigned long long)g_statNoOwner, (unsigned long long)g_vuNativeFmacSlow,
                     (unsigned long long)g_vuNativeSyncs);
    }
    return false;
}

// -------------------------------------------------------------------------------------------
// The native overlays' lazy clock (ps2_vu1_native.h).
//
// A generated pair costs one cycle, as before, but the per-pair tick() is gone: the interpreter's
// pipelines and PATH1 are only brought up to date where something can observe them. Everything
// below is defined by equivalence with tick() and flushPipelines().

uint64_t g_vuNativeFmacSlow = 0; // TEMP diag: fmacSlow calls (PS2X_VU_RECOMP_STATS)
uint64_t g_vuNativeSyncs = 0;    // TEMP diag: syncTo calls that had to advance anything

int g_vuKickGuardMode = []()
{
    const char *value = std::getenv("PS2X_VU_KICKGUARD");
    if (value == nullptr || *value == 0)
        return 1;
    return static_cast<int>(std::strtol(value, nullptr, 10));
}();

void VU1RecompAccess::kickGuardUpdate(VU1Interpreter &vu)
{
    VU1Interpreter::XgkickPipeline &k = vu.m_xgkick;
    k.guardLen = 0xFFFFFFFFu;
    if (!k.active || vu.m_activeVuData == nullptr || vu.m_activeVuDataSize != 0x4000u)
        return;
    constexpr uint32_t kMask = 0x3FFFu;
    constexpr uint32_t kBuffer = VU1Interpreter::XgkickPipeline::kBufferSize;

    // Where progressXgkick's parse stands: inside a tag's data (currentTagEnd != 0), or about to
    // copy the next GIFtag at copiedBytes. From there, each tag still in VU memory says how far
    // the packet reaches, exactly as progressXgkick will size it when it copies that tag - unless
    // a store rewrites it first, and such a store is inside the guard by construction.
    uint32_t end = 0xFFFFFFFFu;
    if (k.currentTagEnd != 0u && k.currentTagEop)
    {
        end = k.currentTagEnd;
    }
    else
    {
        uint32_t pos = k.currentTagEnd != 0u ? k.currentTagEnd : k.copiedBytes;
        for (uint32_t tags = 0; tags < 64u && pos <= kBuffer - 16u; ++tags)
        {
            uint64_t tagLo = 0;
            std::memcpy(&tagLo, vu.m_activeVuData + ((k.sourceAddress + pos) & kMask), sizeof(tagLo));
            const uint64_t nloop = tagLo & 0x7FFFu;
            const uint32_t format = static_cast<uint32_t>((tagLo >> 58) & 0x3u);
            uint64_t nreg = (tagLo >> 60) & 0xFu;
            if (nreg == 0u)
                nreg = 16u;
            uint64_t tagBytes = 16u;
            if (format == 0u)
                tagBytes += nloop * nreg * 16u;
            else if (format == 1u)
                tagBytes += ((nloop * nreg + 1u) & ~1ull) * 8u;
            else if (format == 2u)
                tagBytes += nloop * 16u;
            else
                break; // progressXgkick abandons the packet here; leave the guard unknown
            if (tagBytes > kBuffer - pos)
                break; // overflow, likewise
            pos += static_cast<uint32_t>(tagBytes);
            if (((tagLo >> 15) & 1u) != 0u)
            {
                end = pos;
                break;
            }
        }
    }
    if (end == 0xFFFFFFFFu || end <= k.copiedBytes || end - k.copiedBytes >= 0x4000u)
        return; // unknown, or the packet covers all of VU memory: every store syncs
    k.guardStart = (k.sourceAddress + k.copiedBytes) & kMask;
    k.guardLen = end - k.copiedBytes;
}

// Equivalent to calling progressXgkick() `cycles` times. Each call adds one cycle of credit and then
// copies a qword for every two it holds, so pre-loading cycles-1 of credit lets ONE call do all of
// it - through the interpreter's own tag parsing and finishXgkick.
void VU1RecompAccess::xgkickCycles(VU1Interpreter &vu, uint64_t cycles)
{
    if (cycles == 0u || !vu.m_xgkick.active)
        return;
    vu.m_xgkick.cycleCredit += static_cast<uint32_t>(cycles - 1u);
    vu.progressXgkick();
}

void VU1RecompAccess::syncTo(VU1Interpreter &vu, uint64_t target)
{
    if (vu.m_cycle >= target)
        return;
    const uint64_t pairs = target - vu.m_cycle;
    if (vu.m_unit == VU1Interpreter::Unit::VU1) // TEMP diag, as tick() counted them (VU1 only)
    {
        ps2xgfx::g_census.vuInstructions += pairs;
        ps2xgfx::g_census.vuCycles += pairs;
    }
    ++g_vuNativeSyncs;

    // tick() for cycle c did: m_cycle = c; commit what is ready at c; one cycle of PATH1. Commits
    // never touch VU data memory here (native stores go straight to memory and the interpreter's
    // store queue is empty - dataPipesLive), and PATH1 only reads it, so the two are independent:
    // step from pipeline event to pipeline event in order, and give PATH1 the cycles in between
    // in bulk.
    if (vu.m_pipelineReadyMin <= vu.m_cycle)
        vu.commitReadyPipelines();
    while (vu.m_cycle < target)
    {
        uint64_t next = target;
        if (vu.m_pipelineReadyMin < next)
            next = vu.m_pipelineReadyMin > vu.m_cycle ? vu.m_pipelineReadyMin : vu.m_cycle + 1u;
        if (vu.m_xgkick.active)
            xgkickCycles(vu, next - vu.m_cycle);
        vu.m_cycle = next;
        if (vu.m_cycle >= vu.m_pipelineReadyMin)
            vu.commitReadyPipelines();
    }
    vu.m_state.cycles = vu.m_cycle;
    if (vu.m_xgkick.active)
        kickGuardUpdate(vu);
}

void VU1RecompAccess::drain(VU1Interpreter &vu)
{
    // flushPipelines() runs advanceOneCycle() until PATH1 is idle and every queued write has
    // landed - ~250 calls per program end at the title screen, each a progressXgkick for one
    // cycle. Same end state, with the cycles handed out in bulk.
    const uint64_t start = vu.m_cycle;
    while (vu.m_pipelineLive != 0u)
    {
        const uint64_t next = vu.m_pipelineReadyMin > vu.m_cycle ? vu.m_pipelineReadyMin : vu.m_cycle + 1u;
        if (vu.m_xgkick.active)
            xgkickCycles(vu, next - vu.m_cycle);
        vu.m_cycle = next;
        vu.commitReadyPipelines();
    }
    if (vu.m_xgkick.active && vu.m_activeVuData != nullptr && vu.m_activeVuDataSize != 0u)
    {
        // Enough credit to finish any packet the 64 KB buffer can hold; the cycles actually used
        // follow from the qwords copied: the k-th copy happens once credit0 + t reaches 2k.
        const uint32_t credit = vu.m_xgkick.cycleCredit;
        const uint32_t copied = vu.m_xgkick.copiedBytes;
        vu.m_xgkick.cycleCredit = credit + 2u * (VU1Interpreter::XgkickPipeline::kBufferSize / 16u) + 1u;
        vu.progressXgkick();
        const uint64_t qwords = (vu.m_xgkick.copiedBytes - copied) / 16u;
        const uint64_t used = qwords * 2u > credit ? qwords * 2u - credit : 1u;
        vu.m_cycle += used;
        vu.m_xgkick.cycleCredit = 0u;
    }
    if (vu.m_unit == VU1Interpreter::Unit::VU1)
        ps2xgfx::g_census.vuCycles += vu.m_cycle - start; // TEMP diag, as advanceOneCycle counted them
    vu.m_state.cycles = vu.m_cycle;
}

void VU1RecompAccess::queueFmacFlags(VU1Interpreter &vu, uint32_t mac, uint32_t dest, uint32_t extraSticky)
{
    // updateFmacFlags takes per-lane flags and scatters them into MAC; MAC holds them all, so the
    // lanes can be read straight back out of it (lane x is bit 3 of each nibble).
    uint8_t laneFlags[4];
    for (uint32_t component = 0; component < 4u; ++component)
    {
        const uint32_t bit = 3u - component;
        laneFlags[component] = static_cast<uint8_t>(((mac >> bit) & 1u) | (((mac >> (4u + bit)) & 1u) << 1) |
                                                    (((mac >> (8u + bit)) & 1u) << 2) |
                                                    (((mac >> (12u + bit)) & 1u) << 3));
    }
    vu.m_rcImmediateFlags = false;
    vu.updateFmacFlags(laneFlags, static_cast<uint8_t>(dest), extraSticky);
}

void VU1RecompAccess::queueClipFlags(VU1Interpreter &vu, uint32_t judgement)
{
    vu.m_rcImmediateFlags = false;
    vu.queueClip(judgement);
}

void VU1RecompAccess::queueFcsetFlags(VU1Interpreter &vu, uint32_t value)
{
    vu.m_rcImmediateFlags = false;
    vu.queueFcset(value);
}

void VU1RecompAccess::queueQ(VU1Interpreter &vu, float value, uint32_t latency, uint32_t statusDi)
{
    vu.queueQ(value, latency, statusDi);
}

void VU1RecompAccess::kick(VU1Interpreter &vu, uint32_t qwordAddress)
{
    vu.startXgkick(qwordAddress);
    kickGuardUpdate(vu);
}

// -------------------------------------------------------------------------------------------
// Side-by-side verification (PS2X_VU_RECOMP_VERIFY=1)
//
// Non-negotiable for a change this subtle: the compiled overlay runs first over a full copy of
// the interpreter and a copy of VU data memory, with XGKICK submission suppressed so nothing is
// drawn twice; the interpreter then runs the same program for real; and the two are compared.
// Cycle counts are deliberately excluded - the recompiler drops the stalls on purpose, and no
// guest-visible state depends on them.

namespace
{
    // PS2X_VU_RECOMP_VERIFY=1 checks every microprogram; =N checks one in N. Each check copies the
    // whole interpreter (including its 160 KB decode cache and 64 KB PATH1 buffer) plus VU data
    // memory and runs the program twice, so at ~4,000 programs every two seconds a full check is
    // far slower than real time. Sampling keeps it usable over a long run.
    const long g_verifyEvery = []()
    {
        const char *value = std::getenv("PS2X_VU_RECOMP_VERIFY");
        if (value == nullptr || *value == 0 || *value == '0')
            return 0L;
        const long every = std::strtol(value, nullptr, 10);
        return every > 0 ? every : 1L;
    }();
    const bool g_verify = g_verifyEvery > 0;
    uint64_t g_verifySeen = 0;

    // thread_local: with PS2X_VIF1_ASYNC, VU0 (EE thread) and VU1 (VIF1 worker) verify at once.
    thread_local VU1Interpreter *g_scratch = nullptr;
    thread_local std::vector<uint8_t> g_scratchData;
    thread_local bool g_scratchValid = false;
    uint64_t g_verifyChecked = 0;
    uint64_t g_verifyMismatched = 0;
    uint64_t g_verifyMismatchedNonFlag = 0;
    uint64_t g_verifyKickCompared = 0;
    uint64_t g_verifyKickMismatched = 0;
    // MAC/status reports are capped because flag elision makes them expected and noisy; a
    // non-flag mismatch is a real defect, so those get their own, much larger budget.
    long g_verifyReportsLeft = 20;
    long g_verifyNonFlagReportsLeft = 200;

    bool floatBitsDiffer(float a, float b)
    {
        uint32_t x = 0u;
        uint32_t y = 0u;
        std::memcpy(&x, &a, sizeof(x));
        std::memcpy(&y, &b, sizeof(y));
        return x != y;
    }

    void reportField(uint32_t startPc, const char *field, unsigned long long got,
                     unsigned long long want)
    {
        const bool isFlag = (std::strcmp(field, "MAC") == 0 || std::strcmp(field, "status") == 0);
        long &budget = isFlag ? g_verifyReportsLeft : g_verifyNonFlagReportsLeft;
        if (budget <= 0)
            return;
        --budget;
        std::fprintf(stderr,
                     "[vurecomp-verify] %sprogram 0x%04X: %s recompiled=0x%llX interpreter=0x%llX\n",
                     isFlag ? "" : "NONFLAG ", startPc, field, got, want);
    }
}

bool VU1RecompAccess::verifyEnabled()
{
    return g_verify && g_recompEnabled;
}

bool g_vuTraceArmed = false;

namespace
{
    struct TraceRec
    {
        uint32_t pc;
        VU1State st;
    };
    std::vector<TraceRec> g_trace;
    const bool g_traceDiff = envFlag("PS2X_VU_TRACE_DIFF", false);
    long g_traceReportsLeft = 12;
    VU1Interpreter *g_scratchOld = nullptr;
    std::vector<uint8_t> g_scratchOldData;

    bool bitsDiffer(const float *a, const float *b, unsigned n)
    {
        return std::memcmp(a, b, n * sizeof(float)) != 0;
    }

    // First pair at which two traces differ, or -1.
    void compareTraces(const std::vector<TraceRec> &nat, const std::vector<TraceRec> &old, uint32_t startPc)
    {
        const size_t n = nat.size() < old.size() ? nat.size() : old.size();
        for (size_t i = 0; i < n; ++i)
        {
            const TraceRec &a = nat[i];
            const TraceRec &b = old[i];
            char what[160] = {};
            if (a.pc != b.pc)
                std::snprintf(what, sizeof(what), "pc native=0x%04X old=0x%04X", a.pc, b.pc);
            for (unsigned r = 1; r < 32u && !what[0]; ++r)
                if (bitsDiffer(a.st.vf[r], b.st.vf[r], 4))
                {
                    uint32_t x[4], y[4];
                    std::memcpy(x, a.st.vf[r], 16);
                    std::memcpy(y, b.st.vf[r], 16);
                    std::snprintf(what, sizeof(what), "VF%02u native=%08X %08X %08X %08X old=%08X %08X %08X %08X",
                                  r, x[0], x[1], x[2], x[3], y[0], y[1], y[2], y[3]);
                }
            for (unsigned r = 1; r < 16u && !what[0]; ++r)
                if (a.st.vi[r] != b.st.vi[r])
                    std::snprintf(what, sizeof(what), "VI%02u native=%d old=%d", r, a.st.vi[r], b.st.vi[r]);
            if (!what[0] && bitsDiffer(a.st.acc, b.st.acc, 4))
                std::snprintf(what, sizeof(what), "ACC");
            if (!what[0] && bitsDiffer(&a.st.q, &b.st.q, 1))
                std::snprintf(what, sizeof(what), "Q native=%g old=%g", a.st.q, b.st.q);
            // MAC/status/CLIP are deliberately NOT compared per pair: the two schedules commit some
            // flag writes a few cycles apart where nothing reads them in between (native commits
            // FCSET and FMACs next to an FCGET at once; the old schedule queued them). The verify
            // still checks them exactly at program end.
            if (what[0])
            {
                if (g_traceReportsLeft-- > 0)
                {
                    std::fprintf(stderr, "[vutrace] program 0x%04X step %zu pc 0x%04X (prev 0x%04X): %s\n",
                                 startPc, i, b.pc, i ? old[i - 1].pc : 0u, what);
                    const size_t from = i > 24 ? i - 24 : 0;
                    for (size_t k = from; k <= i; ++k)
                    {
                        std::fprintf(stderr,
                                     "[vutrace]   step %4zu  native pc %04X cyc %llu q %-12g | old pc %04X cyc %llu q %g\n",
                                     k, nat[k].pc, (unsigned long long)nat[k].st.cycles, nat[k].st.q,
                                     old[k].pc, (unsigned long long)old[k].st.cycles, old[k].st.q);
                    }
                }
                return;
            }
        }
        if (nat.size() != old.size() && g_traceReportsLeft-- > 0)
            std::fprintf(stderr, "[vutrace] program 0x%04X: native ran %zu pairs, old %zu\n", startPc, nat.size(), old.size());
    }
}

void VU1RecompAccess::traceOld(VU1Interpreter &vu, uint32_t pc)
{
    if (!g_vuTraceArmed)
        return;
    g_trace.push_back({pc, vu.m_state});
}

VU1State *VU1RecompAccess::traceNative(VU1Interpreter &vu, uint32_t pc)
{
    if (!g_vuTraceArmed)
        return nullptr;
    g_trace.push_back({pc, vu.m_state});
    return &g_trace.back().st;
}

void VU1RecompAccess::verifyBegin(VU1Interpreter &vu, const uint8_t *vuCode, uint32_t codeSize,
                                  const uint8_t *vuData, uint32_t dataSize, PS2Memory *memory,
                                  uint64_t budgetEnd)
{
    g_scratchValid = false;
    if (vuData == nullptr || dataSize == 0u)
        return;
    if ((g_verifySeen++ % static_cast<uint64_t>(g_verifyEvery)) != 0u)
        return;
    if (g_scratch == nullptr)
        g_scratch = new VU1Interpreter(VU1Interpreter::Unit::VU1);

    *g_scratch = vu;
    g_scratchData.assign(vuData, vuData + dataSize);
    g_scratch->m_rcSilent = true;
    g_scratch->m_activeVuData = g_scratchData.data();
    g_scratch->m_activeVuDataSize = dataSize;

    bool ended = false;
    std::vector<TraceRec> nativeTrace;
    if (g_traceDiff && g_useNative)
    {
        // The call-per-instruction overlays first, on their own copy, then the native ones below.
        if (g_scratchOld == nullptr)
            g_scratchOld = new VU1Interpreter(VU1Interpreter::Unit::VU1);
        *g_scratchOld = vu;
        g_scratchOldData.assign(vuData, vuData + dataSize);
        g_scratchOld->m_rcSilent = true;
        g_scratchOld->m_activeVuData = g_scratchOldData.data();
        g_scratchOld->m_activeVuDataSize = dataSize;
        g_useNative = false;
        g_owners.built = false;
        g_trace.clear();
        g_vuTraceArmed = true;
        bool oldEnded = false;
        tryRun(*g_scratchOld, vuCode, codeSize, memory, budgetEnd, oldEnded);
        g_vuTraceArmed = false;
        nativeTrace.swap(g_trace);  // (holds the OLD trace for now)
        g_useNative = true;
        g_owners.built = false;
        g_trace.clear();
        g_vuTraceArmed = true;
    }
    const bool handled = tryRun(*g_scratch, vuCode, codeSize, memory, budgetEnd, ended);
    if (g_traceDiff && g_useNative)
    {
        g_vuTraceArmed = false;
        compareTraces(g_trace, nativeTrace, vu.m_state.pc);
        g_trace.clear();
    }
    if (!handled)
        return;                       // the overlay declined; there is nothing to compare against
    g_scratch->flushPipelines();      // the caller does this for the real run
    g_scratchValid = true;
}

void VU1RecompAccess::verifyEnd(VU1Interpreter &vu, const uint8_t *vuData, uint32_t dataSize,
                                uint32_t startPc)
{
    if (!g_scratchValid || g_scratch == nullptr)
        return;
    g_scratchValid = false;
    ++g_verifyChecked;

    const VU1State &got = g_scratch->m_state;
    const VU1State &want = vu.m_state;
    bool bad = false;
    bool badNonFlag = false;

    for (unsigned reg = 0; reg < 32u && g_verifyNonFlagReportsLeft > 0; ++reg)
    {
        for (unsigned lane = 0; lane < 4u; ++lane)
        {
            if (!floatBitsDiffer(got.vf[reg][lane], want.vf[reg][lane]))
                continue;
            bad = true;
            badNonFlag = true;
            uint32_t a = 0u;
            uint32_t b = 0u;
            std::memcpy(&a, &got.vf[reg][lane], sizeof(a));
            std::memcpy(&b, &want.vf[reg][lane], sizeof(b));
            char field[32];
            std::snprintf(field, sizeof(field), "VF%02u.%c", reg, "xyzw"[lane]);
            reportField(startPc, field, a, b);
        }
    }
    for (unsigned reg = 0; reg < 16u; ++reg)
    {
        if (got.vi[reg] == want.vi[reg])
            continue;
        bad = true;
        badNonFlag = true;
        char field[16];
        std::snprintf(field, sizeof(field), "VI%02u", reg);
        reportField(startPc, field, static_cast<unsigned long long>(got.vi[reg] & 0xFFFFFFFFu),
                    static_cast<unsigned long long>(want.vi[reg] & 0xFFFFFFFFu));
    }
    for (unsigned lane = 0; lane < 4u; ++lane)
    {
        if (!floatBitsDiffer(got.acc[lane], want.acc[lane]))
            continue;
        bad = true;
        badNonFlag = true;
        uint32_t a = 0u;
        uint32_t b = 0u;
        std::memcpy(&a, &got.acc[lane], sizeof(a));
        std::memcpy(&b, &want.acc[lane], sizeof(b));
        char field[16];
        std::snprintf(field, sizeof(field), "ACC.%c", "xyzw"[lane]);
        reportField(startPc, field, a, b);
    }
    if (floatBitsDiffer(got.q, want.q)) { bad = badNonFlag = true; reportField(startPc, "Q", 0, 1); }
    if (floatBitsDiffer(got.p, want.p)) { bad = badNonFlag = true; reportField(startPc, "P", 0, 1); }
    if (floatBitsDiffer(got.i, want.i)) { bad = badNonFlag = true; reportField(startPc, "I", 0, 1); }
    if (got.r != want.r) { bad = badNonFlag = true; reportField(startPc, "R", got.r, want.r); }
    // MAC and status are the two the flag elision deliberately leaves stale.
    if (got.mac != want.mac) { bad = true; reportField(startPc, "MAC", got.mac, want.mac); }
    // MAC-flag elision (session 33) does not keep the sticky bits nothing in this microcode reads.
    const uint32_t statusMask = g_useNative ? ~g_vuNativeStatusIgnore : ~0u;
    if ((got.status & statusMask) != (want.status & statusMask))
    {
        bad = true;
        reportField(startPc, "status", got.status, want.status);
    }
    if (got.clip != want.clip) { bad = badNonFlag = true; reportField(startPc, "CLIP", got.clip, want.clip); }
    if (got.pc != want.pc) { bad = badNonFlag = true; reportField(startPc, "PC", got.pc, want.pc); }
    // What PATH1 SENT (session 18) - a store during a kick can change a packet and leave no trace in
    // the final VU memory. Compared when the real run has no packet in flight (it flushes only at a
    // program end; this pass always flushes).
    if (!vu.m_xgkick.active)
    {
        ++g_verifyKickCompared;
        if (g_scratch->m_xgkickHash != vu.m_xgkickHash || g_scratch->m_xgkickHashCount != vu.m_xgkickHashCount)
        {
            bad = badNonFlag = true;
            ++g_verifyKickMismatched;
            reportField(startPc, "KICK packets (count)", g_scratch->m_xgkickHashCount, vu.m_xgkickHashCount);
        }
    }

    if (vuData != nullptr && g_scratchData.size() == dataSize &&
        std::memcmp(g_scratchData.data(), vuData, dataSize) != 0)
    {
        bad = true;
        badNonFlag = true;
        // Every differing word, not just the first: which lanes and qwords differ is what tells a
        // wrong stored value from a wrong address from a missing store.
        unsigned reported = 0;
        for (uint32_t offset = 0; offset + 4u <= dataSize && reported < 24u; offset += 4u)
        {
            uint32_t a = 0u;
            uint32_t b = 0u;
            std::memcpy(&a, g_scratchData.data() + offset, sizeof(a));
            std::memcpy(&b, vuData + offset, sizeof(b));
            if (a == b)
                continue;
            char field[48];
            std::snprintf(field, sizeof(field), "VUmem+0x%04X (routine 0x%04X)", offset,
                          ps2xgfx::g_lastVuJalr);
            reportField(startPc, field, a, b);
            ++reported;
        }
    }

    if (bad)
        ++g_verifyMismatched;
    if (badNonFlag)
        ++g_verifyMismatchedNonFlag;
    if ((g_verifyChecked % 20000ull) == 0ull)
    {
        std::fprintf(stderr,
                     "[vurecomp-verify] checked=%llu mismatched=%llu (flags-only=%llu nonFlag=%llu)"
                     " kick-compared=%llu kick-mismatched=%llu\n",
                     (unsigned long long)g_verifyChecked, (unsigned long long)g_verifyMismatched,
                     (unsigned long long)(g_verifyMismatched - g_verifyMismatchedNonFlag),
                     (unsigned long long)g_verifyMismatchedNonFlag,
                     (unsigned long long)g_verifyKickCompared, (unsigned long long)g_verifyKickMismatched);
    }
}
