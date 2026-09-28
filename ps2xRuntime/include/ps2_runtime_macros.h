#ifndef PS2_RUNTIME_MACROS_H
#define PS2_RUNTIME_MACROS_H
#include <cstdint>
#include <cmath>
#include <cstring>
#include <bit>
#include <cstdlib>
#if defined(_MSC_VER)
#include <intrin.h>
#elif defined(USE_SSE2NEON)
#include "sse2neon.h"
#else
#include <immintrin.h> // For SSE/AVX intrinsics
#endif

#include "ps2_runtime.h"

static inline int32_t Ps2ExtractEpi32(__m128i v, int index)
{
    switch (index & 3)
    {
    case 0:
        return _mm_extract_epi32(v, 0);
    case 1:
        return _mm_extract_epi32(v, 1);
    case 2:
        return _mm_extract_epi32(v, 2);
    default:
        return _mm_extract_epi32(v, 3);
    }
}

static inline int64_t Ps2ExtractEpi64(__m128i v, int index)
{
    if ((index & 1) == 0)
    {
        return _mm_cvtsi128_si64(v);
    }
    else
    {
        return _mm_extract_epi64(v, 1);
    }
}

static inline uint32_t ps2_clz32(uint32_t x)
{
    return static_cast<uint32_t>(std::countl_zero(x));
}

static inline uint64_t Ps2HiLoToU64(uint64_t hi, uint64_t lo)
{
    return ((hi & 0xFFFFFFFFull) << 32) | (lo & 0xFFFFFFFFull);
}

static inline uint64_t Ps2SignExt32ToU64(uint32_t v)
{
    return (uint64_t)(int64_t)(int32_t)v;
}

// PLZCW: Count leading bits that match the sign bit, minus 1.
// For positive values: count leading zeros minus 1 (excludes sign bit).
// For negative values: count leading ones minus 1 (excludes sign bit).
// Special cases: 0x00000000 -> 31, 0xFFFFFFFF -> 31.
static inline uint32_t ps2_plzcw32(uint32_t x)
{
    if (x == 0 || x == 0xFFFFFFFF)
        return 31;
    if (x & 0x80000000u)
        x = ~x; // If sign bit set, invert to count leading ones as zeros
    return static_cast<uint32_t>(std::countl_zero(x)) - 1;
}

#define PS2_BLENDV_PS(a, b, mask) _mm_blendv_ps((a), (b), (mask))
#define PS2_MIN_EPI32(a, b) _mm_min_epi32((a), (b))
#define PS2_MAX_EPI32(a, b) _mm_max_epi32((a), (b))
#define PS2_SHUFFLE_EPI8(v, mask) _mm_shuffle_epi8((v), (mask))

#define PS2_EXTRACT_EPI32(v, i) Ps2ExtractEpi32((v), (i))
#define PS2_EXTRACT_EPI64(v, i) Ps2ExtractEpi64((v), (i))

#define PS2_EXTRACT_EPI32_0(v) Ps2ExtractEpi32((v), 0)
#define PS2_EXTRACT_EPI32_1(v) Ps2ExtractEpi32((v), 1)
#define PS2_EXTRACT_EPI32_2(v) Ps2ExtractEpi32((v), 2)
#define PS2_EXTRACT_EPI32_3(v) Ps2ExtractEpi32((v), 3)

#define PS2_EXTRACT_EPI64_0(v) Ps2ExtractEpi64((v), 0)
#define PS2_EXTRACT_EPI64_1(v) Ps2ExtractEpi64((v), 1)

// Basic MIPS arithmetic operations
#define ADD32(a, b) ((uint32_t)((a) + (b)))
#define ADD32_OV(rs, rt, result32, overflow)              \
    do                                                    \
    {                                                     \
        int32_t _a = (int32_t)(rs);                       \
        int32_t _b = (int32_t)(rt);                       \
        int32_t _r = _a + _b;                             \
        overflow = (((_a ^ _b) >= 0) && ((_a ^ _r) < 0)); \
        result32 = (uint32_t)_r;                          \
    } while (0);
#define SUB32(a, b) ((uint32_t)((a) - (b)))
#define SUB32_OV(rs, rt, result32, overflow)             \
    do                                                   \
    {                                                    \
        int32_t _a = (int32_t)(rs);                      \
        int32_t _b = (int32_t)(rt);                      \
        int32_t _r = _a - _b;                            \
        overflow = (((_a ^ _b) < 0) && ((_a ^ _r) < 0)); \
        result32 = (uint32_t)_r;                         \
    } while (0);
#define MUL32(a, b) ((uint32_t)((a) * (b)))
#define DIV32(a, b) ((uint32_t)((a) / (b)))
#define AND32(a, b) ((uint32_t)((a) & (b)))
#define OR32(a, b) ((uint32_t)((a) | (b)))
#define XOR32(a, b) ((uint32_t)((a) ^ (b)))
#define NOR32(a, b) ((uint32_t)(~((a) | (b))))
#define SLL32(a, b) ((uint32_t)((a) << (b)))
#define SRL32(a, b) ((uint32_t)((a) >> (b)))
#define SRA32(a, b) ((uint32_t)((int32_t)(a) >> (b)))
#define SLT32(a, b) ((uint32_t)((int32_t)(a) < (int32_t)(b) ? 1 : 0))
#define SLTU32(a, b) ((uint32_t)((a) < (b) ? 1 : 0))

// PS2-specific 128-bit MMI operations
#define PS2_PEXTLW(a, b) _mm_unpacklo_epi32((__m128i)(b), (__m128i)(a))
#define PS2_PEXTUW(a, b) _mm_unpackhi_epi32((__m128i)(b), (__m128i)(a))
#define PS2_PEXTLH(a, b) _mm_unpacklo_epi16((__m128i)(b), (__m128i)(a))
#define PS2_PEXTUH(a, b) _mm_unpackhi_epi16((__m128i)(b), (__m128i)(a))
#define PS2_PEXTLB(a, b) _mm_unpacklo_epi8((__m128i)(b), (__m128i)(a))
#define PS2_PEXTUB(a, b) _mm_unpackhi_epi8((__m128i)(b), (__m128i)(a))
#define PS2_PADDW(a, b) _mm_add_epi32((__m128i)(a), (__m128i)(b))
#define PS2_PSUBW(a, b) _mm_sub_epi32((__m128i)(a), (__m128i)(b))
#define PS2_PMAXW(a, b) PS2_MAX_EPI32((__m128i)(a), (__m128i)(b))
#define PS2_PMINW(a, b) PS2_MIN_EPI32((__m128i)(a), (__m128i)(b))
#define PS2_PADDH(a, b) _mm_add_epi16((__m128i)(a), (__m128i)(b))
#define PS2_PSUBH(a, b) _mm_sub_epi16((__m128i)(a), (__m128i)(b))
#define PS2_PMAXH(a, b) _mm_max_epi16((__m128i)(a), (__m128i)(b))
#define PS2_PMINH(a, b) _mm_min_epi16((__m128i)(a), (__m128i)(b))
#define PS2_PADDB(a, b) _mm_add_epi8((__m128i)(a), (__m128i)(b))
#define PS2_PSUBB(a, b) _mm_sub_epi8((__m128i)(a), (__m128i)(b))
#define PS2_PAND(a, b) _mm_and_si128((__m128i)(a), (__m128i)(b))
#define PS2_POR(a, b) _mm_or_si128((__m128i)(a), (__m128i)(b))
#define PS2_PXOR(a, b) _mm_xor_si128((__m128i)(a), (__m128i)(b))
#define PS2_PNOR(a, b) _mm_xor_si128(_mm_or_si128((__m128i)(a), (__m128i)(b)), _mm_set1_epi32(0xFFFFFFFF))


// ---- VU0 macro mode (COP2) float semantics --------------------------------------------------
//
// A PS2 vector unit does not do IEEE arithmetic: denormals flush to zero keeping their sign, and
// anything that would be an infinity or a NaN saturates to +-FLT_MAX. VU1 implements exactly that
// (see normalizeOperandQuad in ps2_vu1_detail.h, and AMPLITUDE_RECOMP.md 4 #67/#95/#103/#104/#106,
// which are four separate notes about getting it right and then making it fast).
//
// The COP2 macros below did not: they were bare SSE, so the EE's half of the same instruction set
// followed different rules from VU1's half. That matters wherever a length underflows or an
// intermediate overflows - an x86 denominator that the PS2 would have flushed to zero produces a
// large finite reciprocal instead of the saturation the microcode expects. Session 15 found the
// user-reported "vertex explosion" to be a ribbon whose rail expansion comes out ~1000x too wide
// (4 #133), which is that shape.
//
// PS2X_COP2_PS2FLOAT=0 restores the bare-SSE behaviour so the A/B needs no rebuild - and this
// header is included by all 417 generated batches, so a rebuild is ~20 minutes.
// Session 17: read once at startup (an inline variable), and every helper below force-inlined. As a
// function-local static it cost a guard check per COP2 operation, which also kept MSVC from
// inlining Ps2Cop2Normalize into the generated code - it was 2.6% of the EE thread as a call.
inline const bool g_ps2Cop2PS2Float = []()
{
    const char *value = std::getenv("PS2X_COP2_PS2FLOAT");
    return !(value != nullptr && *value == '0');
}();

inline bool Ps2Cop2PS2FloatEnabled()
{
    return g_ps2Cop2PS2Float;
}

static PS2_ALWAYS_INLINE __m128 Ps2Cop2Normalize(__m128 value)
{
    if (!g_ps2Cop2PS2Float)
        return value;
    const __m128i bits = _mm_castps_si128(value);
    const __m128i sign = _mm_and_si128(bits, _mm_set1_epi32(static_cast<int>(0x80000000u)));
    const __m128i exponent = _mm_and_si128(_mm_srli_epi32(bits, 23), _mm_set1_epi32(0xFF));
    const __m128i isDenormal = _mm_cmpeq_epi32(exponent, _mm_setzero_si128());
    const __m128i isSpecial = _mm_cmpeq_epi32(exponent, _mm_set1_epi32(0xFF));
    const __m128i clamped = _mm_or_si128(sign, _mm_set1_epi32(0x7F7FFFFF));
    __m128i out = _mm_or_si128(_mm_and_si128(isDenormal, sign),
                               _mm_andnot_si128(isDenormal, bits));
    out = _mm_or_si128(_mm_and_si128(isSpecial, clamped), _mm_andnot_si128(isSpecial, out));
    return _mm_castsi128_ps(out);
}

// The VU applies the rule to its OPERANDS as well as to the result - a denormal read out of a
// register is zero to the multiplier, not a small number.
static PS2_ALWAYS_INLINE __m128 Ps2Cop2Add(__m128 a, __m128 b)
{
    return Ps2Cop2Normalize(_mm_add_ps(Ps2Cop2Normalize(a), Ps2Cop2Normalize(b)));
}
static PS2_ALWAYS_INLINE __m128 Ps2Cop2Sub(__m128 a, __m128 b)
{
    return Ps2Cop2Normalize(_mm_sub_ps(Ps2Cop2Normalize(a), Ps2Cop2Normalize(b)));
}
static PS2_ALWAYS_INLINE __m128 Ps2Cop2Mul(__m128 a, __m128 b)
{
    return Ps2Cop2Normalize(_mm_mul_ps(Ps2Cop2Normalize(a), Ps2Cop2Normalize(b)));
}
static PS2_ALWAYS_INLINE __m128 Ps2Cop2Div(__m128 a, __m128 b)
{
    return Ps2Cop2Normalize(_mm_div_ps(Ps2Cop2Normalize(a), Ps2Cop2Normalize(b)));
}

// VRSQRT/VDIV on a zero divisor return +-FLT_MAX on hardware and set the D flag; a negative
// radicand uses |ft| and sets I. The recompiler emits `(ft > 0) ? 1/sqrtf(ft) : 0` inline, which is
// wrong on both counts and disagrees with ps2_vu1_lower_inline.h's implementation of the SAME
// instruction. Generated code cannot be changed without regenerating, so this is the helper the
// codegen should call; see 4 #133.
//
// Session 19 (4 #168): the recompiler now calls these three for VDIV/VSQRT/VRSQRT (it emitted
// `(ft != 0) ? fs/ft : 0`, `sqrtf(max(0, ft))` and `(ft > 0) ? 1/sqrtf(ft) : 0` - the last one
// ignoring FS entirely). They mirror ps2_vu1_lower_inline.h's DIV/SQRT/RSQRT, i.e. the VU0 micro
// mode of the same unit: operands and result normalised, a zero divisor gives +-FLT_MAX. (PCSX2's
// _vuRSQRT differs on 0/0: it returns +-0 with sign fs^ft where ours returns FLT_MAX with fs's sign.)
static PS2_ALWAYS_INLINE float Ps2Cop2NormalizeScalar(float value)
{
    return _mm_cvtss_f32(Ps2Cop2Normalize(_mm_set_ss(value)));
}
inline float Ps2Cop2DivQ(float num, float den)
{
    if (!Ps2Cop2PS2FloatEnabled())
        return (den != 0.0f) ? (num / den) : 0.0f;
    num = Ps2Cop2NormalizeScalar(num);
    den = Ps2Cop2NormalizeScalar(den);
    if (den == 0.0f)
        return std::signbit(num) != std::signbit(den) ? -3.4028234663852886e+38f : 3.4028234663852886e+38f;
    return Ps2Cop2NormalizeScalar(num / den);
}
inline float Ps2Cop2SqrtQ(float value)
{
    if (!Ps2Cop2PS2FloatEnabled())
        return sqrtf(value > 0.0f ? value : 0.0f);
    return Ps2Cop2NormalizeScalar(sqrtf(fabsf(Ps2Cop2NormalizeScalar(value))));
}
inline float Ps2Cop2Rsqrt(float num, float den)
{
    if (!Ps2Cop2PS2FloatEnabled())
        return (den > 0.0f) ? (num / sqrtf(den)) : 0.0f;
    num = Ps2Cop2NormalizeScalar(num);
    const float root = sqrtf(fabsf(Ps2Cop2NormalizeScalar(den)));
    if (root == 0.0f)
        return std::signbit(num) ? -3.4028234663852886e+38f : 3.4028234663852886e+38f;
    return Ps2Cop2NormalizeScalar(num / root);
}

// PS2 VU (Vector Unit) operations
#define PS2_VADD(a, b) Ps2Cop2Add((__m128)(a), (__m128)(b))
#define PS2_VSUB(a, b) Ps2Cop2Sub((__m128)(a), (__m128)(b))
#define PS2_VMUL(a, b) Ps2Cop2Mul((__m128)(a), (__m128)(b))
#define PS2_VDIV(a, b) Ps2Cop2Div((__m128)(a), (__m128)(b))
#define PS2_VMULQ(a, q) Ps2Cop2Mul((__m128)(a), _mm_set1_ps(q))
#define PS2_VBLEND(a, b, mask) PS2_BLENDV_PS((__m128)(a), (__m128)(b), (__m128)(mask))

// Memory access helpers - Hybrid Fast/Slow Path
// Fast path: Direct RDRAM access (masked).
// Slow path: Full runtime->Load/Store
//
// Session 17: every one of these is force-inlined, and the READ/WRITE macros call force-inlined
// functions instead of lambdas. RelWithDebInfo builds with /Ob1, and inside the very large generated
// functions MSVC stopped inlining: the ETW profile showed five out-of-line copies of Ps2FastRead32
// and PS2Runtime::isSpecialAddress as real calls, ~5% of the EE thread. The wrap-around copy for an
// access that straddles the end of RAM (never an aligned one) stays out of line.

#if defined(_MSC_VER)
#define PS2_NO_INLINE __declspec(noinline)
#else
#define PS2_NO_INLINE __attribute__((noinline))
#endif

static PS2_ALWAYS_INLINE bool Ps2FastRangeIsContiguous(uint32_t offset, uint32_t bytes)
{
    return offset <= (PS2_RAM_SIZE - bytes);
}

template <typename T>
static PS2_NO_INLINE T Ps2FastReadWrapped(const uint8_t *rdram, uint32_t offset)
{
    alignas(16) uint8_t wrapped[sizeof(T)];
    for (uint32_t i = 0; i < sizeof(T); ++i)
    {
        wrapped[i] = rdram[(offset + i) & PS2_RAM_MASK];
    }
    T value;
    std::memcpy(&value, wrapped, sizeof(value));
    return value;
}

template <typename T>
static PS2_NO_INLINE void Ps2FastWriteWrapped(uint8_t *rdram, uint32_t offset, T value)
{
    alignas(16) uint8_t wrapped[sizeof(T)];
    std::memcpy(wrapped, &value, sizeof(value));
    for (uint32_t i = 0; i < sizeof(T); ++i)
    {
        rdram[(offset + i) & PS2_RAM_MASK] = wrapped[i];
    }
}

template <typename T>
static PS2_ALWAYS_INLINE T Ps2FastReadT(const uint8_t *rdram, uint32_t addr)
{
    const uint32_t offset = addr & PS2_RAM_MASK;
    if (!Ps2FastRangeIsContiguous(offset, sizeof(T)))
    {
        return Ps2FastReadWrapped<T>(rdram, offset);
    }
    T value;
    std::memcpy(&value, rdram + offset, sizeof(value));
    return value;
}

template <typename T>
static PS2_ALWAYS_INLINE void Ps2FastWriteT(uint8_t *rdram, uint32_t addr, T value)
{
    const uint32_t offset = addr & PS2_RAM_MASK;
    if (!Ps2FastRangeIsContiguous(offset, sizeof(T)))
    {
        Ps2FastWriteWrapped<T>(rdram, offset, value);
        return;
    }
    std::memcpy(rdram + offset, &value, sizeof(value));
}

static PS2_ALWAYS_INLINE uint8_t Ps2FastRead8(const uint8_t *rdram, uint32_t addr)
{
    return rdram[addr & PS2_RAM_MASK];
}

static PS2_ALWAYS_INLINE uint16_t Ps2FastRead16(const uint8_t *rdram, uint32_t addr)
{
    return Ps2FastReadT<uint16_t>(rdram, addr);
}

static PS2_ALWAYS_INLINE uint32_t Ps2FastRead32(const uint8_t *rdram, uint32_t addr)
{
    return Ps2FastReadT<uint32_t>(rdram, addr);
}

static PS2_ALWAYS_INLINE uint64_t Ps2FastRead64(const uint8_t *rdram, uint32_t addr)
{
    return Ps2FastReadT<uint64_t>(rdram, addr);
}

static PS2_ALWAYS_INLINE __m128i Ps2FastRead128(const uint8_t *rdram, uint32_t addr)
{
    return Ps2FastReadT<__m128i>(rdram, addr);
}

static PS2_ALWAYS_INLINE void Ps2FastWrite8(uint8_t *rdram, uint32_t addr, uint8_t value)
{
    rdram[addr & PS2_RAM_MASK] = value;
}

static PS2_ALWAYS_INLINE void Ps2FastWrite16(uint8_t *rdram, uint32_t addr, uint16_t value)
{
    Ps2FastWriteT<uint16_t>(rdram, addr, value);
}

static PS2_ALWAYS_INLINE void Ps2FastWrite32(uint8_t *rdram, uint32_t addr, uint32_t value)
{
    Ps2FastWriteT<uint32_t>(rdram, addr, value);
}

static PS2_ALWAYS_INLINE void Ps2FastWrite64(uint8_t *rdram, uint32_t addr, uint64_t value)
{
    Ps2FastWriteT<uint64_t>(rdram, addr, value);
}

static PS2_ALWAYS_INLINE void Ps2FastWrite128(uint8_t *rdram, uint32_t addr, __m128i value)
{
    Ps2FastWriteT<__m128i>(rdram, addr, value);
}

#define FAST_READ8(addr) Ps2FastRead8(rdram, (uint32_t)(addr))
#define FAST_READ16(addr) Ps2FastRead16(rdram, (uint32_t)(addr))
#define FAST_READ32(addr) Ps2FastRead32(rdram, (uint32_t)(addr))
#define FAST_READ64(addr) Ps2FastRead64(rdram, (uint32_t)(addr))
#define FAST_READ128(addr) Ps2FastRead128(rdram, (uint32_t)(addr))

#define FAST_WRITE8(addr, val) Ps2FastWrite8(rdram, (uint32_t)(addr), (uint8_t)(val))
#define FAST_WRITE16(addr, val) Ps2FastWrite16(rdram, (uint32_t)(addr), (uint16_t)(val))
#define FAST_WRITE32(addr, val) Ps2FastWrite32(rdram, (uint32_t)(addr), (uint32_t)(val))
#define FAST_WRITE64(addr, val) Ps2FastWrite64(rdram, (uint32_t)(addr), (uint64_t)(val))
#define FAST_WRITE128(addr, val) Ps2FastWrite128(rdram, (uint32_t)(addr), (val))

// The scratchpad (0x70000000, 16 KB) is plain memory that only the EE and its own synchronous SPR
// DMA touch, and Amplitude builds its display lists in it - so an aligned access goes straight to
// it rather than through PS2Memory's register dispatch. Unaligned ones still take the slow path,
// which raises the address error.
static PS2_ALWAYS_INLINE uint8_t *Ps2ScratchpadFastPtr(uint32_t addr, uint32_t alignMask)
{
    if ((addr - PS2_SCRATCHPAD_BASE) >= PS2_SCRATCHPAD_SIZE || (addr & alignMask) != 0u)
        return nullptr;
    return ps2GetScratchpadHostPtr() + (addr - PS2_SCRATCHPAD_BASE);
}

// Only main RAM - nearly every access - is expanded inline: one compare and a load or store. The rest
// (the uncached/KSEG mirrors, the scratchpad fast path, hardware registers through the runtime)
// is one out-of-line call. Inlining all three paths at every site made the 417 generated batches
// take ~3x as long to build for no measurable gain over this (session 17).
template <typename T, T (PS2Runtime::*Load)(uint8_t *, R5900Context *, uint32_t)>
static PS2_NO_INLINE T Ps2GuestReadSlow(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx, uint32_t addr)
{
    if (!Ps2IsSpecialAddress(addr))
        return Ps2FastReadT<T>(rdram, addr);
    if (uint8_t *scratch = Ps2ScratchpadFastPtr(addr, static_cast<uint32_t>(sizeof(T) - 1u)))
    {
        T value;
        std::memcpy(&value, scratch, sizeof(value));
        return value;
    }
    return (runtime->*Load)(rdram, ctx, addr);
}

template <typename T, T (PS2Runtime::*Load)(uint8_t *, R5900Context *, uint32_t)>
static PS2_ALWAYS_INLINE T Ps2GuestRead(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx, uint32_t addr)
{
    if (addr <= PS2_RAM_SIZE - sizeof(T))
    {
        T value;
        std::memcpy(&value, rdram + addr, sizeof(value));
        return value;
    }
    return Ps2GuestReadSlow<T, Load>(runtime, rdram, ctx, addr);
}

template <typename T, void (PS2Runtime::*Store)(uint8_t *, R5900Context *, uint32_t, T)>
static PS2_NO_INLINE void Ps2GuestWriteSlow(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx, uint32_t addr, T value)
{
    if (!Ps2IsSpecialAddress(addr))
    {
        Ps2FastWriteT<T>(rdram, addr, value);
        return;
    }
    if (uint8_t *scratch = Ps2ScratchpadFastPtr(addr, static_cast<uint32_t>(sizeof(T) - 1u)))
    {
        std::memcpy(scratch, &value, sizeof(value));
        return;
    }
    (runtime->*Store)(rdram, ctx, addr, value);
}

template <typename T, void (PS2Runtime::*Store)(uint8_t *, R5900Context *, uint32_t, T)>
static PS2_ALWAYS_INLINE void Ps2GuestWrite(PS2Runtime *runtime, uint8_t *rdram, R5900Context *ctx, uint32_t addr, T value)
{
    if (addr <= PS2_RAM_SIZE - sizeof(T))
    {
        std::memcpy(rdram + addr, &value, sizeof(value));
        return;
    }
    Ps2GuestWriteSlow<T, Store>(runtime, rdram, ctx, addr, value);
}

#define READ8(addr) (Ps2GuestRead<uint8_t, &PS2Runtime::Load8>(runtime, rdram, ctx, (uint32_t)(addr)))
#define READ16(addr) (Ps2GuestRead<uint16_t, &PS2Runtime::Load16>(runtime, rdram, ctx, (uint32_t)(addr)))
#define READ32(addr) (Ps2GuestRead<uint32_t, &PS2Runtime::Load32>(runtime, rdram, ctx, (uint32_t)(addr)))
#define READ64(addr) (Ps2GuestRead<uint64_t, &PS2Runtime::Load64>(runtime, rdram, ctx, (uint32_t)(addr)))
#define READ128(addr) (Ps2GuestRead<__m128i, &PS2Runtime::Load128>(runtime, rdram, ctx, (uint32_t)(addr)))

#define WRITE8(addr, val) (Ps2GuestWrite<uint8_t, &PS2Runtime::Store8>(runtime, rdram, ctx, (uint32_t)(addr), (uint8_t)(val)))

#define WRITE16(addr, val) (Ps2GuestWrite<uint16_t, &PS2Runtime::Store16>(runtime, rdram, ctx, (uint32_t)(addr), (uint16_t)(val)))
#define WRITE32(addr, val) (Ps2GuestWrite<uint32_t, &PS2Runtime::Store32>(runtime, rdram, ctx, (uint32_t)(addr), (uint32_t)(val)))
#define WRITE64(addr, val) (Ps2GuestWrite<uint64_t, &PS2Runtime::Store64>(runtime, rdram, ctx, (uint32_t)(addr), (uint64_t)(val)))
#define WRITE128(addr, val) (Ps2GuestWrite<__m128i, &PS2Runtime::Store128>(runtime, rdram, ctx, (uint32_t)(addr), (val)))

// Packed Compare Greater Than (PCGT)
#define PS2_PCGTW(a, b) _mm_cmpgt_epi32((__m128i)(a), (__m128i)(b))
#define PS2_PCGTH(a, b) _mm_cmpgt_epi16((__m128i)(a), (__m128i)(b))
#define PS2_PCGTB(a, b) _mm_cmpgt_epi8((__m128i)(a), (__m128i)(b))

// Packed Add with Signed Saturation Word (PADDSW)
inline __m128i ps2_paddsw(__m128i a, __m128i b)
{

    __m128i sum = _mm_add_epi32(a, b);
    // Check for over/underflow. Clamp to either INT32_MIN/INT32_MAX.
    __m128i overflow = _mm_and_si128(_mm_xor_si128(a, sum),
                                     _mm_xor_si128(b, sum));
    // Extract input sign.
    overflow = _mm_srai_epi32(overflow, 31);
    __m128i input_sign = _mm_srai_epi32(a, 31);
    // Select saturation value based on overflow sign.
    #if defined(__SSE4_1__)
    __m128i sat = _mm_blendv_epi8(
        _mm_set1_epi32(INT32_MAX),
        _mm_set1_epi32(INT32_MIN),
        input_sign);
    return _mm_blendv_epi8(sum, sat, overflow);
    #else
    __m128i sat = _mm_or_si128(_mm_and_si128(input_sign, _mm_set1_epi32(INT32_MIN)),
                               _mm_andnot_si128(input_sign, _mm_set1_epi32(INT32_MAX)));
    return _mm_or_si128(_mm_and_si128(overflow, sat),
                        _mm_andnot_si128(overflow, sum));
    #endif
}
#define PS2_PADDSW(a, b) ps2_paddsw((__m128i)(a), (__m128i)(b))

// Packed Subtract with Signed Saturation Word (PSUBSW)
inline __m128i ps2_psubsw(__m128i a, __m128i b)
{
    __m128i diff = _mm_sub_epi32(a, b);
    // Check for over/underflow. Clamp to either INT32_MIN/INT32_MAX.
    __m128i overflow = _mm_and_si128(_mm_xor_si128(a, b),
                                     _mm_xor_si128(a, diff));
    // Extract input sign.
    overflow = _mm_srai_epi32(overflow, 31);
    __m128i input_sign = _mm_srai_epi32(a, 31);
    // Select saturation value based on overflow sign.
    #if defined(__SSE4_1__)
    __m128i sat = _mm_blendv_epi8(
        _mm_set1_epi32(INT32_MAX),
        _mm_set1_epi32(INT32_MIN),
        input_sign);
    return _mm_blendv_epi8(diff, sat, overflow);
    #else
    __m128i sat = _mm_or_si128(_mm_and_si128(input_sign, _mm_set1_epi32(INT32_MIN)),
                               _mm_andnot_si128(input_sign, _mm_set1_epi32(INT32_MAX)));
    return _mm_or_si128(_mm_and_si128(overflow, sat),
                        _mm_andnot_si128(overflow, diff));
    #endif

}
#define PS2_PSUBSW(a, b) ps2_psubsw((__m128i)(a), (__m128i)(b))

// Packed Compare Equal (PCEQ)
#define PS2_PCEQW(a, b) _mm_cmpeq_epi32((__m128i)(a), (__m128i)(b))
#define PS2_PCEQH(a, b) _mm_cmpeq_epi16((__m128i)(a), (__m128i)(b))
#define PS2_PCEQB(a, b) _mm_cmpeq_epi8((__m128i)(a), (__m128i)(b))

// Packed Absolute (PABS)
#define PS2_PABSW(a) _mm_abs_epi32((__m128i)(a))
#define PS2_PABSH(a) _mm_abs_epi16((__m128i)(a))
#define PS2_PABSB(a) _mm_abs_epi8((__m128i)(a))

// Packed Pack (PPAC) - Packs larger elements into smaller ones
inline __m128i ps2_paddu32(__m128i a, __m128i b)
{
    __m128i sum = _mm_add_epi32(a, b);
    __m128i overflow = _mm_cmpgt_epi32(_mm_xor_si128(a, _mm_set1_epi32(INT32_MIN)),
                                       _mm_xor_si128(sum, _mm_set1_epi32(INT32_MIN)));
    return _mm_or_si128(sum, overflow); // overflow lanes become all-1s
}
inline __m128i ps2_psubu32(__m128i a, __m128i b)
{
    __m128i diff = _mm_sub_epi32(a, b);
    // Underflow if a < b (unsigned). Clamp to 0.
    __m128i underflow = _mm_cmpgt_epi32(_mm_xor_si128(b, _mm_set1_epi32(INT32_MIN)),
                                        _mm_xor_si128(a, _mm_set1_epi32(INT32_MIN)));
    return _mm_andnot_si128(underflow, diff); // underflow lanes become 0
}

inline __m128i ps2_ppacw(__m128i rs, __m128i rt)
{
    // rs = [rs3 rs2 rs1 rs0], rt = [rt3 rt2 rt1 rt0]
    return _mm_castps_si128(_mm_shuffle_ps(_mm_castsi128_ps(rt), _mm_castsi128_ps(rs), _MM_SHUFFLE(2, 0, 2, 0)));
}
#define PS2_PPACW(a, b) ps2_ppacw((__m128i)(a), (__m128i)(b))

inline __m128i ps2_ppach(__m128i rs, __m128i rt)
{
    const __m128i mask = _mm_setr_epi8(
        0, 1, 4, 5, 8, 9, 12, 13,  // from rt: halfwords 0,2,4,6
        0, 1, 4, 5, 8, 9, 12, 13); // from rs: halfwords 0,2,4,6
    __m128i lo = _mm_shuffle_epi8(rt, mask);
    __m128i hi = _mm_shuffle_epi8(rs, mask);
    return _mm_unpacklo_epi64(lo, hi);
}
#define PS2_PPACH(a, b) ps2_ppach((__m128i)(a), (__m128i)(b))

inline __m128i ps2_ppacb(__m128i rs, __m128i rt)
{
    const __m128i mask = _mm_setr_epi8(
        0, 2, 4, 6, 8, 10, 12, 14,  // from rt: bytes 0,2,4,6,8,10,12,14
        0, 2, 4, 6, 8, 10, 12, 14); // from rs
    __m128i lo = _mm_shuffle_epi8(rt, mask);
    __m128i hi = _mm_shuffle_epi8(rs, mask);
    return _mm_unpacklo_epi64(lo, hi);
}
#define PS2_PPACB(a, b) ps2_ppacb((__m128i)(a), (__m128i)(b))

// Packed Interleave (PINT)
#define PS2_PINTH(a, b) _mm_unpacklo_epi16(_mm_shuffle_epi32((__m128i)(b), _MM_SHUFFLE(3, 2, 1, 0)), _mm_shuffle_epi32((__m128i)(a), _MM_SHUFFLE(3, 2, 1, 0)))
#define PS2_PINTEH(a, b) _mm_unpackhi_epi16(_mm_shuffle_epi32((__m128i)(b), _MM_SHUFFLE(3, 2, 1, 0)), _mm_shuffle_epi32((__m128i)(a), _MM_SHUFFLE(3, 2, 1, 0)))

// Packed Multiply-Add (PMADD)
#define PS2_PMADDW(a, b) _mm_add_epi32(_mm_mullo_epi32(_mm_shuffle_epi32((__m128i)(a), _MM_SHUFFLE(1, 0, 3, 2)), _mm_shuffle_epi32((__m128i)(b), _MM_SHUFFLE(1, 0, 3, 2))), _mm_mullo_epi32(_mm_shuffle_epi32((__m128i)(a), _MM_SHUFFLE(3, 2, 1, 0)), _mm_shuffle_epi32((__m128i)(b), _MM_SHUFFLE(3, 2, 1, 0))))

// Packed Variable Shifts
#define PS2_PSLLVW(a, b) _mm_custom_sllv_epi32((__m128i)(a), (__m128i)(b))
#define PS2_PSRLVW(a, b) _mm_custom_srlv_epi32((__m128i)(a), (__m128i)(b))
#define PS2_PSRAVW(a, b) _mm_custom_srav_epi32((__m128i)(a), (__m128i)(b))

inline __m128i _mm_custom_sllv_epi32(__m128i a, __m128i count)
{
    alignas(16) int32_t a_arr[4];
    alignas(16) int32_t count_arr[4];
    alignas(16) int32_t result[4];

    std::memcpy(a_arr, &a, sizeof(a));
    std::memcpy(count_arr, &count, sizeof(count));

    for (int i = 0; i < 4; i++)
    {
        result[i] = a_arr[i] << (count_arr[i] & 0x1F);
    }

    __m128i out;
    std::memcpy(&out, result, sizeof(out));
    return out;
}

inline __m128i _mm_custom_srlv_epi32(__m128i a, __m128i count)
{
    int32_t a_arr[4], count_arr[4], result[4];
    _mm_storeu_si128((__m128i *)a_arr, a);
    _mm_storeu_si128((__m128i *)count_arr, count);
    for (int i = 0; i < 4; i++)
    {
        result[i] = (uint32_t)a_arr[i] >> (count_arr[i] & 0x1F);
    }
    return _mm_loadu_si128((__m128i *)result);
}

inline __m128i _mm_custom_srav_epi32(__m128i a, __m128i count)
{
    int32_t a_arr[4], count_arr[4], result[4];
    _mm_storeu_si128((__m128i *)a_arr, a);
    _mm_storeu_si128((__m128i *)count_arr, count);
    for (int i = 0; i < 4; i++)
    {
        result[i] = a_arr[i] >> (count_arr[i] & 0x1F);
    }
    return _mm_loadu_si128((__m128i *)result);
}

// PMFHL function implementations
inline __m128i ps2_u64_to_epi64_pair(uint64_t value)
{
    return _mm_set1_epi64x(static_cast<long long>(value));
}

#define PS2_PMFHL_LW(hi, lo) _mm_unpacklo_epi64(ps2_u64_to_epi64_pair(lo), ps2_u64_to_epi64_pair(hi))
#define PS2_PMFHL_UW(hi, lo) _mm_unpackhi_epi64(ps2_u64_to_epi64_pair(lo), ps2_u64_to_epi64_pair(hi))
#define PS2_PMFHL_SLW(hi, lo) _mm_packs_epi32(ps2_u64_to_epi64_pair(lo), ps2_u64_to_epi64_pair(hi))
#define PS2_PMFHL_LH(hi, lo) _mm_shuffle_epi32(_mm_packs_epi32(ps2_u64_to_epi64_pair(lo), ps2_u64_to_epi64_pair(hi)), _MM_SHUFFLE(3, 1, 2, 0))
#define PS2_PMFHL_SH(hi, lo) _mm_shufflehi_epi16(_mm_shufflelo_epi16(_mm_packs_epi32(ps2_u64_to_epi64_pair(lo), ps2_u64_to_epi64_pair(hi)), _MM_SHUFFLE(3, 1, 2, 0)), _MM_SHUFFLE(3, 1, 2, 0))

// FPU (COP1) operations
#define FPU_SET_ACC(ctx, res) (ctx->f_acc = res)
#define FPU_ADD_S(a, b) ((float)(a) + (float)(b))
#define FPU_SUB_S(a, b) ((float)(a) - (float)(b))
#define FPU_MUL_S(a, b) ((float)(a) * (float)(b))
// ---- R5900 FPU special cases (session 19, AMPLITUDE_RECOMP.md 4 #168) -----------------------
//
// The EE's FPU has no infinities, NaNs or denormals, and one rounding mode (toward zero). Overflow
// (+-FLT_MAX), denormal flushing and the rounding come from the EE thread's MXCSR (0xFFC0, PCSX2's
// default FPU mode - see ps2_fpu_census.cpp / ps2FpuApplyGuestMode). What MXCSR cannot express is
// below, following PCSX2's interpreter (FPU.cpp): a zero divisor gives +-FLT_MAX, SQRT and RSQRT
// take |ft|. The recompiler used to emit IEEE here (x/0 = +-Inf with fs's sign only, sqrt(-x) =
// NaN). FCR31 bits: I 0x20000, D 0x10000, SI 0x40, SD 0x20. (Amplitude never reads FCR31 and its
// census found none of these cases - they matter for other games.)
static PS2_ALWAYS_INLINE uint32_t Ps2FpuBits(float value)
{
    uint32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    return bits;
}
static PS2_ALWAYS_INLINE float Ps2FpuFloat(uint32_t bits)
{
    float value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}
static PS2_ALWAYS_INLINE float Ps2FpuDivS(float fs, float ft, uint32_t &fcr31)
{
    const uint32_t t = Ps2FpuBits(ft);
    if ((t & 0x7F800000u) == 0u) // zero or denormal divisor
    {
        const uint32_t s = Ps2FpuBits(fs);
        fcr31 |= ((s & 0x7F800000u) == 0u) ? 0x00020040u : 0x00010020u; // 0/0: I|SI, x/0: D|SD
        return Ps2FpuFloat(((s ^ t) & 0x80000000u) | 0x7F7FFFFFu);
    }
    return fs / ft;
}
static PS2_ALWAYS_INLINE float Ps2FpuSqrtS(float ft, uint32_t &fcr31)
{
    const uint32_t t = Ps2FpuBits(ft);
    fcr31 &= ~0x00010000u; // D
    if ((t & 0x7F800000u) == 0u)
        return Ps2FpuFloat(t & 0x80000000u); // +-0 keeps its sign
    if (t & 0x80000000u)
        fcr31 |= 0x00020040u; // I|SI
    return sqrtf(fabsf(ft));
}
static PS2_ALWAYS_INLINE float Ps2FpuRsqrtS(float fs, float ft, uint32_t &fcr31)
{
    const uint32_t t = Ps2FpuBits(ft);
    if ((t & 0x7F800000u) == 0u)
    {
        fcr31 |= 0x00010020u; // D|SD
        return Ps2FpuFloat((t & 0x80000000u) | 0x7F7FFFFFu);
    }
    if (t & 0x80000000u)
        fcr31 |= 0x00020040u; // I|SI
    return fs / sqrtf(fabsf(ft));
}
#define FPU_DIV_S(a, b) Ps2FpuDivS((float)(a), (float)(b), ctx->fcr31)
#define FPU_SQRT_S(a) Ps2FpuSqrtS((float)(a), ctx->fcr31)
#define FPU_RSQRT_S(a, b) Ps2FpuRsqrtS((float)(a), (float)(b), ctx->fcr31)
#define FPU_ABS_S(a) fabsf((float)(a))
#define FPU_MOV_S(a) ((float)(a))
#define FPU_NEG_S(a) (-(float)(a))
#define FPU_ROUND_L_S(a) ((int64_t)roundf((float)(a)))
#define FPU_TRUNC_L_S(a) ((int64_t)(float)(a))
#define FPU_CEIL_L_S(a) ((int64_t)ceilf((float)(a)))
#define FPU_FLOOR_L_S(a) ((int64_t)floorf((float)(a)))
#define FPU_ROUND_W_S(a) ((int32_t)nearbyintf((float)(a)))
#define FPU_TRUNC_W_S(a) ((int32_t)(float)(a))
#define FPU_CEIL_W_S(a) ((int32_t)ceilf((float)(a)))
#define FPU_FLOOR_W_S(a) ((int32_t)floorf((float)(a)))
#define FPU_CVT_S_W(a) ((float)(int32_t)(a))
#define FPU_CVT_S_L(a) ((float)(int64_t)(a))
// ---- R5900 FPU CVT.W.S ---------------------------------------------------------------------
//
// The EE's FPU has exactly one rounding mode, toward zero, so CVT.W.S TRUNCATES - which is why
// GCC for the EE emits it for every C `(int)` cast. The macro used to be `nearbyintf`, i.e. round
// to nearest, so every float-to-int cast in a game came out one too high whenever the fraction
// was .5 or more. Amplitude has 224 such sites in 122 functions; the user-visible one was the note
// track snapping to the next bar line halfway through the last beat of every bar and waiting
// there (AMPLITUDE_RECOMP.md 4 #132, #136) - a beat index rounded up half a beat early rolls the
// bar number over.
//
// Out of range saturates: a magnitude of 2^31 or more gives 0x7FFFFFFF for positive and 0x80000000
// for negative (PCSX2's CVT_W, which casts only when the exponent field is <= 0x9D).
//
// PS2X_FPU_CVT_ROUND=1 restores the old round-to-nearest so the A/B needs no rebuild (this header
// is included by all 417 generated batches). PS2X_FPU_CVT_TRACE=1 counts, per guest PC, the
// conversions where rounding and truncation give different integers - which is how the sites
// that were actually wrong get named.
inline const bool g_ps2FpuCvtRound = []()
{
    const char *value = std::getenv("PS2X_FPU_CVT_ROUND");
    return value != nullptr && *value != 0 && *value != '0';
}();
inline const bool g_ps2FpuCvtTrace = []()
{
    const char *value = std::getenv("PS2X_FPU_CVT_TRACE");
    return value != nullptr && *value != 0 && *value != '0';
}();

void Ps2FpuCvtTraceRecord(uint32_t pc, float value, int32_t truncated, int32_t rounded);

inline int32_t Ps2FpuCvtWS(float value, uint32_t pc)
{
    uint32_t bits = 0u;
    std::memcpy(&bits, &value, sizeof(bits));
    int32_t truncated;
    if ((bits & 0x7F800000u) <= 0x4E800000u)
        truncated = static_cast<int32_t>(value);
    else
        truncated = (bits & 0x80000000u) ? static_cast<int32_t>(0x80000000u) : 0x7FFFFFFF;
    if (g_ps2FpuCvtTrace || g_ps2FpuCvtRound)
    {
        const int32_t rounded = (truncated == 0x7FFFFFFF || truncated == static_cast<int32_t>(0x80000000u))
                                    ? truncated
                                    : static_cast<int32_t>(nearbyintf(value));
        if (g_ps2FpuCvtTrace)
            Ps2FpuCvtTraceRecord(pc, value, truncated, rounded);
        if (g_ps2FpuCvtRound)
            return rounded;
    }
    return truncated;
}

#define FPU_CVT_W_S(a) Ps2FpuCvtWS((float)(a), ctx->pc)
#define FPU_CVT_L_S(a) ((int64_t)(float)(a))
#define FPU_C_F_S(a, b) (0)
#define FPU_C_UN_S(a, b) (isnan((float)(a)) || isnan((float)(b)))
#define FPU_C_EQ_S(a, b) ((float)(a) == (float)(b))
#define FPU_C_UEQ_S(a, b) ((float)(a) == (float)(b) || isnan((float)(a)) || isnan((float)(b)))
#define FPU_C_OLT_S(a, b) ((float)(a) < (float)(b))
#define FPU_C_ULT_S(a, b) ((float)(a) < (float)(b) || isnan((float)(a)) || isnan((float)(b)))
#define FPU_C_OLE_S(a, b) ((float)(a) <= (float)(b))
#define FPU_C_ULE_S(a, b) ((float)(a) <= (float)(b) || isnan((float)(a)) || isnan((float)(b)))
#define FPU_C_SF_S(a, b) (0)
#define FPU_C_NGLE_S(a, b) (isnan((float)(a)) || isnan((float)(b)))
#define FPU_C_SEQ_S(a, b) ((float)(a) == (float)(b))
#define FPU_C_NGL_S(a, b) ((float)(a) == (float)(b) || isnan((float)(a)) || isnan((float)(b)))
#define FPU_C_LT_S(a, b) ((float)(a) < (float)(b))
#define FPU_C_NGE_S(a, b) ((float)(a) < (float)(b) || isnan((float)(a)) || isnan((float)(b)))
#define FPU_C_LE_S(a, b) ((float)(a) <= (float)(b))
#define FPU_C_NGT_S(a, b) ((float)(a) <= (float)(b) || isnan((float)(a)) || isnan((float)(b)))

// QFSRV: Quadword Funnel Shift Right Variable
// Concatenates rs || rt (256 bits) and right-shifts by SA bits, taking lower 128 bits.
inline __m128i ps2_qfsrv(__m128i rs, __m128i rt, uint32_t sa)
{
    if (sa == 0)
        return rt;
    if (sa >= 128)
    {
        if (sa >= 256)
            return _mm_setzero_si128();
        uint32_t shift = sa - 128;
        if (shift == 0)
            return rs;
        // Shift rs right by (sa-128) bits
        uint32_t byteShift = shift / 8;
        uint32_t bitShift = shift % 8;
        // Byte shift rs right
        alignas(16) uint8_t buf[16] = {};
        alignas(16) uint8_t src[16];
        _mm_store_si128((__m128i *)src, rs);
        for (uint32_t i = 0; i + byteShift < 16; i++)
            buf[i] = src[i + byteShift];
        __m128i result = _mm_load_si128((__m128i *)buf);
        if (bitShift > 0)
            result = _mm_or_si128(_mm_srli_epi64(result, bitShift),
                                  _mm_slli_epi64(_mm_bsrli_si128(result, 8), 64 - bitShift));
        return result;
    }
    // sa is 1..127: result = (rs || rt) >> sa, lower 128 bits
    uint32_t byteShift = sa / 8;
    uint32_t bitShift = sa % 8;
    alignas(16) uint8_t combined[32];
    _mm_store_si128((__m128i *)(combined), rt);      // low 128 bits
    _mm_store_si128((__m128i *)(combined + 16), rs); // high 128 bits
    // Shift right by byteShift bytes
    alignas(16) uint8_t shifted[16];
    for (uint32_t i = 0; i < 16; i++)
        shifted[i] = (i + byteShift < 32) ? combined[i + byteShift] : 0;
    __m128i result = _mm_load_si128((__m128i *)shifted);
    if (bitShift > 0)
    {
        uint8_t extra = (byteShift + 16 < 32) ? combined[byteShift + 16] : 0;
        __m128i hi_byte = _mm_insert_epi8(_mm_setzero_si128(), extra, 15);
        alignas(16) uint8_t src32[32];
        for (uint32_t i = 0; i < 32; i++)
            src32[i] = combined[i];
        uint64_t lo0, lo1, hi0, hi1;
        std::memcpy(&lo0, src32, 8);
        std::memcpy(&lo1, src32 + 8, 8);
        std::memcpy(&hi0, src32 + 16, 8);
        std::memcpy(&hi1, src32 + 24, 8);
        // 256-bit right shift by sa bits
        uint64_t r0, r1;
        if (sa < 64)
        {
            r0 = (lo0 >> sa) | (lo1 << (64 - sa));
            r1 = (lo1 >> sa) | (hi0 << (64 - sa));
        }
        else if (sa < 128)
        {
            uint32_t s = sa - 64;
            if (s == 0)
            {
                r0 = lo1;
                r1 = hi0;
            }
            else
            {
                r0 = (lo1 >> s) | (hi0 << (64 - s));
                r1 = (hi0 >> s) | (hi1 << (64 - s));
            }
        }
        else
        {
            r0 = 0;
            r1 = 0; // handled above
        }
        result = _mm_set_epi64x((long long)r1, (long long)r0);
    }
    return result;
}
#define PS2_QFSRV(rs, rt, sa) ps2_qfsrv((__m128i)(rs), (__m128i)(rt), (uint32_t)(sa))
#define PS2_PCPYLD(rs, rt) _mm_unpacklo_epi64(rt, rs)
#define PS2_PEXEH(rs) _mm_shufflelo_epi16(_mm_shufflehi_epi16(rs, _MM_SHUFFLE(2, 3, 0, 1)), _MM_SHUFFLE(2, 3, 0, 1))
#define PS2_PEXEW(rs) _mm_shuffle_epi32(rs, _MM_SHUFFLE(2, 3, 0, 1))
#define PS2_PROT3W(rs) _mm_shuffle_epi32(rs, _MM_SHUFFLE(0, 3, 2, 1))

// Additional VU0 operations
#define PS2_VSQRT(x) sqrtf(x)
#define PS2_VRSQRT(x) (1.0f / sqrtf(x))

#define GPR_U32(ctx_ptr, reg_idx) ((reg_idx == 0) ? 0U : static_cast<uint32_t>(PS2_EXTRACT_EPI32_0(ctx_ptr->r[reg_idx])))
#define GPR_S32(ctx_ptr, reg_idx) ((reg_idx == 0) ? 0 : PS2_EXTRACT_EPI32_0(ctx_ptr->r[reg_idx]))
#define GPR_U64(ctx_ptr, reg_idx) ((reg_idx == 0) ? 0ULL : static_cast<uint64_t>(PS2_EXTRACT_EPI64_0(ctx_ptr->r[reg_idx])))
#define GPR_S64(ctx_ptr, reg_idx) ((reg_idx == 0) ? 0LL : PS2_EXTRACT_EPI64_0(ctx_ptr->r[reg_idx]))
#define GPR_VEC(ctx_ptr, reg_idx) ((reg_idx == 0) ? _mm_setzero_si128() : ctx_ptr->r[reg_idx])

static inline void Ps2SetGprLow64(R5900Context *ctx, int reg, __m128i new_low)
{
    if (reg != 0)
    {
        ctx->r[reg] = _mm_castpd_si128(_mm_move_sd(_mm_castsi128_pd(ctx->r[reg]), _mm_castsi128_pd(new_low)));
    }
}

#define SET_GPR_U32(ctx_ptr, reg_idx, val)                                \
    do                                                                    \
    {                                                                     \
        if ((reg_idx) != 0)                                               \
        {                                                                 \
            __m128i _newVal = _mm_cvtsi64_si128((int64_t)(int32_t)(val)); \
                                                                          \
            Ps2SetGprLow64(ctx_ptr, reg_idx, _newVal);                    \
        }                                                                 \
    } while (0)

#define SET_GPR_S32(ctx_ptr, reg_idx, val)                                \
    do                                                                    \
    {                                                                     \
        if ((reg_idx) != 0)                                               \
        {                                                                 \
            __m128i _newVal = _mm_cvtsi64_si128((int64_t)(int32_t)(val)); \
            Ps2SetGprLow64(ctx_ptr, reg_idx, _newVal);                    \
        }                                                                 \
    } while (0)

#define SET_GPR_U64(ctx_ptr, reg_idx, val)                       \
    do                                                           \
    {                                                            \
        if ((reg_idx) != 0)                                      \
        {                                                        \
            __m128i _newVal = _mm_cvtsi64_si128((int64_t)(val)); \
            Ps2SetGprLow64(ctx_ptr, reg_idx, _newVal);           \
        }                                                        \
    } while (0)

#define SET_GPR_S64(ctx_ptr, reg_idx, val) SET_GPR_U64(ctx_ptr, reg_idx, val)

#define SET_GPR_VEC(ctx_ptr, reg_idx, val) \
    do                                     \
    {                                      \
        if (reg_idx != 0)                  \
            ctx_ptr->r[reg_idx] = (val);   \
    } while (0)

#endif // PS2_RUNTIME_MACROS_H
