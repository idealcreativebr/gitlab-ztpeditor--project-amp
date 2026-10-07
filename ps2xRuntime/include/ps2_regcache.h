#pragma once

// Session 33: a write-through cache of the guest GPRs in C++ locals, for generated functions.
//
// The generated code reads and writes guest registers through GPR_* / SET_GPR_* (ps2_runtime_macros.h),
// which go to ctx->r[] in memory. ctx is a pointer and guest stores go through rdram, so the compiler
// had to assume every guest store might change ctx - each register was re-read from memory after it,
// and nothing guest-side could live in a host register. Here each register's low 64 bits live in a
// local (_rcN) for the whole function:
//   * reads come from the local;
//   * writes go to the local AND to ctx (write-through), so ctx is always current for anything that
//     reads it - the runtime, a syscall, the scheduler at an unwind, a trace, a crash report;
//   * after anything that may WRITE ctx's registers - a guest call (dispatchGuestBranch), a syscall, a
//     stub, a [patches] hook - the generated code says PS2RC_RELOAD() and the locals are re-read;
//   * the upper 64 bits (lq/sq, MMI) stay in ctx: GPR_VEC reads ctx, SET_GPR_VEC writes both.
// The compiler drops the loads of registers a function never reads. Included by generated files only,
// after every other header (the runtime's own code keeps the memory form).

#include "ps2_runtime_macros.h"

static PS2_ALWAYS_INLINE uint64_t Ps2RcLoad(const R5900Context *ctx, int reg)
{
    uint64_t value;
    std::memcpy(&value, &ctx->r[reg], sizeof(value));
    return value;
}

#define PS2RC_REGS(X) X(1) X(2) X(3) X(4) X(5) X(6) X(7) X(8) X(9) X(10) X(11) X(12) X(13) X(14) X(15) X(16) \
    X(17) X(18) X(19) X(20) X(21) X(22) X(23) X(24) X(25) X(26) X(27) X(28) X(29) X(30) X(31)
#define PS2RC_DECLARE_ONE(n) uint64_t _rc##n = Ps2RcLoad(ctx, n);
#define PS2RC_LOAD_ONE(n) _rc##n = Ps2RcLoad(ctx, n);
// _rc0 is $zero: never assigned (every SET_GPR_* skips register 0), so it folds to 0.
#define PS2RC_ENTER() \
    uint64_t _rc0 = 0; \
    PS2RC_REGS(PS2RC_DECLARE_ONE)
#define PS2RC_RELOAD() \
    do                 \
    {                  \
        PS2RC_REGS(PS2RC_LOAD_ONE) \
    } while (0)

#undef GPR_U32
#undef GPR_S32
#undef GPR_U64
#undef GPR_S64
#undef SET_GPR_U32
#undef SET_GPR_S32
#undef SET_GPR_U64
#undef SET_GPR_S64
#undef SET_GPR_VEC

#define GPR_U32(ctx_ptr, reg_idx) (static_cast<uint32_t>(_rc##reg_idx))
#define GPR_S32(ctx_ptr, reg_idx) (static_cast<int32_t>(static_cast<uint32_t>(_rc##reg_idx)))
#define GPR_U64(ctx_ptr, reg_idx) (_rc##reg_idx)
#define GPR_S64(ctx_ptr, reg_idx) (static_cast<int64_t>(_rc##reg_idx))

#define SET_GPR_U64(ctx_ptr, reg_idx, val)                               \
    do                                                                   \
    {                                                                    \
        if ((reg_idx) != 0)                                              \
        {                                                                \
            const uint64_t _rcValue = static_cast<uint64_t>(val);        \
            _rc##reg_idx = _rcValue;                                     \
            std::memcpy(&(ctx_ptr)->r[reg_idx], &_rcValue, sizeof(_rcValue)); \
        }                                                                \
    } while (0)
#define SET_GPR_S64(ctx_ptr, reg_idx, val) SET_GPR_U64(ctx_ptr, reg_idx, val)
#define SET_GPR_S32(ctx_ptr, reg_idx, val) \
    SET_GPR_U64(ctx_ptr, reg_idx, static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(val))))
#define SET_GPR_U32(ctx_ptr, reg_idx, val) SET_GPR_S32(ctx_ptr, reg_idx, val)

#define SET_GPR_VEC(ctx_ptr, reg_idx, val)                                         \
    do                                                                             \
    {                                                                              \
        if ((reg_idx) != 0)                                                        \
        {                                                                          \
            const __m128i _rcVector = (val);                                       \
            (ctx_ptr)->r[reg_idx] = _rcVector;                                     \
            _rc##reg_idx = static_cast<uint64_t>(_mm_cvtsi128_si64(_rcVector));    \
        }                                                                          \
    } while (0)
