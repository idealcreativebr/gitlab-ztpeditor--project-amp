#include "runtime/ps2_ipu.h"
#include "ps2_fpu_host.h"

#include <algorithm>
#if defined(_MSC_VER)
#include <intrin.h>
#elif defined(USE_SSE2NEON)
#include "sse2neon.h"
#else
#include <emmintrin.h>
#endif
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

// Session 16, 4 #155. Amplitude decodes its stage background movies (songs/*/movie1-4.ipu), the
// front end's logo panels and a few other animated textures with the IPU: per picture it peeks a
// flags byte with FDEC, sets IPU_CTRL from it, issues IDEC with RGB16 output, and collects 16x16
// macroblocks through IPU_FROM. The stream format was checked against the game's own files with a
// prototype (every 128x128 picture decodes to exactly 64 macroblocks and stops on the next start
// code). Tables and the dequantisation follow ISO 13818-2; the colour conversion and alpha rules
// follow PCSX2's IPU.
namespace
{
    constexpr uint32_t kIpuCmd = 0x10002000u;
    constexpr uint32_t kIpuCtrl = 0x10002010u;
    constexpr uint32_t kIpuBp = 0x10002020u;
    constexpr uint32_t kIpuTop = 0x10002030u;

    constexpr uint32_t kFromChcr = 0x1000B000u, kFromMadr = 0x1000B010u, kFromQwc = 0x1000B020u;
    constexpr uint32_t kToChcr = 0x1000B400u, kToMadr = 0x1000B410u, kToQwc = 0x1000B420u, kToTadr = 0x1000B430u;
    constexpr uint32_t kToAsr0 = 0x1000B440u, kToAsr1 = 0x1000B450u;

    constexpr uint32_t kCtrlEcd = 1u << 14;
    constexpr uint32_t kCtrlScd = 1u << 15;
    constexpr uint32_t kCtrlParams = 0x07FF0000u;

    uint32_t idp(uint32_t ctrl) { return (ctrl >> 16) & 3u; }
    bool alternateScan(uint32_t ctrl) { return ((ctrl >> 20) & 1u) != 0u; }
    bool intraVlcFormat(uint32_t ctrl) { return ((ctrl >> 21) & 1u) != 0u; }
    bool qscaleType(uint32_t ctrl) { return ((ctrl >> 22) & 1u) != 0u; }
    bool mpeg1(uint32_t ctrl) { return ((ctrl >> 23) & 1u) != 0u; }

    constexpr uint8_t kZigzag[64] = {0, 1, 8, 16, 9, 2, 3, 10, 17, 24, 32, 25, 18, 11, 4, 5, 12, 19, 26, 33, 40, 48,
                                     41, 34, 27, 20, 13, 6, 7, 14, 21, 28, 35, 42, 49, 56, 57, 50, 43, 36, 29, 22,
                                     15, 23, 30, 37, 44, 51, 58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55,
                                     62, 63};
    constexpr uint8_t kAlternate[64] = {0, 8, 16, 24, 1, 9, 2, 10, 17, 25, 32, 40, 48, 56, 57, 49, 41, 33, 26, 18, 3,
                                        11, 4, 12, 19, 27, 34, 42, 50, 58, 35, 43, 51, 59, 20, 28, 5, 13, 6, 14, 21,
                                        29, 36, 44, 52, 60, 37, 45, 53, 61, 22, 30, 7, 15, 23, 31, 38, 46, 54, 62, 39,
                                        47, 55, 63};
    constexpr uint8_t kNonLinearQscale[32] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 10, 12, 14, 16, 18, 20, 22,
                                              24, 28, 32, 36, 40, 44, 48, 52, 56, 64, 72, 80, 88, 96, 104, 112};
    // The MPEG-2 default intra matrix, in raster order.
    constexpr uint8_t kDefaultIntraRaster[64] = {8, 16, 19, 22, 26, 27, 29, 34, 16, 16, 22, 24, 27, 29, 34, 37,
                                                 19, 22, 26, 27, 29, 34, 34, 38, 22, 22, 26, 27, 29, 34, 37, 40,
                                                 22, 26, 27, 29, 32, 35, 40, 48, 26, 27, 29, 32, 35, 40, 48, 58,
                                                 26, 27, 29, 34, 38, 46, 56, 69, 27, 29, 35, 38, 46, 56, 69, 83};
}

// A variable-length code table decoded through a 16-bit window.
enum class IpuVlcKind : uint8_t
{
    Invalid,
    Value,     // run/level (DCT) or the value itself (a = value)
    Eob,
    Escape,    // DCT escape, or macroblock_escape
    Stuffing,  // macroblock_stuffing
};

struct IpuVlcEntry
{
    uint8_t length = 0;
    IpuVlcKind kind = IpuVlcKind::Invalid;
    uint8_t a = 0; // run, or value
    uint8_t b = 0; // level
};

struct IpuVlcTable
{
    std::array<IpuVlcEntry, 65536> entries{};
    // The same codes indexed by the top 11 bits (8 KB instead of 256 KB): every code of 11 bits
    // or fewer covers whole 32-entry blocks of `entries`, so one probe settles it. Invalid here
    // means "longer code or no code" - look in `entries`. The five full tables are 1.25 MB, past
    // L2, and decodeVlc was the EE thread's biggest function in the song backgrounds (session 18).
    std::array<IpuVlcEntry, 2048> fast{};

    void buildFast()
    {
        for (size_t i = 0; i < fast.size(); ++i)
        {
            const IpuVlcEntry &e = entries[i << 5];
            fast[i] = (e.kind != IpuVlcKind::Invalid && e.length <= 11u) ? e : IpuVlcEntry{};
        }
    }
};

namespace
{
    struct Code
    {
        const char *bits;
        IpuVlcKind kind;
        uint8_t a;
        uint8_t b;
    };

    void addCodes(IpuVlcTable &table, const Code *codes, size_t count)
    {
        for (size_t i = 0; i < count; ++i)
        {
            const size_t length = std::strlen(codes[i].bits);
            uint32_t code = 0;
            for (size_t k = 0; k < length; ++k)
                code = (code << 1) | (codes[i].bits[k] == '1' ? 1u : 0u);
            const uint32_t first = code << (16u - length);
            const uint32_t span = 1u << (16u - length);
            for (uint32_t j = 0; j < span; ++j)
            {
                IpuVlcEntry &e = table.entries[first + j];
                e.length = static_cast<uint8_t>(length);
                e.kind = codes[i].kind;
                e.a = codes[i].a;
                e.b = codes[i].b;
            }
        }
    }

    constexpr IpuVlcKind V = IpuVlcKind::Value;

    // Table B-1, macroblock_address_increment.
    const Code kMbaCodes[] = {
        {"1", V, 1, 0}, {"011", V, 2, 0}, {"010", V, 3, 0}, {"0011", V, 4, 0}, {"0010", V, 5, 0},
        {"00011", V, 6, 0}, {"00010", V, 7, 0}, {"0000111", V, 8, 0}, {"0000110", V, 9, 0},
        {"00001011", V, 10, 0}, {"00001010", V, 11, 0}, {"00001001", V, 12, 0}, {"00001000", V, 13, 0},
        {"00000111", V, 14, 0}, {"00000110", V, 15, 0}, {"0000010111", V, 16, 0}, {"0000010110", V, 17, 0},
        {"0000010101", V, 18, 0}, {"0000010100", V, 19, 0}, {"0000010011", V, 20, 0}, {"0000010010", V, 21, 0},
        {"00000100011", V, 22, 0}, {"00000100010", V, 23, 0}, {"00000100001", V, 24, 0},
        {"00000100000", V, 25, 0}, {"00000011111", V, 26, 0}, {"00000011110", V, 27, 0},
        {"00000011101", V, 28, 0}, {"00000011100", V, 29, 0}, {"00000011011", V, 30, 0},
        {"00000011010", V, 31, 0}, {"00000011001", V, 32, 0}, {"00000011000", V, 33, 0},
        {"00000001000", IpuVlcKind::Escape, 0, 0}, {"00000001111", IpuVlcKind::Stuffing, 0, 0},
    };
    // Tables B-12 / B-13, dct_dc_size_luminance / _chrominance.
    const Code kDcLumCodes[] = {
        {"100", V, 0, 0}, {"00", V, 1, 0}, {"01", V, 2, 0}, {"101", V, 3, 0}, {"110", V, 4, 0},
        {"1110", V, 5, 0}, {"11110", V, 6, 0}, {"111110", V, 7, 0}, {"1111110", V, 8, 0},
        {"11111110", V, 9, 0}, {"111111110", V, 10, 0}, {"111111111", V, 11, 0},
    };
    const Code kDcChrCodes[] = {
        {"00", V, 0, 0}, {"01", V, 1, 0}, {"10", V, 2, 0}, {"110", V, 3, 0}, {"1110", V, 4, 0},
        {"11110", V, 5, 0}, {"111110", V, 6, 0}, {"1111110", V, 7, 0}, {"11111110", V, 8, 0},
        {"111111110", V, 9, 0}, {"1111111110", V, 10, 0}, {"1111111111", V, 11, 0},
    };
    // Codes of 12+ bits that tables B-14 and B-15 share (sign bit not included).
    const Code kDctShared[] = {
        {"000000011100", V, 3, 3}, {"000000010010", V, 4, 3}, {"000000011110", V, 6, 2},
        {"000000010101", V, 7, 2}, {"000000010001", V, 8, 2}, {"000000011111", V, 17, 1},
        {"000000011010", V, 18, 1}, {"000000011001", V, 19, 1}, {"000000010111", V, 20, 1},
        {"000000010110", V, 21, 1},
        {"0000000010110", V, 1, 6}, {"0000000010101", V, 1, 7}, {"0000000010100", V, 2, 5},
        {"0000000010011", V, 3, 4}, {"0000000010010", V, 5, 3}, {"0000000010001", V, 9, 2},
        {"0000000010000", V, 10, 2}, {"0000000011111", V, 22, 1}, {"0000000011110", V, 23, 1},
        {"0000000011101", V, 24, 1}, {"0000000011100", V, 25, 1}, {"0000000011011", V, 26, 1},
        {"00000000011111", V, 0, 16}, {"00000000011110", V, 0, 17}, {"00000000011101", V, 0, 18},
        {"00000000011100", V, 0, 19}, {"00000000011011", V, 0, 20}, {"00000000011010", V, 0, 21},
        {"00000000011001", V, 0, 22}, {"00000000011000", V, 0, 23}, {"00000000010111", V, 0, 24},
        {"00000000010110", V, 0, 25}, {"00000000010101", V, 0, 26}, {"00000000010100", V, 0, 27},
        {"00000000010011", V, 0, 28}, {"00000000010010", V, 0, 29}, {"00000000010001", V, 0, 30},
        {"00000000010000", V, 0, 31},
        {"000000000011000", V, 0, 32}, {"000000000010111", V, 0, 33}, {"000000000010110", V, 0, 34},
        {"000000000010101", V, 0, 35}, {"000000000010100", V, 0, 36}, {"000000000010011", V, 0, 37},
        {"000000000010010", V, 0, 38}, {"000000000010001", V, 0, 39}, {"000000000010000", V, 0, 40},
        {"000000000011111", V, 1, 8}, {"000000000011110", V, 1, 9}, {"000000000011101", V, 1, 10},
        {"000000000011100", V, 1, 11}, {"000000000011011", V, 1, 12}, {"000000000011010", V, 1, 13},
        {"000000000011001", V, 1, 14},
        {"0000000000010011", V, 1, 15}, {"0000000000010010", V, 1, 16}, {"0000000000010001", V, 1, 17},
        {"0000000000010000", V, 1, 18}, {"0000000000010100", V, 6, 3}, {"0000000000011010", V, 11, 2},
        {"0000000000011001", V, 12, 2}, {"0000000000011000", V, 13, 2}, {"0000000000010111", V, 14, 2},
        {"0000000000010110", V, 15, 2}, {"0000000000010101", V, 16, 2}, {"0000000000011111", V, 27, 1},
        {"0000000000011110", V, 28, 1}, {"0000000000011101", V, 29, 1}, {"0000000000011100", V, 30, 1},
        {"0000000000011011", V, 31, 1},
    };
    // Table B-14 (intra_vlc_format 0), the part not shared with B-15.
    const Code kB14[] = {
        {"10", IpuVlcKind::Eob, 0, 0}, {"11", V, 0, 1}, {"011", V, 1, 1}, {"0100", V, 0, 2}, {"0101", V, 2, 1},
        {"00101", V, 0, 3}, {"00111", V, 3, 1}, {"00110", V, 4, 1}, {"000110", V, 1, 2}, {"000111", V, 5, 1},
        {"000101", V, 6, 1}, {"000100", V, 7, 1}, {"0000110", V, 0, 4}, {"0000100", V, 2, 2},
        {"0000111", V, 8, 1}, {"0000101", V, 9, 1}, {"000001", IpuVlcKind::Escape, 0, 0},
        {"00100110", V, 0, 5}, {"00100001", V, 0, 6}, {"00100101", V, 1, 3}, {"00100100", V, 3, 2},
        {"00100111", V, 10, 1}, {"00100011", V, 11, 1}, {"00100010", V, 12, 1}, {"00100000", V, 13, 1},
        {"0000001010", V, 0, 7}, {"0000001100", V, 1, 4}, {"0000001011", V, 2, 3}, {"0000001111", V, 4, 2},
        {"0000001001", V, 5, 2}, {"0000001110", V, 14, 1}, {"0000001101", V, 15, 1}, {"0000001000", V, 16, 1},
        {"000000011101", V, 0, 8}, {"000000011000", V, 0, 9}, {"000000010011", V, 0, 10},
        {"000000010000", V, 0, 11}, {"000000011011", V, 1, 5}, {"000000010100", V, 2, 4},
        {"0000000011010", V, 0, 12}, {"0000000011001", V, 0, 13}, {"0000000011000", V, 0, 14},
        {"0000000010111", V, 0, 15},
    };
    // Table B-15 (intra_vlc_format 1), the part not shared with B-14.
    const Code kB15[] = {
        {"0110", IpuVlcKind::Eob, 0, 0}, {"10", V, 0, 1}, {"010", V, 1, 1}, {"110", V, 0, 2}, {"00101", V, 2, 1},
        {"0111", V, 0, 3}, {"00111", V, 3, 1}, {"000110", V, 4, 1}, {"00110", V, 1, 2}, {"000111", V, 5, 1},
        {"0000110", V, 6, 1}, {"0000100", V, 7, 1}, {"11100", V, 0, 4}, {"0000111", V, 2, 2},
        {"0000101", V, 8, 1}, {"1111000", V, 9, 1}, {"000001", IpuVlcKind::Escape, 0, 0},
        {"11101", V, 0, 5}, {"000101", V, 0, 6}, {"1111001", V, 1, 3}, {"00100110", V, 3, 2},
        {"1111010", V, 10, 1}, {"00100001", V, 11, 1}, {"00100101", V, 12, 1}, {"00100100", V, 13, 1},
        {"000100", V, 0, 7}, {"00100111", V, 1, 4}, {"11111100", V, 2, 3}, {"11111101", V, 4, 2},
        {"000000100", V, 5, 2}, {"000000101", V, 14, 1}, {"000000111", V, 15, 1}, {"0000001101", V, 16, 1},
        {"1111011", V, 0, 8}, {"1111100", V, 0, 9}, {"00100011", V, 0, 10}, {"00100010", V, 0, 11},
        {"00100000", V, 1, 5}, {"0000001100", V, 2, 4},
        {"11111010", V, 0, 12}, {"11111011", V, 0, 13}, {"11111110", V, 0, 14}, {"11111111", V, 0, 15},
    };

    struct IpuTables
    {
        IpuVlcTable mba, dcLum, dcChr, b14, b15;
        float cosTable[8][8]; // [x][u], with the 1/sqrt(2) on u = 0
        IpuTables()
        {
            addCodes(mba, kMbaCodes, std::size(kMbaCodes));
            addCodes(dcLum, kDcLumCodes, std::size(kDcLumCodes));
            addCodes(dcChr, kDcChrCodes, std::size(kDcChrCodes));
            addCodes(b14, kB14, std::size(kB14));
            addCodes(b14, kDctShared, std::size(kDctShared));
            addCodes(b15, kB15, std::size(kB15));
            // B-15 shares only the codes B-14 does not redefine above (the (0,12..15) codes differ).
            for (const Code &c : kDctShared)
                if (!(c.a == 0 && c.b >= 12 && c.b <= 15))
                    addCodes(b15, &c, 1);
            for (IpuVlcTable *table : {&mba, &dcLum, &dcChr, &b14, &b15})
                table->buildFast();
            const double pi = 3.14159265358979323846;
            for (int x = 0; x < 8; ++x)
                for (int u = 0; u < 8; ++u)
                    cosTable[x][u] = static_cast<float>(std::cos((2 * x + 1) * u * pi / 16.0) * (u == 0 ? std::sqrt(0.5) : 1.0) / 2.0);
        }
    };

    const IpuTables &tables()
    {
        static const IpuTables s_tables;
        return s_tables;
    }

    // The reference IDCT (PS2X_IPU_VERIFY checks the SIMD one below against it).
    void idct8x8Reference(const int16_t in[64], uint8_t out[64])
    {
        const IpuTables &t = tables();
        float tmp[64];
        for (int v = 0; v < 8; ++v)
            for (int x = 0; x < 8; ++x)
            {
                float s = 0.0f;
                for (int u = 0; u < 8; ++u)
                    s += static_cast<float>(in[v * 8 + u]) * t.cosTable[x][u];
                tmp[v * 8 + x] = s;
            }
        for (int x = 0; x < 8; ++x)
            for (int y = 0; y < 8; ++y)
            {
                float s = 0.0f;
                for (int v = 0; v < 8; ++v)
                    s += tmp[v * 8 + x] * t.cosTable[y][v];
                const int value = static_cast<int>(std::floor(s + 0.5f));
                out[y * 8 + x] = static_cast<uint8_t>(std::clamp(value, 0, 255));
            }
    }

    // The same transform four lanes at a time (session 17: the scalar one was ~1.8% of the EE thread
    // once the stage videos decoded). Every output lane runs the reference's float operations in
    // the reference's order - products summed over u (then v) from 0 to 7, no FMA on this build -
    // so the result is bit-identical. floor(s + 0.5) clamped to 0..255 becomes truncate + saturating
    // packs: they differ only below zero, where both clamp to 0, and |s| stays far below 2^31.
    struct IdctColumns
    {
        __m128 cosT[8][2]; // cosT[u] = cosTable[x][u] for x = 0..3 and 4..7
        IdctColumns()
        {
            const IpuTables &t = tables();
            for (int u = 0; u < 8; ++u)
            {
                cosT[u][0] = _mm_setr_ps(t.cosTable[0][u], t.cosTable[1][u], t.cosTable[2][u], t.cosTable[3][u]);
                cosT[u][1] = _mm_setr_ps(t.cosTable[4][u], t.cosTable[5][u], t.cosTable[6][u], t.cosTable[7][u]);
            }
        }
    };

    const IdctColumns &idctColumns()
    {
        static const IdctColumns s_columns;
        return s_columns;
    }

    void idct8x8Simd(const IdctColumns &c, const float cosTable[8][8], const int16_t in[64], uint8_t out[64])
    {
        __m128 rows[8][2]; // rows[v] = tmp[v * 8 + x], x = 0..3 and 4..7
        for (int v = 0; v < 8; ++v)
        {
            __m128 lo = _mm_setzero_ps();
            __m128 hi = _mm_setzero_ps();
            for (int u = 0; u < 8; ++u)
            {
                const __m128 coefficient = _mm_set1_ps(static_cast<float>(in[v * 8 + u]));
                lo = _mm_add_ps(lo, _mm_mul_ps(coefficient, c.cosT[u][0]));
                hi = _mm_add_ps(hi, _mm_mul_ps(coefficient, c.cosT[u][1]));
            }
            rows[v][0] = lo;
            rows[v][1] = hi;
        }
        const __m128 half = _mm_set1_ps(0.5f);
        for (int y = 0; y < 8; ++y)
        {
            __m128 lo = _mm_setzero_ps();
            __m128 hi = _mm_setzero_ps();
            for (int v = 0; v < 8; ++v)
            {
                const __m128 weight = _mm_set1_ps(cosTable[y][v]);
                lo = _mm_add_ps(lo, _mm_mul_ps(rows[v][0], weight));
                hi = _mm_add_ps(hi, _mm_mul_ps(rows[v][1], weight));
            }
            const __m128i ilo = _mm_cvttps_epi32(_mm_add_ps(lo, half));
            const __m128i ihi = _mm_cvttps_epi32(_mm_add_ps(hi, half));
            const __m128i words = _mm_packs_epi32(ilo, ihi);
            const __m128i bytes = _mm_packus_epi16(words, words);
            _mm_storel_epi64(reinterpret_cast<__m128i *>(out + y * 8), bytes);
        }
    }

    // PS2X_IPU_VERIFY=1: run the reference IDCT beside the SIMD one on every block and report
    // mismatches every 4096 blocks.
    const bool g_ipuVerify = []()
    {
        const char *value = std::getenv("PS2X_IPU_VERIFY");
        return value != nullptr && *value != 0 && *value != '0';
    }();
    // PS2X_IPU_VERIFY=2: the positive control for the vlc/bits/csc checks below - each compares a
    // deliberately perturbed fast result, so every one of them must report mismatches.
    const bool g_ipuVerifyPoison = []()
    {
        const char *value = std::getenv("PS2X_IPU_VERIFY");
        return value != nullptr && value[0] == '2';
    }();

    // Session 18: the fast paths added to the bit reader, the VLC lookup and the colour conversion
    // are each checked against the code they replaced, every call, under PS2X_IPU_VERIFY.
    struct VerifyTally
    {
        const char *name;
        uint64_t checks = 0u;
        uint64_t mismatches = 0u;
    };

    void verifyNote(VerifyTally &tally, bool mismatch)
    {
        if (mismatch)
            ++tally.mismatches;
        if ((++tally.checks & 0xFFFFu) == 0u)
            std::fprintf(stderr, "[ipu-verify] %s checks=%llu mismatches=%llu\n", tally.name,
                         static_cast<unsigned long long>(tally.checks), static_cast<unsigned long long>(tally.mismatches));
    }

    void idct8x8(const int16_t in[64], uint8_t out[64])
    {
        static const IdctColumns &s_columns = idctColumns();
        static const IpuTables &s_tables = tables();
        idct8x8Simd(s_columns, s_tables.cosTable, in, out);
        if (g_ipuVerify)
        {
            static uint64_t s_blocks = 0u, s_mismatches = 0u;
            uint8_t reference[64];
            idct8x8Reference(in, reference);
            if (std::memcmp(reference, out, 64u) != 0)
                ++s_mismatches;
            if ((++s_blocks & 4095u) == 0u)
                std::fprintf(stderr, "[ipu-verify] idct blocks=%llu mismatches=%llu\n",
                             static_cast<unsigned long long>(s_blocks), static_cast<unsigned long long>(s_mismatches));
        }
    }

    // PS2X_IPU_LOG=<n>: print the first n IPU commands, channel starts and IDEC results.
    uint32_t &ipuLogBudget()
    {
        static uint32_t s_budget = []()
        {
            const char *value = std::getenv("PS2X_IPU_LOG");
            return (value != nullptr && *value != 0) ? static_cast<uint32_t>(std::strtoul(value, nullptr, 0)) : 0u;
        }();
        return s_budget;
    }

    bool ipuLog()
    {
        uint32_t &budget = ipuLogBudget();
        if (budget == 0u)
            return false;
        --budget;
        return true;
    }

    bool warnOnce(bool &flag)
    {
        const bool first = !flag;
        flag = true;
        return first;
    }
}

Ps2Ipu::Ps2Ipu(Bus bus) : m_bus(std::move(bus))
{
    for (int i = 0; i < 64; ++i)
    {
        m_iq[i] = kDefaultIntraRaster[kZigzag[i]];
        m_niq[i] = 16;
    }
}

void Ps2Ipu::reset()
{
    m_in.clear();
    m_bit = 0;
    m_out.clear();
    m_outRead = 0;
    m_ctrl = 0;
    m_cmdData = 0;
}

// ---------------------------------------------------------------------------------------------
// Input: bits come from the buffer, which takes a qword from IPU_TO only when it runs dry.

bool Ps2Ipu::pullQword()
{
    for (int guard = 0; guard < 256 && m_toActive; ++guard)
    {
        const uint32_t qwc = m_bus.readDmaReg(kToQwc) & 0xFFFFu;
        if (qwc != 0u)
        {
            const uint32_t madr = m_bus.readDmaReg(kToMadr);
            uint8_t q[16];
            if (!m_bus.readQword(madr, q))
            {
                static bool s_warned = false;
                if (warnOnce(s_warned))
                    std::fprintf(stderr, "[ipu] IPU_TO read from unmapped 0x%08X\n", madr);
                m_toActive = false;
                return false;
            }
            m_in.insert(m_in.end(), q, q + 16);
            m_bus.writeDmaReg(kToMadr, madr + 16u);
            m_bus.writeDmaReg(kToQwc, qwc - 1u);
            const uint32_t chcr = m_bus.readDmaReg(kToChcr);
            if (qwc - 1u == 0u && (((chcr >> 2) & 3u) != 1u || m_toChainEnded))
            {
                m_toActive = false;
                m_bus.writeDmaReg(kToChcr, chcr & ~0x100u);
                m_bus.completeChannel(4u);
            }
            return true;
        }

        uint32_t chcr = m_bus.readDmaReg(kToChcr);
        if (((chcr >> 2) & 3u) != 1u || m_toChainEnded)
        {
            m_toActive = false;
            m_bus.writeDmaReg(kToChcr, chcr & ~0x100u);
            m_bus.completeChannel(4u);
            return false;
        }

        // Source chain: read the next tag.
        const uint32_t tadr = m_bus.readDmaReg(kToTadr);
        uint8_t tagBytes[16];
        if (!m_bus.readQword(tadr, tagBytes))
        {
            m_toActive = false;
            return false;
        }
        uint64_t tag = 0;
        std::memcpy(&tag, tagBytes, sizeof(tag));
        const uint32_t tagQwc = static_cast<uint32_t>(tag & 0xFFFFu);
        const uint32_t id = static_cast<uint32_t>((tag >> 28) & 7u);
        const bool irq = ((tag >> 31) & 1u) != 0u;
        const uint32_t addr = static_cast<uint32_t>(tag >> 32) & 0x7FFFFFF0u;
        chcr = (chcr & 0xFFFFu) | (static_cast<uint32_t>(tag >> 16) & 0xFFFFu) << 16;
        m_bus.writeDmaReg(kToChcr, chcr);
        switch (id)
        {
        case 0: // refe
            m_bus.writeDmaReg(kToMadr, addr);
            m_bus.writeDmaReg(kToTadr, tadr + 16u);
            m_toChainEnded = true;
            break;
        case 1: // cnt
            m_bus.writeDmaReg(kToMadr, tadr + 16u);
            m_bus.writeDmaReg(kToTadr, tadr + 16u + tagQwc * 16u);
            break;
        case 2: // next
            m_bus.writeDmaReg(kToMadr, tadr + 16u);
            m_bus.writeDmaReg(kToTadr, addr);
            break;
        case 3: // ref
        case 4: // refs
            m_bus.writeDmaReg(kToMadr, addr);
            m_bus.writeDmaReg(kToTadr, tadr + 16u);
            break;
        case 5: // call
        {
            const uint32_t asp = (chcr >> 4) & 3u;
            if (asp < 2u)
            {
                m_bus.writeDmaReg(asp == 0u ? kToAsr0 : kToAsr1, tadr + 16u + tagQwc * 16u);
                m_bus.writeDmaReg(kToChcr, (chcr & ~0x30u) | ((asp + 1u) << 4));
            }
            m_bus.writeDmaReg(kToMadr, tadr + 16u);
            m_bus.writeDmaReg(kToTadr, addr);
            break;
        }
        case 6: // ret
        {
            const uint32_t asp = (chcr >> 4) & 3u;
            m_bus.writeDmaReg(kToMadr, tadr + 16u);
            if (asp > 0u)
            {
                m_bus.writeDmaReg(kToTadr, m_bus.readDmaReg(asp == 2u ? kToAsr1 : kToAsr0));
                m_bus.writeDmaReg(kToChcr, (chcr & ~0x30u) | ((asp - 1u) << 4));
            }
            else
                m_toChainEnded = true;
            break;
        }
        default: // end
            m_bus.writeDmaReg(kToMadr, tadr + 16u);
            m_toChainEnded = true;
            break;
        }
        if (irq && (chcr & 0x80u) != 0u)
            m_toChainEnded = true;
        m_bus.writeDmaReg(kToQwc, tagQwc);
    }
    return false;
}

void Ps2Ipu::topUpFifo()
{
    while (m_toActive && queuedQwords() < 8u)
    {
        if (!pullQword())
            break;
    }
}

bool Ps2Ipu::ensureBits(uint32_t count)
{
    while (m_in.size() * 8u < m_bit + count)
    {
        if (!pullQword())
        {
            ++m_stats.underruns;
            return false;
        }
    }
    return true;
}

uint32_t Ps2Ipu::peekBits(uint32_t count)
{
    if (count == 0u)
        return 0u;
    ensureBits(count);
    const size_t firstByte = m_bit >> 3;
    if (firstByte + 8u <= m_in.size())
    {
        // All eight bytes present: one load and a byte swap (the stream is MSB first) instead of
        // five bounds-checked byte loads. count <= 32 and the bit offset <= 7, so the shift is >= 25.
        uint64_t word;
        std::memcpy(&word, m_in.data() + firstByte, sizeof(word));
#if defined(_MSC_VER)
        word = _byteswap_uint64(word);
#else
        word = __builtin_bswap64(word);
#endif
        const uint32_t shift64 = 64u - (m_bit & 7u) - count;
        const uint32_t value = static_cast<uint32_t>((word >> shift64) & ((count == 32u) ? 0xFFFFFFFFull : ((1ull << count) - 1ull)));
        if (!g_ipuVerify)
            return value;
        static VerifyTally s_bits{"bits"};
        uint64_t window = 0;
        for (size_t i = 0; i < 5; ++i)
            window = (window << 8) | m_in[firstByte + i];
        const uint32_t slow = static_cast<uint32_t>((window >> (40u - (m_bit & 7u) - count)) &
                                                    ((count == 32u) ? 0xFFFFFFFFull : ((1ull << count) - 1ull)));
        verifyNote(s_bits, (g_ipuVerifyPoison ? (value ^ 1u) : value) != slow);
        return value;
    }
    uint64_t window = 0;
    for (size_t i = 0; i < 5; ++i)
    {
        const size_t index = firstByte + i;
        window = (window << 8) | (index < m_in.size() ? m_in[index] : 0u);
    }
    const uint32_t shift = 40u - (m_bit & 7u) - count;
    return static_cast<uint32_t>((window >> shift) & ((count == 32u) ? 0xFFFFFFFFull : ((1ull << count) - 1ull)));
}

void Ps2Ipu::skipBits(uint32_t count)
{
    ensureBits(count);
    m_bit += count;
    dropConsumed();
}

uint32_t Ps2Ipu::getBits(uint32_t count)
{
    const uint32_t value = peekBits(count);
    m_bit += count;
    dropConsumed();
    return value;
}

void Ps2Ipu::dropConsumed()
{
    const uint32_t whole = std::min<uint32_t>(m_bit / 128u, queuedQwords());
    if (whole != 0u)
    {
        m_in.erase(m_in.begin(), m_in.begin() + static_cast<std::ptrdiff_t>(whole) * 16);
        m_bit -= whole * 128u;
    }
}

const IpuVlcEntry *Ps2Ipu::decodeVlc(const IpuVlcTable &table)
{
    const uint32_t window = peekBits(16);
    const IpuVlcEntry *e = &table.fast[window >> 5];
    if (e->kind == IpuVlcKind::Invalid)
    {
        e = &table.entries[window];
        if (e->kind == IpuVlcKind::Invalid)
            return nullptr;
    }
    else if (g_ipuVerify)
    {
        static VerifyTally s_vlc{"vlc"};
        const IpuVlcEntry &full = table.entries[window];
        const uint8_t length = static_cast<uint8_t>(e->length + (g_ipuVerifyPoison ? 1u : 0u));
        verifyNote(s_vlc, full.kind != e->kind || full.length != length || full.a != e->a || full.b != e->b);
    }
    skipBits(e->length);
    return e;
}

// ---------------------------------------------------------------------------------------------
// Registers and commands

void Ps2Ipu::writeInFifo(const uint8_t qword[16])
{
    m_in.insert(m_in.end(), qword, qword + 16);
}

bool Ps2Ipu::readOutFifo(uint8_t qword[16])
{
    if (m_out.size() - m_outRead < 16u)
        return false;
    std::memcpy(qword, m_out.data() + m_outRead, 16);
    m_outRead += 16u;
    return true;
}

void Ps2Ipu::writeRegister(uint32_t address, uint32_t value)
{
    switch (address)
    {
    case kIpuCmd:
    {
        // The EE thread runs guest code with the R5900's float mode (round toward zero, FTZ/DAZ -
        // ps2_fpu_host.h); the float IDCT keeps the host's, so decoding is unchanged by it.
        Ps2HostFpuScope hostFpu;
        execute(value);
        break;
    }
    case kIpuCtrl:
        if ((value & (1u << 30)) != 0u)
            reset();
        m_ctrl = (m_ctrl & ~kCtrlParams) | (value & kCtrlParams);
        break;
    default:
        break;
    }
}

uint32_t Ps2Ipu::readRegister(uint32_t address)
{
    const uint32_t queued = queuedQwords();
    const uint32_t fp = std::min<uint32_t>(queued, 2u);
    const uint32_t ifc = std::min<uint32_t>(queued - fp, 15u);
    switch (address)
    {
    case kIpuCmd:
        return m_cmdData;
    case kIpuCtrl:
    {
        const uint32_t ofc = static_cast<uint32_t>(std::min<size_t>((m_out.size() - m_outRead) / 16u, 15u));
        return (m_ctrl & (kCtrlParams | kCtrlEcd | kCtrlScd)) | (ofc << 4) | ifc;
    }
    case kIpuBp:
        return (m_bit & 0x7Fu) | (ifc << 8) | (fp << 16);
    case kIpuTop:
        return peekBits(32);
    default:
        return 0u; // the upper words: BUSY is never set
    }
}

void Ps2Ipu::execute(uint32_t command)
{
    const uint32_t code = command >> 28;
    m_ctrl &= ~(kCtrlEcd | kCtrlScd);
    if (ipuLog())
        std::fprintf(stderr, "[ipu] cmd 0x%08X (op %u) queued=%u bit=%u to=%d from=%d toQwc=%u toMadr=0x%X\n", command, code,
                     queuedQwords(), m_bit, m_toActive ? 1 : 0, m_fromActive ? 1 : 0,
                     m_bus.readDmaReg(kToQwc), m_bus.readDmaReg(kToMadr));
    switch (code)
    {
    case 0: // BCLR: empty the input FIFO; the bit pointer applies to the next qword in
        m_in.clear();
        m_bit = command & 0x7Fu;
        break;
    case 1: // IDEC
        idec(command);
        break;
    case 4: // FDEC: skip FB bits, then read (without consuming) the next 32
        skipBits(command & 0x3Fu);
        m_cmdData = peekBits(32);
        break;
    case 5: // SETIQ
    {
        skipBits(command & 0x3Fu);
        uint8_t *matrix = ((command >> 27) & 1u) ? m_niq : m_iq;
        for (int i = 0; i < 64; ++i)
            matrix[i] = static_cast<uint8_t>(getBits(8));
        break;
    }
    case 6: // SETVQ
        skipBits(command & 0x3Fu);
        for (uint16_t &entry : m_vqclut)
            entry = static_cast<uint16_t>(getBits(16));
        break;
    case 9: // SETTH
        m_th0 = command & 0x1FFu;
        m_th1 = (command >> 16) & 0x1FFu;
        break;
    default:
    {
        static bool s_warned[16] = {};
        if (warnOnce(s_warned[code]))
            std::fprintf(stderr, "[ipu] command %u (0x%08X) is not implemented\n", code, command);
        break;
    }
    }
    topUpFifo();
}

// ---------------------------------------------------------------------------------------------
// IDEC: intra macroblocks, colour-converted, until a start code.

bool Ps2Ipu::decodeIntraBlock(int component, int16_t out[64])
{
    const IpuTables &t = tables();
    const IpuVlcEntry *dcSize = decodeVlc(component == 0 ? t.dcLum : t.dcChr);
    if (dcSize == nullptr)
        return false;
    const uint32_t size = dcSize->a;
    int diff = 0;
    if (size != 0u)
    {
        const int v = static_cast<int>(getBits(size));
        diff = (v >= (1 << (size - 1u))) ? v : v - (1 << size) + 1;
    }
    m_dcPred[component] += diff;

    std::memset(out, 0, 64 * sizeof(int16_t));
    const uint32_t ctrl = m_ctrl;
    const uint8_t *scan = alternateScan(ctrl) ? kAlternate : kZigzag;
    const bool mp1 = mpeg1(ctrl);
    const IpuVlcTable &table = intraVlcFormat(ctrl) ? t.b15 : t.b14;
    int sum = m_dcPred[component] * (8 >> idp(ctrl));
    out[0] = static_cast<int16_t>(sum);

    int i = 0;
    for (;;)
    {
        const IpuVlcEntry *code = decodeVlc(table);
        if (code == nullptr)
            return false;
        const IpuVlcEntry &e = *code;
        if (e.kind == IpuVlcKind::Eob)
            break;
        int run;
        int level;
        if (e.kind == IpuVlcKind::Escape)
        {
            run = static_cast<int>(getBits(6));
            if (mp1)
            {
                level = static_cast<int>(getBits(8));
                if (level == 0)
                    level = static_cast<int>(getBits(8));
                else if (level == 128)
                    level = static_cast<int>(getBits(8)) - 256;
                else if (level > 128)
                    level -= 256;
            }
            else
            {
                level = static_cast<int>(getBits(12));
                if (level >= 2048)
                    level -= 4096;
            }
        }
        else
        {
            run = e.a;
            level = e.b;
            if (getBits(1) != 0u)
                level = -level;
        }
        i += run + 1;
        if (i >= 64)
            return false;
        const int magnitude = std::abs(level) * m_qscale * m_iq[i];
        int value = magnitude / 16;
        if (mp1 && value != 0 && (value & 1) == 0)
            value -= 1;
        if (level < 0)
            value = -value;
        value = std::clamp(value, -2048, 2047);
        out[scan[i]] = static_cast<int16_t>(value);
        sum += value;
    }
    if (!mp1 && (sum & 1) == 0)
        out[63] ^= 1;
    return true;
}

void Ps2Ipu::convertMacroblockScalar(const uint8_t y[256], const uint8_t cb[64], const uint8_t cr[64],
                                     uint32_t th0, uint32_t th1, bool rgb16, uint8_t *out)
{
    uint8_t rgba[256][4];
    for (int py = 0; py < 16; ++py)
    {
        for (int px = 0; px < 16; ++px)
        {
            const int c = (py >> 1) * 8 + (px >> 1);
            const int lum = 0x12a * (static_cast<int>(y[py * 16 + px]) - 16);
            const int u = static_cast<int>(cb[c]) - 128;
            const int v = static_cast<int>(cr[c]) - 128;
            uint8_t *p = rgba[py * 16 + px];
            p[0] = static_cast<uint8_t>(std::clamp((lum + 0x198 * v) >> 8, 0, 255));
            p[1] = static_cast<uint8_t>(std::clamp((lum - 0x0d0 * v - 0x064 * u) >> 8, 0, 255));
            p[2] = static_cast<uint8_t>(std::clamp((lum + 0x204 * u) >> 8, 0, 255));
            p[3] = 0x80;
            if (th0 != 0u && p[0] < th0 && p[1] < th0 && p[2] < th0)
                p[0] = p[1] = p[2] = p[3] = 0;
            else if (th1 != 0u && p[0] < th1 && p[1] < th1 && p[2] < th1)
                p[3] = 0x40;
        }
    }
    if (!rgb16)
    {
        std::memcpy(out, rgba, sizeof(rgba));
        return;
    }
    for (int i = 0; i < 256; ++i)
    {
        const uint16_t pixel = static_cast<uint16_t>((rgba[i][0] >> 3) | ((rgba[i][1] >> 3) << 5) |
                                                     ((rgba[i][2] >> 3) << 10) | (rgba[i][3] == 0x40 ? 0x8000u : 0u));
        out[i * 2] = static_cast<uint8_t>(pixel & 0xFFu);
        out[i * 2 + 1] = static_cast<uint8_t>(pixel >> 8);
    }
}

// The same arithmetic 16 pixels (one row) at a time, 4.1% of the EE thread as scalar code in the
// song backgrounds (session 18). pmaddwd forms each channel's sum exactly in 32 bits from 16-bit
// (y - 16, u or v) pairs; the >> 8 is arithmetic like the scalar one on MSVC/GCC/Clang, and
// packs_epi32 + packus_epi16 then clamp to [0, 255] exactly as std::clamp does (every shifted sum
// is within +-500, so the first saturation never bites).
void Ps2Ipu::convertMacroblock(const uint8_t y[256], const uint8_t cb[64], const uint8_t cr[64],
                               uint32_t th0, uint32_t th1, bool rgb16, uint8_t *out)
{
    const __m128i zero = _mm_setzero_si128();
    const __m128i k16 = _mm_set1_epi16(16);
    const __m128i k128 = _mm_set1_epi16(128);
    // pmaddwd coefficient pairs, low half first: (y', v) -> R, (y', v) + (u, 0) -> G, (y', u) -> B.
    const __m128i cR = _mm_set1_epi32(static_cast<int>((0x198u << 16) | 0x12Au));
    const __m128i cGyv = _mm_set1_epi32(static_cast<int>((static_cast<uint32_t>(static_cast<uint16_t>(-0x0D0)) << 16) | 0x12Au));
    const __m128i cGu = _mm_set1_epi32(static_cast<int>(static_cast<uint16_t>(-0x064)));
    const __m128i cB = _mm_set1_epi32(static_cast<int>((0x204u << 16) | 0x12Au));
    // "every channel < th" is "max channel <= th - 1"; th >= 256 always holds, th == 0 never.
    const __m128i th0m1 = _mm_set1_epi8(static_cast<char>(th0 > 256u ? 255u : th0 - 1u));
    const __m128i th1m1 = _mm_set1_epi8(static_cast<char>(th1 > 256u ? 255u : th1 - 1u));
    const __m128i alphaOpaque = _mm_set1_epi8(static_cast<char>(0x80));
    const __m128i alphaHalf = _mm_set1_epi8(0x40);

    for (int py = 0; py < 16; ++py)
    {
        const __m128i y8 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(y + py * 16));
        const __m128i cb8 = _mm_loadl_epi64(reinterpret_cast<const __m128i *>(cb + (py >> 1) * 8));
        const __m128i cr8 = _mm_loadl_epi64(reinterpret_cast<const __m128i *>(cr + (py >> 1) * 8));
        const __m128i cbPair = _mm_unpacklo_epi8(cb8, cb8); // each chroma sample for two pixels
        const __m128i crPair = _mm_unpacklo_epi8(cr8, cr8);

        __m128i r16[2];
        __m128i g16[2];
        __m128i b16[2];
        for (int half = 0; half < 2; ++half)
        {
            const __m128i yw = _mm_sub_epi16(half == 0 ? _mm_unpacklo_epi8(y8, zero) : _mm_unpackhi_epi8(y8, zero), k16);
            const __m128i uw = _mm_sub_epi16(half == 0 ? _mm_unpacklo_epi8(cbPair, zero) : _mm_unpackhi_epi8(cbPair, zero), k128);
            const __m128i vw = _mm_sub_epi16(half == 0 ? _mm_unpacklo_epi8(crPair, zero) : _mm_unpackhi_epi8(crPair, zero), k128);
            __m128i r32[2];
            __m128i g32[2];
            __m128i b32[2];
            for (int quad = 0; quad < 2; ++quad)
            {
                const __m128i yv = quad == 0 ? _mm_unpacklo_epi16(yw, vw) : _mm_unpackhi_epi16(yw, vw);
                const __m128i yu = quad == 0 ? _mm_unpacklo_epi16(yw, uw) : _mm_unpackhi_epi16(yw, uw);
                const __m128i u0 = quad == 0 ? _mm_unpacklo_epi16(uw, zero) : _mm_unpackhi_epi16(uw, zero);
                r32[quad] = _mm_srai_epi32(_mm_madd_epi16(yv, cR), 8);
                g32[quad] = _mm_srai_epi32(_mm_add_epi32(_mm_madd_epi16(yv, cGyv), _mm_madd_epi16(u0, cGu)), 8);
                b32[quad] = _mm_srai_epi32(_mm_madd_epi16(yu, cB), 8);
            }
            r16[half] = _mm_packs_epi32(r32[0], r32[1]);
            g16[half] = _mm_packs_epi32(g32[0], g32[1]);
            b16[half] = _mm_packs_epi32(b32[0], b32[1]);
        }
        __m128i r = _mm_packus_epi16(r16[0], r16[1]);
        __m128i g = _mm_packus_epi16(g16[0], g16[1]);
        __m128i b = _mm_packus_epi16(b16[0], b16[1]);

        const __m128i maxc = _mm_max_epu8(_mm_max_epu8(r, g), b);
        const __m128i below0 = th0 != 0u ? _mm_cmpeq_epi8(_mm_min_epu8(maxc, th0m1), maxc) : zero;
        const __m128i below1 = th1 != 0u ? _mm_cmpeq_epi8(_mm_min_epu8(maxc, th1m1), maxc) : zero;
        const __m128i semi = _mm_andnot_si128(below0, below1); // alpha 0x40
        r = _mm_andnot_si128(below0, r);
        g = _mm_andnot_si128(below0, g);
        b = _mm_andnot_si128(below0, b);
        const __m128i a = _mm_andnot_si128(below0, _mm_or_si128(_mm_and_si128(semi, alphaHalf),
                                                                _mm_andnot_si128(semi, alphaOpaque)));

        if (!rgb16)
        {
            const __m128i rgLo = _mm_unpacklo_epi8(r, g);
            const __m128i rgHi = _mm_unpackhi_epi8(r, g);
            const __m128i baLo = _mm_unpacklo_epi8(b, a);
            const __m128i baHi = _mm_unpackhi_epi8(b, a);
            __m128i *row = reinterpret_cast<__m128i *>(out + py * 64);
            _mm_storeu_si128(row + 0, _mm_unpacklo_epi16(rgLo, baLo));
            _mm_storeu_si128(row + 1, _mm_unpackhi_epi16(rgLo, baLo));
            _mm_storeu_si128(row + 2, _mm_unpacklo_epi16(rgHi, baHi));
            _mm_storeu_si128(row + 3, _mm_unpackhi_epi16(rgHi, baHi));
            continue;
        }
        __m128i *row = reinterpret_cast<__m128i *>(out + py * 32);
        for (int part = 0; part < 2; ++part)
        {
            const __m128i rw = part == 0 ? _mm_unpacklo_epi8(r, zero) : _mm_unpackhi_epi8(r, zero);
            const __m128i gw = part == 0 ? _mm_unpacklo_epi8(g, zero) : _mm_unpackhi_epi8(g, zero);
            const __m128i bw = part == 0 ? _mm_unpacklo_epi8(b, zero) : _mm_unpackhi_epi8(b, zero);
            const __m128i hw = part == 0 ? _mm_unpacklo_epi8(semi, semi) : _mm_unpackhi_epi8(semi, semi);
            const __m128i pixel = _mm_or_si128(
                _mm_or_si128(_mm_srli_epi16(rw, 3), _mm_slli_epi16(_mm_srli_epi16(gw, 3), 5)),
                _mm_or_si128(_mm_slli_epi16(_mm_srli_epi16(bw, 3), 10), _mm_and_si128(hw, _mm_set1_epi16(static_cast<short>(0x8000)))));
            _mm_storeu_si128(row + part, pixel);
        }
    }
}

void Ps2Ipu::emitMacroblock(const uint8_t y[256], const uint8_t cb[64], const uint8_t cr[64], bool rgb16)
{
    alignas(16) uint8_t converted[1024];
    convertMacroblock(y, cb, cr, m_th0, m_th1, rgb16, converted);
    if (g_ipuVerify)
    {
        static VerifyTally s_csc{"csc"};
        uint8_t reference[1024];
        convertMacroblockScalar(y, cb, cr, m_th0, m_th1, rgb16, reference);
        if (g_ipuVerifyPoison)
            reference[0] ^= 1u;
        verifyNote(s_csc, std::memcmp(reference, converted, rgb16 ? 512u : 1024u) != 0);
    }
    pushOutput(converted, rgb16 ? 512u : 1024u);
}

void Ps2Ipu::idec(uint32_t command)
{
    skipBits(command & 0x3Fu);
    const uint32_t qsc = (command >> 16) & 0x1Fu;
    const bool dtd = ((command >> 24) & 1u) != 0u;
    const bool dte = ((command >> 26) & 1u) != 0u;
    const bool rgb16 = ((command >> 27) & 1u) != 0u;
    if (dte)
    {
        static bool s_warned = false;
        if (warnOnce(s_warned))
            std::fprintf(stderr, "[ipu] IDEC dithering (DTE) is not implemented; output undithered\n");
    }
    const uint32_t ctrl = m_ctrl;
    m_qscale = qscaleType(ctrl) ? kNonLinearQscale[qsc] : static_cast<int>(qsc * 2u);
    const int dcReset = 128 << idp(ctrl);
    m_dcPred[0] = m_dcPred[1] = m_dcPred[2] = dcReset;
    ++m_stats.idecPictures;

    for (;;)
    {
        // macroblock_type, I picture: '1' intra, '01' intra + quantiser_scale_code
        bool quant = false;
        if (getBits(1) == 0u)
        {
            if (getBits(1) == 0u)
            {
                m_ctrl |= kCtrlEcd;
                ++m_stats.errors;
                break;
            }
            quant = true;
        }
        const bool fieldDct = dtd && getBits(1) != 0u;
        if (quant)
        {
            const uint32_t code = getBits(5);
            m_qscale = qscaleType(ctrl) ? kNonLinearQscale[code] : static_cast<int>(code * 2u);
        }

        int16_t coef[64];
        uint8_t blocks[6][64];
        bool ok = true;
        for (int b = 0; b < 6 && ok; ++b)
        {
            ok = decodeIntraBlock(b < 4 ? 0 : b - 3, coef);
            if (ok)
                idct8x8(coef, blocks[b]);
        }
        if (!ok)
        {
            m_ctrl |= kCtrlEcd;
            ++m_stats.errors;
            break;
        }
        uint8_t y[256];
        for (int py = 0; py < 16; ++py)
        {
            for (int px = 0; px < 16; ++px)
            {
                const int block = (px >> 3) + ((fieldDct ? (py & 1) : (py >> 3)) << 1);
                const int row = fieldDct ? (py >> 1) : (py & 7);
                y[py * 16 + px] = blocks[block][row * 8 + (px & 7)];
            }
        }
        emitMacroblock(y, blocks[4], blocks[5], rgb16);
        ++m_stats.macroblocks;

        // macroblock_address_increment, or the end of the picture (a start code)
        int increment = 0;
        bool end = false;
        for (;;)
        {
            if (peekBits(11) == 0u)
            {
                end = true;
                break;
            }
            const IpuVlcEntry *code = decodeVlc(tables().mba);
            if (code == nullptr)
            {
                end = true;
                break;
            }
            const IpuVlcEntry &e = *code;
            if (e.kind == IpuVlcKind::Escape)
            {
                increment += 33;
                continue;
            }
            if (e.kind == IpuVlcKind::Stuffing)
                continue;
            increment += e.a;
            break;
        }
        if (end)
        {
            // Stop ON the start code: past the zero bits that pad the last macroblock to a byte
            // boundary, and any zero stuffing bytes. The game then skips the code with FDEC 32;
            // stopping mid-byte left every later picture misaligned by the padding.
            if (peekBits(23) == 0u)
            {
                skipBits((8u - (m_bit & 7u)) & 7u);
                for (int guard = 0; guard < 4096 && peekBits(24) != 1u && peekBits(8) == 0u; ++guard)
                    skipBits(8);
                if (peekBits(24) == 1u)
                    m_ctrl |= kCtrlScd;
            }
            break;
        }
        if (increment > 1)
            m_dcPred[0] = m_dcPred[1] = m_dcPred[2] = dcReset;
    }
    if (ipuLog())
        std::fprintf(stderr, "[ipu] IDEC ctrl=0x%08X -> %llu MBs so far, ecd=%d scd=%d, out=%zu bytes, fromQwc=%u, underruns=%llu, next32=0x%08X\n",
                     ctrl, static_cast<unsigned long long>(m_stats.macroblocks), (m_ctrl & kCtrlEcd) ? 1 : 0,
                     (m_ctrl & kCtrlScd) ? 1 : 0, m_out.size() - m_outRead, m_bus.readDmaReg(kFromQwc),
                     static_cast<unsigned long long>(m_stats.underruns), peekBits(32));
    drainOutput();
}

// ---------------------------------------------------------------------------------------------
// Output to IPU_FROM

void Ps2Ipu::pushOutput(const uint8_t *bytes, size_t count)
{
    if (m_outRead != 0u && m_outRead == m_out.size())
    {
        m_out.clear();
        m_outRead = 0;
    }
    m_out.insert(m_out.end(), bytes, bytes + count);
}

void Ps2Ipu::drainOutput()
{
    // All the qwords that are both ready and asked for, with MADR/QWC read and written once:
    // nothing reads them between qwords (the bus's register hooks are plain stores), and each
    // was a std::function call plus a hash-map access - 2.2% of the EE thread (session 18).
    if (m_fromActive && m_out.size() - m_outRead >= 16u)
    {
        const uint32_t qwc = m_bus.readDmaReg(kFromQwc) & 0xFFFFu;
        const uint32_t ready = static_cast<uint32_t>((m_out.size() - m_outRead) / 16u);
        const uint32_t n = qwc < ready ? qwc : ready;
        if (n != 0u)
        {
            uint32_t madr = m_bus.readDmaReg(kFromMadr);
            for (uint32_t i = 0; i < n; ++i)
            {
                m_bus.writeQword(madr, m_out.data() + m_outRead);
                m_outRead += 16u;
                madr += 16u;
            }
            m_bus.writeDmaReg(kFromMadr, madr);
            m_bus.writeDmaReg(kFromQwc, qwc - n);
            if (qwc - n == 0u)
            {
                m_fromActive = false;
                m_bus.writeDmaReg(kFromChcr, m_bus.readDmaReg(kFromChcr) & ~0x100u);
                m_bus.completeChannel(3u);
            }
        }
    }
    if (m_outRead == m_out.size())
    {
        m_out.clear();
        m_outRead = 0;
    }
}

void Ps2Ipu::fromChannelControl(uint32_t chcr)
{
    if (ipuLog())
        std::fprintf(stderr, "[ipu] IPU_FROM chcr=0x%X madr=0x%X qwc=%u pendingOut=%zu\n", chcr,
                     m_bus.readDmaReg(kFromMadr), m_bus.readDmaReg(kFromQwc), m_out.size() - m_outRead);
    m_fromActive = (chcr & 0x100u) != 0u;
    if (!m_fromActive)
        return;
    if ((m_bus.readDmaReg(kFromQwc) & 0xFFFFu) == 0u)
    {
        m_fromActive = false;
        m_bus.writeDmaReg(kFromChcr, chcr & ~0x100u);
        m_bus.completeChannel(3u);
        return;
    }
    drainOutput();
}

void Ps2Ipu::toChannelControl(uint32_t chcr)
{
    if (ipuLog())
        std::fprintf(stderr, "[ipu] IPU_TO chcr=0x%X madr=0x%X qwc=%u tadr=0x%X\n", chcr, m_bus.readDmaReg(kToMadr),
                     m_bus.readDmaReg(kToQwc), m_bus.readDmaReg(kToTadr));
    const bool start = (chcr & 0x100u) != 0u;
    if (!start)
    {
        m_toActive = false;
        return;
    }
    m_toActive = true;
    // Resuming a block (QWC left) finishes it and then obeys that block's tag, as the DMAC does:
    // refe and end stop the chain there. With no QWC left the next tag is read.
    const uint32_t id = (chcr >> 28) & 7u;
    m_toChainEnded = (m_bus.readDmaReg(kToQwc) & 0xFFFFu) != 0u && (id == 0u || id == 7u);
    topUpFifo();
}
