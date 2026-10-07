#ifndef PS2_VU1_RECOMP_H
#define PS2_VU1_RECOMP_H

// Recompiled VU1 microprograms.
//
// The VU1 interpreter spends most of its time emulating write latencies the microcode barely uses
// - 0.54% of 1.26 billion instruction pairs actually stalled (notes #54). The microcode is static,
// so `Amplitude/tools/vu_recomp.py` makes those decisions once, ahead of time, and emits straight
// C++ per overlay: no per-instruction decode, no ready-cycle scan, no write queue, no pipeline
// commit on pairs that cannot need one.
//
// The generated code calls the interpreter's own `execUpper` / `execLower`, so the arithmetic is
// identical by construction; what changes is only *when* results are committed:
//
//   * VF, VI, ACC and VU-memory stores commit at once. The interpreter interlocks all of them -
//     it advances the clock until a pending write has landed before a pair that reads it runs -
//     so the queue can only ever change the cycle count, never a value. Write-after-write is
//     resolved by sequence number, which is program order, which is what immediate commit gives.
//   * MAC, status and CLIP are *not* interlocked, so a reader within four cycles must see the
//     older value. The generator decides per pair (`m_rcImmediateFlags`) and leaves the rest on
//     the interpreter's flag pipeline.
//   * Q and P keep the interpreter's pipelines untouched; `tick()` commits them at the right
//     cycle and costs nothing while they are idle.
//   * The two pair-local "reads the pre-write value" cases are emitted explicitly: the upper/lower
//     shadow register, and a branch reading a VI written by the pair before it.
//
// Dispatch is per overlay. `VU1RecompRegistry` hashes each known overlay's bytes where they are
// meant to be loaded whenever the VU1 code generation changes, and builds a pair-indexed owner
// table. Anything unmatched - a new overlay, patched microcode, VU0 - simply runs on the
// interpreter, which stays the reference.

#include "runtime/ps2_vu1.h"
#include "runtime/ps2_memory.h"
#include "runtime/ps2_gfx_census.h"
#include "runtime/gs/gs_frontend.h"
#include "ps2_vu1_detail.h" // the inline per-lane helpers: `immediateI` below calls normalizeOperand
#include "ps2_vu1_upper_inline.h" // execUpper's body, so `upper()` below folds its constant instr
#include "ps2_vu1_lower_inline.h" // likewise execLower for `lower()`

#include <cstdint>
#include <cstring>

// The native overlays are single functions of 20k+ instructions, past the size where MSVC stops
// honouring plain `inline`: the one-load accessors below were real calls (kickHit 38 of them in
// nat_31F0 alone, session 18). Force them.
#if defined(_MSC_VER)
#define VUA_FORCEINLINE __forceinline
#else
#define VUA_FORCEINLINE inline __attribute__((always_inline))
#endif

enum class VuExit : uint8_t
{
    Ended = 0,   // the program hit its E bit; the caller flushes and returns
    Exited,      // the PC left this overlay; re-dispatch
    Budget,      // out of cycles; the caller resumes on the interpreter
    Bail,        // something the generator does not cover; the interpreter takes over
};

using VuProgramFn = VuExit (*)(VU1Interpreter &vu, uint64_t budgetEnd);

struct VuOverlay
{
    // Set when any pair in the overlay carries a D or T instruction bit. Amplitude writes
    // FBRST = 0x404, which enables VU1's D-bit stop, but not one of its 1,342 pairs actually sets
    // that bit - so the enable is inert here, and it is the microcode, not the register, that
    // decides whether a stop is possible.
    static constexpr uint32_t kHasStopBits = 1u;
    // Native overlays only: no VU memory access, no XGKICK/XTOP, no indirect jump - so the same
    // function can run a VU0 microprogram (4 KB code and data) as well. Amplitude's one VCALLMS
    // target, 0x0AB0, is such an overlay: the ELF lists it among the VU1 ones (session 16).
    static constexpr uint32_t kVu0Safe = 2u;

    uint32_t vuAddress;   // byte address in VU1 micro memory
    uint32_t byteSize;    // how much of the image this overlay owns
    uint64_t hash;        // FNV-1a over those bytes as the generator saw them
    uint32_t traits;
    VuProgramFn fn;
    const char *name;
};

// Defined by the generated files: vu_emit.py's (execUpper/execLower per instruction) and
// vu_native.py's (native SIMD, ps2_vu1_native.h). PS2X_VU_NATIVE picks one at run time.
extern const VuOverlay g_vuOverlays[];
extern const unsigned g_vuOverlayCount;
extern const VuOverlay g_vuNativeOverlays[];
extern const unsigned g_vuNativeOverlayCount;
// Status bits the native overlays leave stale - the MAC-derived sticky bits, when no instruction in
// the microcode can read them (vu_native.py mac_elision_allowed; session 33). 0 = none.
extern const uint32_t g_vuNativeStatusIgnore;

// TEMP diag counters for the native overlays, printed with PS2X_VU_RECOMP_STATS.
extern uint64_t g_vuNativeFmacSlow;
extern uint64_t g_vuNativeSyncs;
extern bool g_vuTraceArmed; // TEMP debug, see VU1RecompAccess::traceOld
// PS2X_VU_KICKGUARD: 1 (default) = a store syncs PATH1 only if it lands where the in-flight
// packet has still to read; 0 = every store syncs while a kick is in flight (session 16's rule);
// 2 = never (the positive control for the verify's packet comparison - NOT correct).
extern int g_vuKickGuardMode;

// fmacSlow's operation kinds.
enum VuFmacKind : uint32_t
{
    kVuFmacAdd = 0, // s + t
    kVuFmacSub,     // s - t
    kVuFmacMul,     // s * t
    kVuFmacMadd,    // a + s * t
    kVuFmacMsub,    // a - s * t
};

// The one place generated code touches the interpreter's internals.
struct VU1RecompAccess
{
    // One pair retired. The interpreter would stall here when a read had to wait for a write, but
    // every such write has already landed, so only the resources it does *not* interlock - the
    // flag pipeline, Q and P - can still have work queued, and PATH1 still needs its cycle.
    static inline void tick(VU1Interpreter &vu)
    {
        ++ps2xgfx::g_census.vuInstructions; // TEMP diag, matching the interpreter's counters
        ++ps2xgfx::g_census.vuCycles;       // TEMP diag
        ++vu.m_cycle;
        vu.m_state.cycles = vu.m_cycle;
        if (vu.m_cycle >= vu.m_pipelineReadyMin)
            vu.commitReadyPipelines();
        if (vu.m_xgkick.active)
            vu.progressXgkick();
    }

    static inline void upper(VU1Interpreter &vu, uint32_t instr)
    {
        vu.execUpper(instr);
    }

    static inline void lower(VU1Interpreter &vu, uint32_t instr, uint32_t upperInstr)
    {
        vu.execLower(instr, vu.m_activeVuData, vu.m_activeVuDataSize,
                     *vu.m_activeGs, vu.m_activeMemory, upperInstr);
    }

    // The lower word reads the register the upper word writes (or writes the same one), so it has
    // to see the value from before the upper ran. Same dance as the interpreter's
    // `upperVfShadowReg` path.
    static inline void pairShadow(VU1Interpreter &vu, uint32_t upperInstr, uint32_t lowerInstr,
                                  unsigned shadowReg)
    {
        float oldVf[4];
        float upperVf[4];
        std::memcpy(oldVf, vu.m_state.vf[shadowReg], sizeof(oldVf));
        vu.execUpper(upperInstr);
        std::memcpy(upperVf, vu.m_state.vf[shadowReg], sizeof(upperVf));
        std::memcpy(vu.m_state.vf[shadowReg], oldVf, sizeof(oldVf));
        lower(vu, lowerInstr, upperInstr);
        std::memcpy(vu.m_state.vf[shadowReg], upperVf, sizeof(upperVf));
    }

    static inline void setI(VU1Interpreter &vu, uint32_t bits)
    {
        float immediate = 0.0f;
        std::memcpy(&immediate, &bits, sizeof(immediate));
        vu.m_state.i = vu.normalizeOperand(immediate);
    }

    static inline void immediateFlags(VU1Interpreter &vu, bool on) { vu.m_rcImmediateFlags = on; }

    static inline void setPc(VU1Interpreter &vu, uint32_t pc) { vu.m_state.pc = pc; }
    static inline uint32_t pc(const VU1Interpreter &vu) { return vu.m_state.pc; }

    static inline void fixVf0(VU1Interpreter &vu)
    {
        vu.m_state.vf[0][0] = 0.0f;
        vu.m_state.vf[0][1] = 0.0f;
        vu.m_state.vf[0][2] = 0.0f;
        vu.m_state.vf[0][3] = 1.0f;
    }

    static inline void fixVi0(VU1Interpreter &vu) { vu.m_state.vi[0] = 0; }

    // A branch in the next pair reads the VI value from before this pair wrote it.
    static inline int32_t viValue(const VU1Interpreter &vu, unsigned reg) { return vu.m_state.vi[reg]; }

    static inline void armBranchBackup(VU1Interpreter &vu, unsigned reg, int32_t oldValue)
    {
        vu.m_viBranchBackupValue = oldValue;
        vu.m_viBranchBackupReg = static_cast<uint8_t>(reg);
        vu.m_viBranchBackupValid = true;
    }

    static inline void clearBranchBackup(VU1Interpreter &vu) { vu.m_viBranchBackupValid = false; }

    static inline bool branchTaken(VU1Interpreter &vu)
    {
        const bool taken = vu.m_state.branchPending;
        vu.m_state.branchPending = false;
        vu.m_state.branchDelay = 0;
        return taken;
    }

    static inline uint32_t branchTarget(const VU1Interpreter &vu) { return vu.m_state.branchTarget; }

    static VUA_FORCEINLINE bool stopped(const VU1Interpreter &vu) { return vu.m_stopRequested; }
    static VUA_FORCEINLINE uint64_t cycle(const VU1Interpreter &vu) { return vu.m_cycle; }

    // --- natively compiled overlays (ps2_vu1_native.h, generated/ps2_vu1_native.cpp) ------------
    // They keep VF/VI/ACC and the flags in locals and run a lazy clock; these are the few places
    // where that state meets the interpreter's.
    static VUA_FORCEINLINE VU1State &state(VU1Interpreter &vu) { return vu.m_state; }
    static VUA_FORCEINLINE uint8_t *vuData(VU1Interpreter &vu) { return vu.m_activeVuData; }
    static VUA_FORCEINLINE uint32_t vuDataSize(const VU1Interpreter &vu) { return vu.m_activeVuDataSize; }
    static VUA_FORCEINLINE uint64_t readyMin(const VU1Interpreter &vu) { return vu.m_pipelineReadyMin; }
    static VUA_FORCEINLINE bool kicking(const VU1Interpreter &vu) { return vu.m_xgkick.active; }
    static VUA_FORCEINLINE bool flagsQueued(const VU1Interpreter &vu) { return (vu.m_pipelineLive & VU1Interpreter::kPipeFlag) != 0u; }
    static VUA_FORCEINLINE uint32_t &workingClip(VU1Interpreter &vu) { return vu.m_workingClip; }
    // A VF/VI/ACC write or a VU-memory store the interpreter left queued would land in VU1State
    // behind the locals' back. Native code declines such an entry; it does not happen in practice
    // (the interpreter only runs VU1 microcode the generated tables do not cover).
    static VUA_FORCEINLINE bool dataPipesLive(const VU1Interpreter &vu)
    {
        return (vu.m_pipelineLive & (VU1Interpreter::kPipeStore | VU1Interpreter::kPipeVf |
                                     VU1Interpreter::kPipeVi | VU1Interpreter::kPipeAcc)) != 0u;
    }

    // THE STORE GUARD (session 18). PATH1 copies an XGKICK packet out of VU memory while the program
    // keeps running, so a store has to bring PATH1 up to date first - but only a store into the part
    // of the packet not yet copied can change what it sends. The generated code used to sync before
    // EVERY store while a kick was in flight (four per vertex in 0x31F0's transform loop, which
    // writes the other half of a double buffer); now it asks this. `address` is the store's
    // qword-aligned VU byte address. The guard is conservative: it only shrinks at a sync.
    static VUA_FORCEINLINE bool kickHit(const VU1Interpreter &vu, uint32_t address)
    {
        const VU1Interpreter::XgkickPipeline &k = vu.m_xgkick;
        if (!k.active)
            return false;
        if (g_vuKickGuardMode != 1)
            return g_vuKickGuardMode == 0;
        return ((address - k.guardStart) & 0x3FFFu) < k.guardLen;
    }
    // Recompute the guard from PATH1's parse state and the GIFtags still in VU memory. After every
    // sync, every kick, every overlay entry, and every store that hit the guard (it may have
    // rewritten a tag the walk read).
    static void kickGuardUpdate(VU1Interpreter &vu);

    // Q without the interpreter's queueQ (session 18). DIV/SQRT/RSQRT used to sync the clock and
    // call queueQ out of line; the entry only needs the ABSOLUTE cycle it lands at, so it can be
    // written directly - unless an older one is still due by now, which must commit first.
    static VUA_FORCEINLINE bool fdivDue(const VU1Interpreter &vu, uint64_t cycle)
    {
        return vu.m_fdiv.valid && vu.m_fdiv.readyCycle <= cycle;
    }
    // `normalized` has had normalizeResult's rule applied (vun::Ns).
    static VUA_FORCEINLINE void setFdiv(VU1Interpreter &vu, float normalized, uint64_t readyCycle, uint32_t statusDi)
    {
        vu.m_fdiv.valid = true;
        vu.m_fdiv.readyCycle = readyCycle;
        vu.notePipelineReady(readyCycle);
        vu.m_fdiv.value = normalized;
        vu.m_fdiv.statusDi = statusDi & 0x30u;
        vu.m_pipelineLive |= VU1Interpreter::kPipeFdiv;
    }
    // A Q or flag read with only the FDIV entry live and due: commit it here, exactly as
    // commitReadyPipelines would (Q, then D/I into status - the caller applies the returned bits
    // to its status locals), instead of a full sync. PATH1 simply catches up at the next sync.
    static VUA_FORCEINLINE bool fdivOnlyDue(const VU1Interpreter &vu, uint64_t cycle)
    {
        return vu.m_pipelineLive == VU1Interpreter::kPipeFdiv && vu.m_fdiv.readyCycle <= cycle;
    }
    static VUA_FORCEINLINE uint32_t commitFdiv(VU1Interpreter &vu)
    {
        vu.m_state.q = vu.m_fdiv.value;
        const uint32_t di = vu.m_fdiv.statusDi & 0x30u;
        vu.m_fdiv = {};
        vu.m_pipelineLive = 0u;
        vu.m_pipelineReadyMin = VU1Interpreter::kNoPipelineWork;
        return di;
    }

    // Bring the interpreter's clock to `cycle`, doing what one tick() per pair would have done:
    // commit whatever the flag/Q/P pipelines have ready, and advance PATH1. Out of line.
    static void syncTo(VU1Interpreter &vu, uint64_t cycle);
    // flushPipelines() at a program end, with PATH1 drained in one call rather than a cycle at a time.
    static void drain(VU1Interpreter &vu);
    static void xgkickCycles(VU1Interpreter &vu, uint64_t cycles);
    // The interpreter's own queueing, for a pair the flag schedule could not commit at once. The
    // clock must already be synced (the queue entry records m_cycle). `mac` is in VU1State layout.
    static void queueFmacFlags(VU1Interpreter &vu, uint32_t mac, uint32_t dest, uint32_t extraSticky);
    static void queueClipFlags(VU1Interpreter &vu, uint32_t judgement);
    static void queueFcsetFlags(VU1Interpreter &vu, uint32_t value);
    static void queueQ(VU1Interpreter &vu, float value, uint32_t latency, uint32_t statusDi);
    static void kick(VU1Interpreter &vu, uint32_t qwordAddress);
    // The exact per-lane path of normalizeFmacResult + calculateFmacProductSticky, for an FMAC
    // whose fast-path test failed. Operands are the NORMALISED ones the instruction read (t already
    // broadcast), r the float result. Returns the final value; `mac` and `productMac` come back in
    // SSE lane order, like the native code's locals. Defined in ps2_vu1_core.cpp beside the
    // functions it transcribes.
    static __m128 fmacSlow(const VU1Interpreter &vu, uint32_t kind, __m128 acc, __m128 s, __m128 t,
                           __m128 r, uint32_t dest, uint32_t &mac, uint32_t &productMac);

    // TEMP debug (session 16): PS2X_VU_TRACE_DIFF=1 with PS2X_VU_RECOMP_VERIFY runs every sampled
    // program through BOTH the native and the call-per-instruction overlays - same start state,
    // same no-stall timing - snapshotting the architectural state after every pair, and reports
    // the first pair where they differ. Needs a build whose generated files were emitted with
    // tracing (vu_native.py --debug 3, VU_EMIT_TRACE=1 for vu_recomp.py --emit).
    static void traceOld(VU1Interpreter &vu, uint32_t pc);
    static VU1State *traceNative(VU1Interpreter &vu, uint32_t pc);

    // --- driver, called from VU1Interpreter::run ------------------------------------------
    static bool tryRun(VU1Interpreter &vu, const uint8_t *vuCode, uint32_t codeSize,
                       PS2Memory *memory, uint64_t budgetEnd, bool &programEnded);

    // PS2X_VU_RECOMP_VERIFY=1: run the compiled overlay over a copy of the whole interpreter and a
    // copy of VU data memory, let the interpreter run the same program for real, then compare
    // both. VU memory is part of the comparison because it is what XGKICK sends to the GS, so a
    // matching memory image plus matching kick addresses means matching output.
    static bool verifyEnabled();
    static void verifyBegin(VU1Interpreter &vu, const uint8_t *vuCode, uint32_t codeSize,
                            const uint8_t *vuData, uint32_t dataSize, PS2Memory *memory,
                            uint64_t budgetEnd);
    static void verifyEnd(VU1Interpreter &vu, const uint8_t *vuData, uint32_t dataSize,
                          uint32_t startPc);
};

#endif
