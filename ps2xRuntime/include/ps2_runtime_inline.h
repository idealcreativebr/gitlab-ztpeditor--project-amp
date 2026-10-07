#pragma once

// Session 33: the hot halves of the EE checkpoint and of guest call dispatch, inline in the
// generated code. Every loop back-edge (eeCheckpointDue) and every JAL/JALR the recompiler could not
// resolve inside its own function (dispatchGuestBranch) used to be an out-of-line call into
// ps2_runtime.cpp, which RelWithDebInfo never inlines across (no /GL) - ~13% of the EE thread in an
// uncapped run went to the calls and the helpers they called in turn (checkpointDue, the function
// table lookup, pushDispatchPc, isStopRequested). The decisions are the same, in the same order, with
// the same EE cycles charged; the rare cases still go out of line.
//
// Included from the end of runtime/ee_scheduler.h, which ps2_runtime.h includes at its own end, so
// both classes are complete here whichever of the two headers a file includes first.

#include "ps2_runtime.h"
#include "runtime/ee_scheduler.h"

inline bool PS2Runtime::eeCheckpointDue(uint32_t cycles) noexcept
{
    if (m_eeScheduler->checkpointDue(cycles))
        return eeCheckpointFired();
    return false;
}

PS2_ALWAYS_INLINE bool PS2Runtime::dispatchGuestBranch(uint8_t *rdram,
                                                       R5900Context *ctx,
                                                       uint32_t targetPc,
                                                       uint32_t sourcePc,
                                                       uint32_t fallthroughPc,
                                                       GuestBranchKind kind,
                                                       const char *debugName)
{
    // Calls only (the generated code passes kind as a constant, so this folds away): jumps are
    // unwinds to the scheduler and stay out of line.
    if ((kind != GuestBranchKind::DirectCall && kind != GuestBranchKind::IndirectCall) || !g_ps2DispatchFastPath)
        return dispatchGuestBranchSlow(rdram, ctx, targetPc, sourcePc, fallthroughPc, kind, debugName);

    ctx->pc = targetPc;

    // Every inter-function transfer is also a deterministic EE safe point.
    if (m_eeScheduler->checkpointDue(EeScheduler::kGuestDispatchCycles))
    {
        eeCheckpointFired();
        return false;
    }

    RecompiledFunction targetFn = nullptr;
    if ((targetPc & 3u) == 0u && targetPc >= g_ps2RecompiledFunctionTableBase &&
        targetPc < g_ps2RecompiledFunctionTableEnd)
    {
        const uint32_t slot = (targetPc - g_ps2RecompiledFunctionTableBase) >> 2;
        if (slot < g_ps2RecompiledFunctionTableSlotCount)
            targetFn = g_ps2RecompiledFunctionTable[slot];
    }
    if (targetFn == nullptr)
        return dispatchMissingCall(rdram, ctx, targetPc, sourcePc, fallthroughPc, kind, debugName);

    Ps2DispatchHistory &history = g_ps2DispatchHistory; // crash-report history
    history.pcs[history.next] = targetPc;
    history.next = (history.next + 1u) & 63u;
    if (history.next == 0u)
        history.wrapped = true;

    const uint32_t entryPc = targetPc;
    const uint64_t suspendSerialBefore = g_ps2GuestSuspendSerial;
    targetFn(rdram, ctx, this);

    if (g_ps2GuestSuspendSerial != suspendSerialBefore)
    {
        // Something below hit an EE safe point: the whole subtree was abandoned and ctx->pc is where
        // the scheduler resumes. Propagate the unwind untouched (session 9).
        noteCalleeSuspended(ctx, targetPc, sourcePc, entryPc, fallthroughPc, kind, debugName);
        return false;
    }

    if (m_stopRequested.load(std::memory_order_relaxed) || ctx->pc == 0u)
    {
        ++g_ps2GuestSuspendSerial;
        return false;
    }

    // A callee that never touched ctx->pc (a stub, or a function that fell off its end) returned.
    if (ctx->pc == entryPc)
        ctx->pc = fallthroughPc;
    if (ctx->pc == fallthroughPc)
        return true;

    ++g_ps2GuestSuspendSerial;
    return false;
}
