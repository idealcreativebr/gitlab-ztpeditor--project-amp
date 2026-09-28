#ifndef PS2_VU1_DETAIL_H
#define PS2_VU1_DETAIL_H

#include "runtime/ps2_vu1.h"

#include <cstdint>
#include <emmintrin.h>
#include <cstring>

// Instruction field extraction helpers
static inline uint8_t DEST(uint32_t i) { return (uint8_t)((i >> 21) & 0xF); }
static inline uint8_t FT(uint32_t i) { return (uint8_t)((i >> 16) & 0x1F); }
static inline uint8_t FS(uint32_t i) { return (uint8_t)((i >> 11) & 0x1F); }
static inline uint8_t FD(uint32_t i) { return (uint8_t)((i >> 6) & 0x1F); }
static inline uint8_t BC(uint32_t i) { return (uint8_t)(i & 0x3); }

// Lower instruction field helpers
static inline uint8_t LIT(uint32_t i) { return (uint8_t)((i >> 16) & 0x1F); }
static inline uint8_t LIS(uint32_t i) { return (uint8_t)((i >> 11) & 0x1F); }
static inline uint8_t LID(uint32_t i) { return (uint8_t)((i >> 6) & 0x1F); }
static inline uint8_t VIT(uint32_t i) { return (uint8_t)((i >> 16) & 0xF); }
static inline uint8_t VIS(uint32_t i) { return (uint8_t)((i >> 11) & 0xF); }
static inline uint8_t VID(uint32_t i) { return (uint8_t)((i >> 6) & 0xF); }
static inline int16_t IMM11(uint32_t i) { return (int16_t)(int32_t)((int32_t)(i << 21) >> 21); }
static inline int16_t IMM15(uint32_t i)
{
    uint32_t lo11 = i & 0x7FF;
    uint32_t hi4 = (i >> 21) & 0xF;
    uint32_t raw = (hi4 << 11) | lo11;
    return (int16_t)(int32_t)((int32_t)(raw << 17) >> 17);
}

// ---------------------------------------------------------------------------------------------
// The per-lane helpers, defined here rather than in ps2_vu1_core.cpp so that execUpper and
// execLower can inline them.
//
// Session 12's ETW profile (Amplitude/etw_profile.ps1) measured these as standalone entries in the
// guest thread's exclusive time at the title screen: normalizeOperand 7.03%, applyDest 2.18%,
// microAddressMask 0.62% - 9.8% of the whole thread spent in four functions that are each a
// handful of instructions. The reason is structural, not algorithmic: they are DEFINED in
// ps2_vu1_core.cpp and CALLED from ps2_vu1_upper.cpp / ps2_vu1_lower.cpp (30 + 24 + 12 call
// sites), the build is RelWithDebInfo without /GL, and a cross-translation-unit call cannot be
// inlined without LTCG. `microAddressMask` is one ternary reached through a call instruction.
//
// Definitions live here; the declarations in ps2_vu1.h are untouched, so only the four VU
// translation units rebuild rather than all 417 unity batches.
// ---------------------------------------------------------------------------------------------

inline float VU1Interpreter::normalizeOperand(float value) const
{
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t exponent = (bits >> 23) & 0xFFu;
    if (exponent == 0u)
    {
        bits &= 0x80000000u;
    }
    else if (exponent == 0xFFu)
    {
        bits = (bits & 0x80000000u) | 0x7F7FFFFFu;
    }
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

inline void VU1Interpreter::applyDest(float *dst, const float *result, uint8_t dest)
{
    if (dest & 0x8u)
        dst[0] = result[0];
    if (dest & 0x4u)
        dst[1] = result[1];
    if (dest & 0x2u)
        dst[2] = result[2];
    if (dest & 0x1u)
        dst[3] = result[3];
}

inline void VU1Interpreter::applyDestAcc(const float *result, uint8_t dest)
{
    applyDest(m_state.acc, result, dest);
}

inline uint32_t VU1Interpreter::microAddressMask() const
{
    return m_unit == Unit::VU1 ? 0x3FFFu : 0x0FFFu;
}

// Every one of the twelve call sites passes execUpper's already-normalised operand array, and
// normalizeOperand is idempotent - a flushed denormal has exponent 0 and maps to itself, a clamped
// infinity has exponent 0xFE and passes straight through - so normalising again was pure work on
// the broadcast FMAC family, which is the most common one in this microcode (session 10, #71).
inline float VU1Interpreter::broadcast(const float *vf, uint8_t bc)
{
    return vf[bc & 3u];
}

// A PS2 float is not an IEEE float: denormals flush to zero and infinity/NaN clamp to
// +-FLT_MAX. VU1Interpreter::normalizeOperand does that one lane at a time, and execUpper
// needs it for twelve lanes - VS, VT and ACC - before it has even looked at the opcode, which
// measured at 37.9 ns (~163 cycles) per instruction pair overall. The rule is branch-free, so
// four lanes at a time costs about what one used to.
//
// SSE2 only (guaranteed on x64, and the project sets no /arch): the select is and/andnot/or
// rather than _mm_blendv_epi8.
inline void normalizeOperandQuad(const float *source, float *destination)
{
    const __m128i bits = _mm_loadu_si128(reinterpret_cast<const __m128i *>(source));
    const __m128i sign = _mm_and_si128(bits, _mm_set1_epi32(static_cast<int>(0x80000000u)));
    const __m128i exponent = _mm_and_si128(_mm_srli_epi32(bits, 23), _mm_set1_epi32(0xFF));
    const __m128i isDenormal = _mm_cmpeq_epi32(exponent, _mm_setzero_si128());
    const __m128i isSpecial = _mm_cmpeq_epi32(exponent, _mm_set1_epi32(0xFF));
    const __m128i clamped = _mm_or_si128(sign, _mm_set1_epi32(0x7F7FFFFF));
    __m128i out = _mm_or_si128(_mm_and_si128(isDenormal, sign),
                               _mm_andnot_si128(isDenormal, bits));
    out = _mm_or_si128(_mm_and_si128(isSpecial, clamped), _mm_andnot_si128(isSpecial, out));
    _mm_storeu_si128(reinterpret_cast<__m128i *>(destination), out);
}

#endif
