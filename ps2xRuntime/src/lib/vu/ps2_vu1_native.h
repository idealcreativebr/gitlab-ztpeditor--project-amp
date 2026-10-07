#ifndef PS2_VU1_NATIVE_H
#define PS2_VU1_NATIVE_H

// Support for the NATIVELY compiled VU1 overlays (generated/ps2_vu1_native.cpp, written by
// Amplitude/tools/vu_native.py). Selected at run time with PS2X_VU_NATIVE (see ps2_vu1_recomp.cpp).
//
// The first recompiler (vu_emit.py) recovered the control flow but still ran every instruction
// through the interpreter's execUpper/execLower, its flag machinery and a per-pair tick. #105
// measured that cost as SEMANTICS, not dispatch, and session 16's profile put it at ~70% of the
// guest thread. This backend emits the semantics themselves:
//
//   * VF, VI and ACC live in C++ locals for the whole overlay and go back to VU1State only where
//     something outside the generated code can look (exits, and the rare exact-arithmetic path).
//   * The PS2 operand rule (denormal -> 0, Inf/NaN -> +-FLT_MAX) is applied once per WRITE into a
//     normalised shadow copy, and only where a later FMAC can read it (a liveness analysis in the
//     generator) - not once per operand per instruction.
//   * An FMAC computes its four lanes in SSE and asks one question: is every selected lane an
//     ordinary float, or a zero that is provably exact? If so its flags are just signs and zeros
//     and the value is final - which is what the interpreter's own fast path concludes. Anything
//     else (overflow, underflow, a zero that cancellation may have produced) goes to fmacSlow,
//     a transcription of the interpreter's long-double path.
//   * MAC/status/CLIP are kept in locals too. Status is never rebuilt per FMAC: MAC is recorded,
//     and the sticky bits are an OR over every MAC since the last sync, because "some lane of
//     some FMAC had flag X" is exactly what the sticky bit means.
//   * The clock is lazy. A pair still costs one cycle, but the interpreter's pipelines (flags
//     that must be queued, Q, P) and PATH1 are only brought up to date where something can
//     observe them: before a flag or Q read, before a store while a kick is in flight, before
//     anything is queued, and at every exit. PATH1 then advances in bulk instead of per cycle.
//
// Everything here must produce the interpreter's result bit for bit; PS2X_VU_RECOMP_VERIFY
// compares the whole VU state and data memory against it after every sampled program.

#include "ps2_vu1_recomp.h"
#include "runtime/ps2_gfx_census.h" // PS2X_VU_COUNT

#include <smmintrin.h> // SSE4.1: blendps, blendvps, pextrd. Every x64 CPU since 2008.
#include <cmath>
#include <cstring>
#include <limits>

namespace vun
{
    // dest numbers lanes x=8 y=4 z=2 w=1; SSE numbers them x=1 y=2 z=4 w=8 (movemask, blend).
    constexpr int sseLanes(uint32_t dest)
    {
        return static_cast<int>(((dest >> 3) & 1u) | ((dest >> 1) & 2u) | ((dest << 1) & 4u) | ((dest << 3) & 8u));
    }

    template <int Lanes>
    __forceinline __m128 blend(__m128 old, __m128 value)
    {
        if constexpr (Lanes == 0xF)
            return value;
        else if constexpr (Lanes == 0)
            return old;
        else
            return _mm_blend_ps(old, value, Lanes);
    }

    template <int Lane>
    __forceinline __m128 bc(__m128 v)
    {
        return _mm_shuffle_ps(v, v, _MM_SHUFFLE(Lane, Lane, Lane, Lane));
    }

    template <int Lane>
    __forceinline float lane(__m128 v)
    {
        return _mm_cvtss_f32(bc<Lane>(v));
    }

    template <int Lane>
    __forceinline uint32_t laneBits(__m128 v)
    {
        return static_cast<uint32_t>(_mm_extract_epi32(_mm_castps_si128(v), Lane));
    }

    __forceinline __m128 f32(uint32_t bits)
    {
        return _mm_castsi128_ps(_mm_set1_epi32(static_cast<int>(bits)));
    }

    // VF00 is hard-wired to (0, 0, 0, 1).
    __forceinline __m128 vf0() { return _mm_setr_ps(0.0f, 0.0f, 0.0f, 1.0f); }

    // The PS2 operand rule on four lanes: exponent 0 -> signed zero, exponent 255 -> signed
    // FLT_MAX. Same answer as VU1Interpreter::normalizeOperand lane by lane.
    __forceinline __m128 N(__m128 v)
    {
        const __m128i bits = _mm_castps_si128(v);
        const __m128i exponent = _mm_and_si128(bits, _mm_set1_epi32(0x7F800000));
        const __m128i tiny = _mm_cmpeq_epi32(exponent, _mm_setzero_si128());
        const __m128i huge = _mm_cmpeq_epi32(exponent, _mm_set1_epi32(0x7F800000));
        const __m128i flushed = _mm_andnot_si128(_mm_and_si128(tiny, _mm_set1_epi32(0x7FFFFFFF)), bits);
        const __m128i clamped = _mm_or_si128(_mm_and_si128(bits, _mm_set1_epi32(static_cast<int>(0x80000000u))),
                                             _mm_set1_epi32(0x7F7FFFFF));
        return _mm_castsi128_ps(_mm_blendv_epi8(flushed, clamped, huge));
    }

    __forceinline float Ns(float value)
    {
        return _mm_cvtss_f32(N(_mm_set_ss(value)));
    }

    // Lanes whose exponent is outside [2, 0xFD] - the interpreter's "ordinary float" window
    // (fmacFlagsAreSignOnly). |v| + 0x7F000000 lands below 0xFE000000 (signed) exactly when
    // |v| is in [0x01000000, 0x7EFFFFFF].
    __forceinline __m128i irregular(__m128 v)
    {
        const __m128i magnitude = _mm_and_si128(_mm_castps_si128(v), _mm_set1_epi32(0x7FFFFFFF));
        return _mm_cmpgt_epi32(_mm_add_epi32(magnitude, _mm_set1_epi32(0x7F000000)),
                               _mm_set1_epi32(static_cast<int>(0xFDFFFFFFu)));
    }

    __forceinline __m128i isZero(__m128 v)
    {
        // +-0 only: a denormal is not equal to zero without DAZ, and nothing here sets DAZ.
        return _mm_castps_si128(_mm_cmpeq_ps(v, _mm_setzero_ps()));
    }

    __forceinline uint32_t mask(__m128i m) { return static_cast<uint32_t>(_mm_movemask_ps(_mm_castsi128_ps(m))); }

    // MAC in SSE lane order: nibble 0 = Z lanes, 1 = S, 2 = U, 3 = O, lane x = bit 0 of each.
    __forceinline uint32_t zsMac(__m128i zero, __m128 value)
    {
        return mask(zero) | (static_cast<uint32_t>(_mm_movemask_ps(value)) << 4);
    }

    // ADD/SUB family. The exact sum of two PS2-normalised floats is a multiple of 2^-149, so it
    // is exactly zero precisely when the float sum is - a zero result is always exact.
    template <int L>
    __forceinline bool addFlags(__m128 r, uint32_t &mac)
    {
        const __m128i zero = isZero(r);
        if (mask(_mm_andnot_si128(zero, irregular(r))) & L)
            return false;
        mac = zsMac(zero, r) & (L * 0x11u);
        return true;
    }

    // MUL family. A zero product is exact only when an operand is zero; otherwise it underflowed.
    template <int L>
    __forceinline bool mulFlags(__m128 r, __m128i zeroOperand, uint32_t &mac)
    {
        if (mask(_mm_andnot_si128(zeroOperand, irregular(r))) & L)
            return false;
        mac = zsMac(zeroOperand, r) & (L * 0x11u);
        return true;
    }

    // MADD/MSUB family: acc +- s*t. The product must be ordinary or an exact zero; the result may
    // be zero only when the product was exactly zero (then result == acc exactly), because
    // cancellation against a ROUNDED product can leave a non-zero exact value behind.
    template <int L>
    __forceinline bool maddFlags(__m128 r, __m128 p, __m128i zeroOperand, uint32_t &mac, uint32_t &productMac)
    {
        const __m128i zero = isZero(r);
        const __m128i badR = _mm_andnot_si128(_mm_and_si128(zero, zeroOperand), irregular(r));
        const __m128i badP = _mm_andnot_si128(zeroOperand, irregular(p));
        if (mask(_mm_or_si128(badR, badP)) & L)
            return false;
        mac = zsMac(zero, r) & (L * 0x11u);
        productMac = zsMac(zeroOperand, p) & (L * 0x11u);
        return true;
    }

    // Session 33: the special-value tests of addFlags / mulFlags / maddFlags without the MAC flags,
    // for FMACs whose flags nothing can read (vu_native.py mac_liveness).
    template <int L>
    __forceinline bool addFast(__m128 r)
    {
        return (mask(_mm_andnot_si128(isZero(r), irregular(r))) & L) == 0u;
    }
    template <int L>
    __forceinline bool mulFast(__m128 r, __m128i zeroOperand)
    {
        return (mask(_mm_andnot_si128(zeroOperand, irregular(r))) & L) == 0u;
    }
    template <int L>
    __forceinline bool maddFast(__m128 r, __m128 p, __m128i zeroOperand)
    {
        const __m128i badR = _mm_andnot_si128(_mm_and_si128(isZero(r), zeroOperand), irregular(r));
        const __m128i badP = _mm_andnot_si128(zeroOperand, irregular(p));
        return (mask(_mm_or_si128(badR, badP)) & L) == 0u;
    }

    __forceinline __m128i zeroOperand(__m128 s, __m128 t)
    {
        return _mm_or_si128(isZero(s), isZero(t));
    }

    // Status bits 0-3 from a MAC: "some selected lane had flag k".
    __forceinline uint32_t curOf(uint32_t mac)
    {
        return ((mac & 0x000Fu) != 0u ? 1u : 0u) | ((mac & 0x00F0u) != 0u ? 2u : 0u) |
               ((mac & 0x0F00u) != 0u ? 4u : 0u) | ((mac & 0xF000u) != 0u ? 8u : 0u);
    }

    // SSE lane order <-> the interpreter's MAC layout (lane x = bit 3 of each nibble). Reversing
    // the four bits of every nibble is its own inverse.
    __forceinline uint32_t macOrder(uint32_t mac)
    {
        mac = ((mac & 0x5555u) << 1) | ((mac >> 1) & 0x5555u);
        mac = ((mac & 0x3333u) << 2) | ((mac >> 2) & 0x3333u);
        return mac & 0xFFFFu;
    }

    // The FMAC flag state a generated overlay carries in locals, and its two conversions.
    //   mac     - MAC of the most recent FMAC, SSE lane order
    //   macOr   - OR of every MAC since the last sync (the sticky Z/S/U/O it contributes)
    //   prodOr  - OR of every product-sum's product flags since the last sync (extraSticky)
    //   base    - status bits 4-11 as of the last sync
    __forceinline uint32_t status(uint32_t mac, uint32_t macOr, uint32_t prodOr, uint32_t base)
    {
        return (base & 0xFF0u) | curOf(mac) | ((curOf(macOr) | curOf(prodOr)) << 6);
    }

    __forceinline void putFlags(VU1Interpreter &vu, uint32_t mac, uint32_t macOr, uint32_t prodOr,
                                uint32_t base, uint32_t clip, uint32_t workingClip)
    {
        VU1State &st = VU1RecompAccess::state(vu);
        st.mac = macOrder(mac);
        st.status = status(mac, macOr, prodOr, base);
        st.clip = clip;
        VU1RecompAccess::workingClip(vu) = workingClip;
    }

    __forceinline void getFlags(VU1Interpreter &vu, uint32_t &mac, uint32_t &macOr, uint32_t &prodOr,
                                uint32_t &base, uint32_t &clip, uint32_t &workingClip)
    {
        const VU1State &st = VU1RecompAccess::state(vu);
        mac = macOrder(st.mac);
        macOr = 0u;
        prodOr = 0u;
        base = st.status & 0xFF0u;
        clip = st.clip;
        workingClip = VU1RecompAccess::workingClip(vu);
    }


    // ITOFn: raw integer lanes -> float, then an exact power-of-two scale. cvtdq2ps rounds by
    // MXCSR exactly as static_cast<float> does (run() sets round-toward-zero for both).
    template <int Shift>
    __forceinline __m128 itof(__m128 raw)
    {
        const __m128 f = _mm_cvtepi32_ps(_mm_castps_si128(raw));
        if constexpr (Shift == 0)
            return f;
        else
            return _mm_mul_ps(f, _mm_set1_ps(1.0f / static_cast<float>(1 << Shift)));
    }

    // FTOIn: vuFloatToInt(value, 2^n) - truncate, saturating to INT32_MAX/INT32_MIN. Scaling by a
    // power of two is exact (or saturates at FLT_MAX under round-toward-zero), and cvttps2dq
    // already returns INT32_MIN for every out-of-range lane, so only the positive side needs a fix.
    template <int Shift>
    __forceinline __m128 ftoi(__m128 normalized)
    {
        __m128 f = normalized;
        if constexpr (Shift != 0)
            f = _mm_mul_ps(f, _mm_set1_ps(static_cast<float>(1 << Shift)));
        const __m128i truncated = _mm_cvttps_epi32(f);
        const __m128 positiveOverflow = _mm_cmpge_ps(f, _mm_set1_ps(2147483648.0f));
        return _mm_blendv_ps(_mm_castsi128_ps(truncated), f32(0x7FFFFFFFu), positiveOverflow);
    }

    // CLIP's six judgement bits from the RAW register bits, as execUpper computes them.
    __forceinline uint32_t clip(__m128 s, __m128 t)
    {
        const uint32_t wBits = laneBits<3>(t);
        const int32_t limit = (wBits & 0x7F800000u) != 0u ? static_cast<int32_t>(wBits & 0x7FFFFFFFu) : 0x007FFFFF;
        const __m128i bits = _mm_castps_si128(s);
        const __m128i limits = _mm_set1_epi32(limit);
        const __m128i plus = _mm_cmpgt_epi32(bits, limits);
        const __m128i minus = _mm_cmpgt_epi32(_mm_xor_si128(bits, _mm_set1_epi32(static_cast<int>(0x80000000u))), limits);
        return mask(_mm_unpacklo_epi32(plus, minus)) | ((mask(_mm_unpackhi_epi32(plus, minus)) & 3u) << 4);
    }

    // std::signbit compiles to a CRT import call (_fdsign) here; this is the same bit.
    __forceinline bool signBit(float value)
    {
        uint32_t bits;
        std::memcpy(&bits, &value, sizeof(bits));
        return (bits >> 31) != 0u;
    }

    // DIV / SQRT / RSQRT, transcribed from execLower (TEMP census counters included, so the
    // divide census still has its positive control). Each returns the value for queueQ, which
    // applies normalizeResult (idempotent, so the interpreter's double application is the same).
    __forceinline float div(float num, float den, uint32_t &statusDi)
    {
        PS2X_VU_COUNT(++ps2xgfx::g_census.vuDivTotal); // TEMP diag (session 15): positive control
        statusDi = 0u;
        float result = 0.0f;
        if (den == 0.0f)
        {
            PS2X_VU_COUNT(++ps2xgfx::g_census.vuDivZero); // TEMP diag (session 15)
            statusDi = num == 0.0f ? 0x10u : 0x20u;
            result = signBit(num) != signBit(den) ? -std::numeric_limits<float>::max()
                                                             : std::numeric_limits<float>::max();
        }
        else
        {
            result = num / den;
            if (result > 1.0e30f || result < -1.0e30f)
                PS2X_VU_COUNT(++ps2xgfx::g_census.vuDivHuge); // TEMP diag (session 15)
        }
        return result;
    }

    __forceinline float sqrtQ(float value, uint32_t &statusDi)
    {
        statusDi = value < 0.0f ? 0x10u : 0u;
        return std::sqrt(std::fabs(value));
    }

    __forceinline float rsqrt(float num, float radicand, uint32_t &statusDi)
    {
        const float den = std::sqrt(std::fabs(radicand));
        PS2X_VU_COUNT(++ps2xgfx::g_census.vuDivTotal); // TEMP diag (session 15): positive control
        statusDi = radicand < 0.0f ? 0x10u : 0u;
        float result = 0.0f;
        if (den != 0.0f)
        {
            result = num / den;
            if (result > 1.0e30f || result < -1.0e30f)
                PS2X_VU_COUNT(++ps2xgfx::g_census.vuDivHuge); // TEMP diag (session 15)
        }
        else
        {
            PS2X_VU_COUNT(++ps2xgfx::g_census.vuRsqrtZero); // TEMP diag (session 15)
            statusDi = num == 0.0f ? 0x10u : 0x20u;
            result = signBit(num) ? -std::numeric_limits<float>::max()
                                       : std::numeric_limits<float>::max();
        }
        return result;
    }

    // VU data memory, 16 KB for VU1; every address is masked to it exactly as execLower does.
    __forceinline __m128 load(const uint8_t *mem, uint32_t address)
    {
        return _mm_loadu_ps(reinterpret_cast<const float *>(mem + address));
    }

    template <int Lanes>
    __forceinline void store(uint8_t *mem, uint32_t address, __m128 value)
    {
        float *p = reinterpret_cast<float *>(mem + address);
        if constexpr (Lanes == 0xF)
            _mm_storeu_ps(p, value);
        else
            _mm_storeu_ps(p, _mm_blend_ps(_mm_loadu_ps(p), value, Lanes));
    }

    __forceinline uint32_t loadWord(const uint8_t *mem, uint32_t address)
    {
        uint32_t word;
        std::memcpy(&word, mem + address, sizeof(word));
        return word;
    }

    __forceinline void storeWord(uint8_t *mem, uint32_t address, uint32_t word)
    {
        std::memcpy(mem + address, &word, sizeof(word));
    }
}

#endif // PS2_VU1_NATIVE_H
