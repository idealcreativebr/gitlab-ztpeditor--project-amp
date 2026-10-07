#include "runtime/ps2_gfx_census.h" // TEMP diagnostics
#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/ps2_gs_common.h"
#include "runtime/gs/ps2_gs_psmct16.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "runtime/gs/ps2_gs_psmt4.h"
#include "runtime/gs/ps2_gs_psmt8.h"
#include "runtime/gs/ps2_gs_memory.h"
#include "ps2_log.h"
#include "ThreadNaming.h"
#include <atomic>
#include <chrono>
#include <immintrin.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

using namespace GSInternal;

namespace
{
    float fabsQ(float q)
    {
        return (std::fabs(q) > 1.0e-8f) ? q : 1.0f;
    }

    u16 Rgba8888ToRgba5551(u32 c)
    {
        uint32_t r = ((c >> 0) & 0xFF) >> 3;
        uint32_t g = ((c >> 8) & 0xFF) >> 3;
        uint32_t b = ((c >> 16) & 0xFF) >> 3;
        uint32_t a = ((c >> 24) & 0xFF) >> 7;

        return (r | (g << 5) | (b << 10) | (a << 15));
    }

    u32 Rgba5551ToRgba8888(u16 c)
    {
        u32 r = ((c >> 0) & 0x1F) << 3;
        u32 g = ((c >> 5) & 0x1F) << 3;
        u32 b = ((c >> 10) & 0x1F) << 3;
        u32 a = ((c >> 15) & 0x01) << 7;

        return (r | (g << 8) | (b << 16) | (a << 24));
    }

    u32 pack32(u8 r, u8 g, u8 b, u8 a)
    {
        return static_cast<u32>(r) | (g << 8) | (b << 16) | (a << 24);
    }

    uint32_t applyTexa(const GSTexaReg &texa, uint8_t psm, uint32_t texel)
    {
        if (psm == GS_PSM_CT32)
            return texel;

        const uint8_t r = static_cast<uint8_t>(texel & 0xFFu);
        const uint8_t g = static_cast<uint8_t>((texel >> 8) & 0xFFu);
        const uint8_t b = static_cast<uint8_t>((texel >> 16) & 0xFFu);
        const bool rgbZero = r == 0u && g == 0u && b == 0u;
        uint8_t a = static_cast<uint8_t>((texel >> 24) & 0xFFu);

        switch (psm)
        {
        case GS_PSM_CT24:
            a = (texa.aem && rgbZero) ? 0u : texa.ta0;
            break;
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
            if ((a & 0x80u) != 0u)
                a = texa.ta1;
            else
                a = (texa.aem && rgbZero) ? 0u : texa.ta0;
            break;
        default:
            break;
        }

        return (texel & 0x00FFFFFFu) | (static_cast<uint32_t>(a) << 24);
    }

    uint32_t addrPSMCT16Family(uint32_t basePtr, uint32_t width, uint8_t psm, uint32_t x, uint32_t y)
    {
        switch (psm)
        {
        case GS_PSM_CT16:
            return GSPSMCT16::addrPSMCT16(basePtr, width, x, y);
        case GS_PSM_CT16S:
            return GSPSMCT16::addrPSMCT16S(basePtr, width, x, y);
        case GS_PSM_Z16:
            return GSPSMCT16::addrPSMZ16(basePtr, width, x, y);
        case GS_PSM_Z16S:
            return GSPSMCT16::addrPSMZ16S(basePtr, width, x, y);
        default:
            return 0u;
        }
    }

    std::atomic<uint32_t> s_debugPrimitiveCount{0};
    std::atomic<uint32_t> s_debugPixelCount{0};
    std::atomic<uint32_t> s_debugContext1PrimitiveCount{0};
    std::atomic<uint32_t> s_debugFbp150PixelCount{0};

    int wrapTextureCoordinate(int coordinate,
                              int textureSize,
                              uint8_t mode,
                              uint16_t regionMin,
                              uint16_t regionMax)
    {
        switch (mode & 0x3u)
        {
        case 0: // REPEAT
            return static_cast<int>(static_cast<uint32_t>(coordinate) & static_cast<uint32_t>(textureSize - 1));
        case 1: // CLAMP
            return clampInt(coordinate, 0, textureSize - 1);
        case 2: // REGION_CLAMP
            return std::min(std::max(coordinate, static_cast<int>(regionMin)), static_cast<int>(regionMax));
        case 3: // REGION_REPEAT
            return static_cast<int>((static_cast<uint32_t>(coordinate) & static_cast<uint32_t>(regionMin)) | static_cast<uint32_t>(regionMax));
        default:
            return coordinate;
        }
    }

    // Takes the already-decoded ATST/AREF rather than the raw register: the caller has them
    // hoisted per primitive, and unpacking them per pixel was measurable in a 1.4M-sample
    // profile (AMPLITUDE_RECOMP.md 4 #121).
    bool passesAlphaTestDecoded(bool enabled, uint8_t atst, uint8_t aref, uint8_t alpha)
    {
        if (!enabled)
            return true;

        switch (atst)
        {
        case 0:
            return false;
        case 1:
            return true;
        case 2:
            return alpha < aref;
        case 3:
            return alpha <= aref;
        case 4:
            return alpha == aref;
        case 5:
            return alpha >= aref;
        case 6:
            return alpha > aref;
        case 7:
            return alpha != aref;
        default:
            return true;
        }
    }

    struct PixelWriteMask
    {
        bool writeRgb = true;
        bool writeAlpha = true;
        bool writeDepth = true;

        bool writesFramebuffer() const
        {
            return writeRgb || writeAlpha;
        }

        bool writesAnything() const
        {
            return writesFramebuffer() || writeDepth;
        }
    };

    PixelWriteMask classifyAlphaTestDecoded(bool enabled, uint8_t atst, uint8_t aref,
                                            uint8_t afail, uint8_t alpha, uint8_t framePsm)
    {
        if (passesAlphaTestDecoded(enabled, atst, aref, alpha))
            return {};

        // TEST.AFAIL controls what happens when the alpha comparison fails.
        switch (afail)
        {
        case 1: // FB_ONLY
            return {true, true, false};
        case 2: // ZB_ONLY
            return {false, false, true};
        case 3: // RGB_ONLY
            // RGB_ONLY is only distinct for RGBA32. The GS treats it as
            // FB_ONLY for RGB24 and RGBA16 framebuffers.
            if (framePsm == GS_PSM_CT32)
                return {true, false, false};
            return {true, true, false};
        case 0: // KEEP
        default:
            return {false, false, false};
        }
    }

    bool passesDestinationAlphaTestDecoded(bool date, bool datm, uint8_t framePsm,
                                           uint32_t rawFramebufferPixel)
    {
        if (!date)
            return true;

        switch (framePsm)
        {
        case GS_PSM_CT32:
            return (((rawFramebufferPixel >> 31) & 0x1u) != 0u) == datm;
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
            return (((rawFramebufferPixel >> 15) & 0x1u) != 0u) == datm;
        case GS_PSM_CT24:
            // RGB24 has no destination alpha, so DATE always passes.
            return true;
        default:
            return true;
        }
    }

    struct TextureCombineResult
    {
        uint8_t r;
        uint8_t g;
        uint8_t b;
        uint8_t a;
    };

    TextureCombineResult combineTexture(const GSTex0Reg &tex,
                                        uint8_t vr,
                                        uint8_t vg,
                                        uint8_t vb,
                                        uint8_t va,
                                        uint8_t tr,
                                        uint8_t tg,
                                        uint8_t tb,
                                        uint8_t ta)
    {
        const bool textureHasAlpha = tex.tcc != 0u;
        TextureCombineResult out{tr, tg, tb, textureHasAlpha ? ta : va};

        switch (tex.tfx)
        {
        case 0: // MODULATE
            out.r = clampU8((tr * vr) >> 7);
            out.g = clampU8((tg * vg) >> 7);
            out.b = clampU8((tb * vb) >> 7);
            out.a = textureHasAlpha ? clampU8((ta * va) >> 7) : va;
            break;
        case 1: // DECAL
            out.r = tr;
            out.g = tg;
            out.b = tb;
            out.a = textureHasAlpha ? ta : va;
            break;
        case 2: // HIGHLIGHT
            out.r = clampU8(((tr * vr) >> 7) + va);
            out.g = clampU8(((tg * vg) >> 7) + va);
            out.b = clampU8(((tb * vb) >> 7) + va);
            out.a = textureHasAlpha ? clampU8(ta + va) : va;
            break;
        case 3: // HIGHLIGHT2
            out.r = clampU8(((tr * vr) >> 7) + va);
            out.g = clampU8(((tg * vg) >> 7) + va);
            out.b = clampU8(((tb * vb) >> 7) + va);
            out.a = textureHasAlpha ? ta : va;
            break;
        default:
            out.r = tr;
            out.g = tg;
            out.b = tb;
            out.a = textureHasAlpha ? ta : va;
            break;
        }

        return out;
    }

    uint32_t swizzleClutIndexCSM1(uint32_t index)
    {
        // CSM1 swaps address bits 3 and 4. Preserve the remaining bits:
        // 16-bit CLUTs expose a ninth address bit through CSA[4].
        return (index & ~0x18u) | ((index & 0x08u) << 1u) | ((index & 0x10u) >> 1u);
    }

    // TODO: clut cache
    uint32_t resolveClutIndex(uint8_t index, uint8_t cpsm, uint8_t csm, uint8_t csa, uint8_t sourcePsm)
    {
        uint32_t clutIndex = static_cast<uint32_t>(index);

        // CSM2 addresses the source directly through TEXCLUT. CSA is required
        // to be zero there, so it must not offset the source coordinates.
        if (csm != 0u)
            return (sourcePsm == GS_PSM_T4 ||
                    sourcePsm == GS_PSM_T4HH ||
                    sourcePsm == GS_PSM_T4HL)
                       ? (clutIndex & 0x0Fu)
                       : clutIndex;

        const bool is16BitClut = cpsm == GS_PSM_CT16 || cpsm == GS_PSM_CT16S;
        const uint32_t csaMask = is16BitClut ? 0x1Fu : 0x0Fu;
        const uint32_t clutIndexMask = is16BitClut ? 0x1FFu : 0x0FFu;
        const uint32_t clutBase = (static_cast<uint32_t>(csa) & csaMask) << 4u;

        switch (sourcePsm)
        {
        case GS_PSM_T4:
        case GS_PSM_T4HH:
        case GS_PSM_T4HL:
            clutIndex = clutBase + (clutIndex & 0x0Fu);
            break;
        case GS_PSM_T8:
        case GS_PSM_T8H:
            clutIndex = clutBase + clutIndex;
            break;
        default:
            return clutIndex;
        }

        return swizzleClutIndexCSM1(clutIndex & clutIndexMask);
    }

    uint8_t lerpChannel(uint8_t c00, uint8_t c10, uint8_t c01, uint8_t c11, float fx, float fy)
    {
        const float top = static_cast<float>(c00) + (static_cast<float>(c10) - static_cast<float>(c00)) * fx;
        const float bottom = static_cast<float>(c01) + (static_cast<float>(c11) - static_cast<float>(c01)) * fx;
        return clampU8(static_cast<int>(std::lround(top + (bottom - top) * fy)));
    }

    // All four channels of a bilinear tap in one pass. The scalar version above cost four calls
    // and four std::lround per sampled texel, and lround is a real call that has to honour the
    // rounding mode - together about a fifth of frame time in a gameplay profile.
    //
    // fx and fy are in [0, 1) and the inputs are 0..255, so every lerp lands in [0, 255]: the
    // result is never negative, and lround of a non-negative value is floor(x + 0.5), which is
    // what truncating after the bias does. (A value within half an ulp below k + 0.5 can round
    // up where lround kept k - one 8-bit level, on a blend that is itself an approximation of
    // the GS's 4-bit weights.)
    inline uint32_t bilinearBlendRgba(uint32_t c00, uint32_t c10, uint32_t c01, uint32_t c11,
                                      float fx, float fy)
    {
        const __m128i zero = _mm_setzero_si128();
        const auto spread = [zero](uint32_t c)
        {
            __m128i v = _mm_cvtsi32_si128(static_cast<int>(c));
            v = _mm_unpacklo_epi8(v, zero);
            v = _mm_unpacklo_epi16(v, zero);
            return _mm_cvtepi32_ps(v);
        };

        const __m128 f00 = spread(c00);
        const __m128 f10 = spread(c10);
        const __m128 f01 = spread(c01);
        const __m128 f11 = spread(c11);
        const __m128 vfx = _mm_set1_ps(fx);
        const __m128 vfy = _mm_set1_ps(fy);

        const __m128 top = _mm_add_ps(f00, _mm_mul_ps(_mm_sub_ps(f10, f00), vfx));
        const __m128 bottom = _mm_add_ps(f01, _mm_mul_ps(_mm_sub_ps(f11, f01), vfx));
        __m128 blended = _mm_add_ps(top, _mm_mul_ps(_mm_sub_ps(bottom, top), vfy));
        blended = _mm_add_ps(blended, _mm_set1_ps(0.5f));

        __m128i out = _mm_cvttps_epi32(blended);
        out = _mm_packs_epi32(out, out);
        out = _mm_packus_epi16(out, out);
        return static_cast<uint32_t>(_mm_cvtsi128_si32(out));
    }
}

namespace
{
    static constexpr uint32_t kDefaultDisplayWidth = 640u;
    static constexpr uint32_t kDefaultDisplayHeight = 448u;
    static constexpr uint32_t kHostFrameWidth = 640u;
    static constexpr uint32_t kHostFrameHeight = 512u;

    uint16_t encodeFramePixelPSMCT16(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
    {
        return static_cast<uint16_t>(((r >> 3) & 0x1Fu) |
                                     (((g >> 3) & 0x1Fu) << 5) |
                                     (((b >> 3) & 0x1Fu) << 10) |
                                     ((a >= 0x40u) ? 0x8000u : 0u));
    }

    void decodeDisplaySize(uint64_t display64, uint32_t &outWidth, uint32_t &outHeight)
    {
        const uint32_t dw = static_cast<uint32_t>((display64 >> 32) & 0x0FFFu);
        const uint32_t dh = static_cast<uint32_t>((display64 >> 44) & 0x07FFu);
        const uint32_t magh = static_cast<uint32_t>((display64 >> 23) & 0x0Fu);

        outWidth = (dw + 1u) / (magh + 1u);
        outHeight = dh + 1u;
        if (outWidth < 64u || outHeight < 64u)
        {
            outWidth = kDefaultDisplayWidth;
            outHeight = kDefaultDisplayHeight;
        }
        outWidth = std::min<uint32_t>(outWidth, kHostFrameWidth);
        outHeight = std::min<uint32_t>(outHeight, kHostFrameHeight);
    }

    GSFrameReg decodeDisplayFrame(uint64_t dispfb64)
    {
        GSFrameReg frame{};
        frame.fbp = static_cast<uint32_t>(dispfb64 & 0x1FFu);
        frame.fbw = static_cast<uint32_t>((dispfb64 >> 9) & 0x3Fu);
        frame.psm = static_cast<uint8_t>((dispfb64 >> 15) & 0x1Fu);
        return frame;
    }

    struct GSDisplayReadOrigin
    {
        uint32_t x = 0u;
        uint32_t y = 0u;
    };

    GSDisplayReadOrigin decodeDisplayReadOrigin(uint64_t dispfb64)
    {
        return {
            static_cast<uint32_t>((dispfb64 >> 32) & 0x7FFu),
            static_cast<uint32_t>((dispfb64 >> 43) & 0x7FFu)};
    }

    bool hasDisplaySetup(uint64_t display64, const GSFrameReg &frame)
    {
        const uint32_t dw = static_cast<uint32_t>((display64 >> 32) & 0x0FFFu);
        const uint32_t dh = static_cast<uint32_t>((display64 >> 44) & 0x07FFu);
        const uint32_t magh = static_cast<uint32_t>((display64 >> 23) & 0x0Fu);
        return frame.fbw != 0u || dw != 0u || dh != 0u || magh != 0u;
    }

    struct GSPmodeState
    {
        bool enableCrt1 = false;
        bool enableCrt2 = false;
        bool mmod = false;
        bool amod = false;
        bool slbg = false;
        uint8_t alp = 0u;
    };

    GSPmodeState decodePmode(uint64_t pmode64)
    {
        return {
            (pmode64 & 0x1ull) != 0ull,
            (pmode64 & 0x2ull) != 0ull,
            ((pmode64 >> 5) & 0x1ull) != 0ull,
            ((pmode64 >> 6) & 0x1ull) != 0ull,
            ((pmode64 >> 7) & 0x1ull) != 0ull,
            static_cast<uint8_t>((pmode64 >> 8) & 0xFFu)};
    }

    struct GSSmode2State
    {
        bool interlaced = false;
        bool frameMode = true;
    };

    GSSmode2State decodeSMode2(uint64_t smode2)
    {
        return {(smode2 & 0x1ull) != 0ull, ((smode2 >> 1) & 0x1ull) != 0ull};
    }

    // PS2X_GS_DEINTERLACE=bob restores the pre-fix behaviour, for comparison.
    bool bobDeinterlace()
    {
        static const bool s_bob = []()
        {
            const char *value = std::getenv("PS2X_GS_DEINTERLACE");
            return value != nullptr && (*value == 'b' || *value == 'B');
        }();
        return s_bob;
    }

    // In field mode (SMODE2 INT=1, FFMD=0) the GS sends even lines in one field and odd lines in
    // the next, and a CRT interleaves them onto *physically different* scanlines - the viewer sees
    // one full-height picture and nothing moves.
    //
    // This used to line-double whichever field was current onto the same output grid:
    //     sourceY = (y & ~1) + oddField
    // so rows 0 and 1 both came from source row 0 on one frame and both from source row 1 on the
    // next. Two consequences, and Amplitude showed both: the whole image alternated up and down by
    // a line every vsync, and half the vertical resolution was thrown away. Measured on a dumped
    // frame - all 224 row pairs byte-identical in the presented image, 0 of 256 in the VRAM buffer
    // it was built from, so the detail was there and we were discarding it.
    //
    // A progressive host display cannot offset a field by half a scanline the way a CRT does, so
    // the faithful presentation is to weave: show every line of the buffer. The game renders the
    // whole frame into it, so weaving from the current buffer is simply the buffer itself.
    void applyFieldPresentation(std::vector<uint8_t> &pixels, uint32_t width, uint32_t height, bool oddField)
    {
        if (pixels.empty() || width == 0u || height < 2u || !bobDeinterlace())
            return;
        const std::vector<uint8_t> source = pixels;
        for (uint32_t y = 0; y < height; ++y)
        {
            uint32_t sourceY = ((y >> 1u) << 1u) + (oddField ? 1u : 0u);
            if (sourceY >= height)
                sourceY = height - 1u;
            std::memcpy(pixels.data() + y * kHostFrameWidth * 4u,
                        source.data() + sourceY * kHostFrameWidth * 4u,
                        width * 4u);
        }
    }

    void normalizePresentationAlpha(std::vector<uint8_t> &pixels, uint32_t width, uint32_t height)
    {
        for (uint32_t y = 0; y < height; ++y)
        {
            uint8_t *row = pixels.data() + y * kHostFrameWidth * 4u;
            for (uint32_t x = 0; x < width; ++x)
                row[x * 4u + 3u] = 255u;
        }
    }

    uint8_t blendPresentationChannel(uint8_t src, uint8_t dst, uint32_t factor)
    {
        const int delta = static_cast<int>(src) - static_cast<int>(dst);
        return GSInternal::clampU8(static_cast<int>(dst) + ((delta * static_cast<int>(factor)) / 255));
    }

    uint32_t countNonBlackPixels(const std::vector<uint8_t> &pixels, uint32_t width, uint32_t height)
    {
        uint32_t count = 0u;
        for (uint32_t y = 0; y < height; ++y)
        {
            const uint8_t *row = pixels.data() + y * kHostFrameWidth * 4u;
            for (uint32_t x = 0; x < width; ++x)
            {
                if (row[x * 4u] != 0u || row[x * 4u + 1u] != 0u || row[x * 4u + 2u] != 0u)
                    ++count;
            }
        }
        return count;
    }
}

GSCpuBackend::GSCpuBackend()
{
    using namespace GSMem;
    static std::once_flag lookupTablesOnce;
    std::call_once(lookupTablesOnce, []()
                   { InitLookupTables(); });
    for (size_t i = 0; i < kPsmHandlerCount; ++i)
    {
        switch (i)
        {
        case GS_PSM_CT32:
            m_readVramFuncs[i] = ReadCT32;
            m_writeVramFuncs[i] = WriteCT32;
            break;
        case GS_PSM_CT24:
            m_readVramFuncs[i] = ReadCT24;
            m_writeVramFuncs[i] = WriteCT24;
            break;
        case GS_PSM_CT16:
            m_readVramFuncs[i] = ReadCT16;
            m_writeVramFuncs[i] = WriteCT16;
            break;
        case GS_PSM_CT16S:
            m_readVramFuncs[i] = ReadCT16S;
            m_writeVramFuncs[i] = WriteCT16S;
            break;
        case GS_PSM_T8:
            m_readVramFuncs[i] = ReadP8;
            m_writeVramFuncs[i] = WriteP8;
            break;
        case GS_PSM_T8H:
            m_readVramFuncs[i] = ReadP8H;
            m_writeVramFuncs[i] = WriteP8H;
            break;
        case GS_PSM_T4:
            m_readVramFuncs[i] = ReadP4;
            m_writeVramFuncs[i] = WriteP4;
            break;
        case GS_PSM_T4HH:
            m_readVramFuncs[i] = ReadP4HH;
            m_writeVramFuncs[i] = WriteP4HH;
            break;
        case GS_PSM_T4HL:
            m_readVramFuncs[i] = ReadP4HL;
            m_writeVramFuncs[i] = WriteP4HL;
            break;
        case GS_PSM_Z32:
            m_readVramFuncs[i] = ReadZ32;
            m_writeVramFuncs[i] = WriteZ32;
            break;
        case GS_PSM_Z24:
            m_readVramFuncs[i] = ReadZ24;
            m_writeVramFuncs[i] = WriteZ24;
            break;
        case GS_PSM_Z16:
            m_readVramFuncs[i] = ReadZ16;
            m_writeVramFuncs[i] = WriteZ16;
            break;
        case GS_PSM_Z16S:
            m_readVramFuncs[i] = ReadZ16S;
            m_writeVramFuncs[i] = WriteZ16S;
            break;
        default:
            m_readVramFuncs[i] = ReadNull;
            m_writeVramFuncs[i] = WriteNull;
            break;
        }
    }
    Reset();
}

void GSCpuBackend::Initialize(uint8_t *vram, uint32_t vramSize)
{
    InitializeStorage(vram, vramSize, true);
}

void GSCpuBackend::InitializeWithoutWorkers(uint8_t *vram, uint32_t vramSize)
{
    InitializeStorage(vram, vramSize, false);
}

void GSCpuBackend::DecodeTexture(const GSDrawState &state, uint32_t width, uint32_t height, uint32_t *out)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    // A fresh context, so the CLUT is decoded from local memory as it stands now rather than
    // from a cache built against an older epoch.
    RasterContext rc{};
    EnsureClutCache(rc, state);
    SetupPixelPipeline(rc, state);
    const PixelSetup &ps = rc.pixelSetup;
    // Session 33: the texels in one pass (GSMem::ReadRect - the same reads, no call per texel),
    // then converted in place. PS2X_GS_DECODE_OLD=1 = the per-texel loop below (the A/B).
    static const bool s_oldDecode = []()
    {
        const char *value = std::getenv("PS2X_GS_DECODE_OLD");
        return value != nullptr && *value != 0 && *value != '0';
    }();
    // PS2X_GS_DECODE_CHECK=1 (verification): every decode both ways, compared ([decode-check]).
    static const bool s_checkDecode = []()
    {
        const char *value = std::getenv("PS2X_GS_DECODE_CHECK");
        return value != nullptr && *value != 0 && *value != '0';
    }();
    std::vector<uint32_t> fastCopy;
    uint32_t *fastOut = out;
    if (s_checkDecode && !s_oldDecode)
    {
        fastCopy.resize(static_cast<size_t>(width) * height);
        fastOut = fastCopy.data();
    }
    if (!s_oldDecode && m_vram && ps.readTexel &&
        GSMem::ReadRect(ps.texPsm, m_vram, ps.texBase, ps.texBufferWidth, width, height, fastOut))
    {
        uint32_t *dst = fastOut; // converted in place
        const size_t count = static_cast<size_t>(width) * height;
        const uint8_t psm = static_cast<uint8_t>(ps.texPsm);
        switch (ps.texelKind)
        {
        case PixelSetup::TexelKind::Direct:
            for (size_t i = 0; i < count; ++i)
                dst[i] = applyTexa(state.texa, psm, dst[i]);
            break;
        case PixelSetup::TexelKind::Rgba5551:
            for (size_t i = 0; i < count; ++i)
                dst[i] = applyTexa(state.texa, psm, Rgba5551ToRgba8888(dst[i]));
            break;
        case PixelSetup::TexelKind::Palettised:
            if (rc.clutCacheValid)
            {
                const u32 mask = rc.clutCacheCount - 1u;
                for (size_t i = 0; i < count; ++i)
                    dst[i] = rc.clutCache[static_cast<u8>(dst[i]) & mask];
            }
            else
            {
                for (size_t i = 0; i < count; ++i)
                    dst[i] = LookupClutUncached(state, static_cast<u8>(dst[i]), state.context.tex0.cbp,
                                                state.context.tex0.cpsm, state.context.tex0.csm, state.context.tex0.csa,
                                                psm);
            }
            break;
        default:
            for (size_t i = 0; i < count; ++i)
                dst[i] = 0xFFFF00FFu;
            break;
        }
        if (!s_checkDecode)
            return;
    }
    for (uint32_t v = 0; v < height; ++v)
    {
        for (uint32_t u = 0; u < width; ++u)
        {
            uint32_t texel = 0xFFFF00FFu;
            if (m_vram && ps.readTexel)
            {
                const u32 raw = ps.readTexel(m_vram, ps.texBase, ps.texBufferWidth, u, v);
                switch (ps.texelKind)
                {
                case PixelSetup::TexelKind::Direct:
                    texel = applyTexa(state.texa, static_cast<uint8_t>(ps.texPsm), raw);
                    break;
                case PixelSetup::TexelKind::Rgba5551:
                    texel = applyTexa(state.texa, static_cast<uint8_t>(ps.texPsm), Rgba5551ToRgba8888(raw));
                    break;
                case PixelSetup::TexelKind::Palettised:
                    texel = rc.clutCacheValid
                                ? rc.clutCache[static_cast<u8>(raw) & (rc.clutCacheCount - 1u)]
                                : LookupClutUncached(state, static_cast<u8>(raw), state.context.tex0.cbp,
                                                     state.context.tex0.cpsm, state.context.tex0.csm,
                                                     state.context.tex0.csa, static_cast<uint8_t>(ps.texPsm));
                    break;
                default:
                    break;
                }
            }
            out[static_cast<size_t>(v) * width + u] = texel;
        }
    }
    if (s_checkDecode && !fastCopy.empty())
    {
        static std::atomic<uint64_t> s_checked{0}, s_bad{0};
        const bool same = std::memcmp(fastCopy.data(), out, fastCopy.size() * sizeof(uint32_t)) == 0;
        const uint64_t checked = ++s_checked;
        const uint64_t bad = same ? s_bad.load() : ++s_bad;
        if (!same && bad <= 20u)
            std::fprintf(stderr, "[decode-check] MISMATCH %ux%u psm=0x%X tbp=%u tbw=%u\n", width, height,
                         static_cast<unsigned>(ps.texPsm), static_cast<unsigned>(ps.texBase),
                         static_cast<unsigned>(ps.texBufferWidth));
        if ((checked & 1023u) == 0u)
            std::fprintf(stderr, "[decode-check] %llu decodes compared, %llu different\n",
                         static_cast<unsigned long long>(checked), static_cast<unsigned long long>(bad));
    }
}

void GSCpuBackend::ReadFrameRect(uint8_t psm, uint32_t fbpPages, uint32_t fbw, uint32_t x0, uint32_t y0,
                                 uint32_t width, uint32_t height, uint32_t *out)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    DrainForExternalAccess();
    if (!m_vram)
        return;
    const uint32_t base = GSInternal::framePageBaseToBlock(fbpPages);
    const uint32_t bw = std::max<uint32_t>(fbw, 1u);
    const ReadVramFunc read = m_readVramFuncs[psm & 0x3Fu];
    const bool is16 = psm == GS_PSM_CT16 || psm == GS_PSM_CT16S;
    const bool is24 = psm == GS_PSM_CT24;
    for (uint32_t y = 0; y < height; ++y)
    {
        for (uint32_t x = 0; x < width; ++x)
        {
            u32 pixel = read(m_vram, base, bw, x0 + x, y0 + y);
            if (is16)
                pixel = Rgba5551ToRgba8888(static_cast<u16>(pixel));
            else if (is24)
                pixel |= 0x80000000u; // the GS supplies 0x80 as alpha for RGB24, as WritePixel reads it
            out[static_cast<size_t>(y) * width + x] = pixel;
        }
    }
}

void GSCpuBackend::WriteFrameRect(uint8_t psm, uint32_t fbpPages, uint32_t fbw, uint32_t x0, uint32_t y0,
                                  uint32_t width, uint32_t height, const uint32_t *in)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    DrainForExternalAccess();
    if (!m_vram)
        return;
    ++m_vramEpoch; // the CLUT cache must not survive local memory changing under it
    const uint32_t base = GSInternal::framePageBaseToBlock(fbpPages);
    const uint32_t bw = std::max<uint32_t>(fbw, 1u);
    const WriteVramFunc write = m_writeVramFuncs[psm & 0x3Fu];
    const bool is16 = psm == GS_PSM_CT16 || psm == GS_PSM_CT16S;
    for (uint32_t y = 0; y < height; ++y)
    {
        for (uint32_t x = 0; x < width; ++x)
        {
            u32 pixel = in[static_cast<size_t>(y) * width + x];
            if (is16)
                pixel = Rgba8888ToRgba5551(pixel);
            write(m_vram, base, bw, x0 + x, y0 + y, pixel);
        }
    }
}

void GSCpuBackend::InitializeStorage(uint8_t *vram, uint32_t vramSize, bool startWorkers)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    DrainForExternalAccess();
    m_vram = vram;
    m_vramSize = vramSize;
    ResetUnlocked();
    if (startWorkers && m_workers.empty())
        StartWorkers();
}

void GSCpuBackend::Reset()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    DrainForExternalAccess();
    ResetUnlocked();
}

void GSCpuBackend::ResetUnlocked()
{
    m_transfer = {};
    m_transfer.direction = 3u;
    m_transferState = {};
    m_transferState.direction = 3u;
    m_localToHostBuffer.clear();
    m_localToHostReadPos = 0u;
}

namespace
{
    // VRAM blocks covered by a buffer of this format, FBW and pixel height. A GS page is always
    // 8 KB (32 blocks) but its pixel shape depends on the format - 64x32 at 32bpp, 64x64 at 16bpp,
    // 128x64 at 8bpp, 128x128 at 4bpp. Assuming the 32bpp shape for everything doubles the height
    // of a 16-bit buffer, which made the Z buffer's span swallow the texture region and turned
    // nearly every textured draw into a false hazard.
    inline uint32_t bufferBlockSpan(uint32_t psm, uint32_t fbw, int maxY)
    {
        uint32_t pageW = 64u;
        uint32_t pageH = 32u;
        switch (psm & 0x3Fu)
        {
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
            pageH = 64u;
            break;
        case GS_PSM_T8:
        case GS_PSM_T8H:
            pageW = 128u;
            pageH = 64u;
            break;
        case GS_PSM_T4:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH:
            pageW = 128u;
            pageH = 128u;
            break;
        default:
            break; // 32- and 24-bit colour and Z
        }
        const uint32_t widthPixels = std::max<uint32_t>(fbw, 1u) * 64u;
        const uint32_t pagesAcross = std::max<uint32_t>((widthPixels + pageW - 1u) / pageW, 1u);
        const uint32_t pagesDown = static_cast<uint32_t>(maxY < 0 ? 0 : maxY) / pageH + 1u;
        return pagesAcross * pagesDown * 32u;
    }

    uint32_t rasterThreadCount()
    {
        static const uint32_t s_count = []() -> uint32_t
        {
            const char *value = std::getenv("PS2X_RASTER_THREADS");
            if (value != nullptr && *value != 0)
            {
                const long parsed = std::strtol(value, nullptr, 10);
                return parsed <= 0 ? 0u : static_cast<uint32_t>(std::min<long>(parsed, 32));
            }
            const unsigned hardware = std::thread::hardware_concurrency();
            if (hardware <= 2u)
                return 0u; // not worth the handshake
            // Measured on a 32-thread machine at the title screen: 8 workers gave 5.27 fps,
            // 16 gave 5.81, 24 gave 6.06 and 30 gave 6.22. The old cap of 8 was leaving 18% on
            // the floor. It keeps scaling past the physical core count because the workers are
            // waiting on scattered VRAM reads more than they are computing, so SMT still helps.
            return std::min<uint32_t>(32u, hardware - 2u);
        }();
        return s_count;
    }

    // CBP only means anything for the indexed formats; for everything else the GS never reads a
    // CLUT and the register holds whatever was left there.
    // Every range here is half-open: the high bound is `base + blockSpan`, i.e. one past the last
    // block actually touched. Comparing them as if they were closed made a texture that ends
    // exactly where the render target begins look like an overlap - and that is the common case,
    // because the game packs its textures right up against the target. An empty range has
    // lo > end and must never match.
    bool queueRangeOverlaps(uint32_t lo, uint32_t end, uint32_t first, uint32_t firstEnd)
    {
        return lo < end && firstEnd > lo && first < end;
    }

    bool textureFormatUsesClut(uint32_t psm)
    {
        switch (psm)
        {
        case GS_PSM_T8:
        case GS_PSM_T4:
        case GS_PSM_T8H:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH:
            return true;
        default:
            return false;
        }
    }

    constexpr size_t kMinParallelBatches = 24u; // below this, waking the pool costs more than it saves

    // How many primitives may queue before Submit forces a flush. A forced flush is a full
    // round trip to the raster pool that the guest has to wait out, and at the title screen
    // `queueFull` was the single largest flush cause (1,520 of 4,096) - so this bound is a
    // performance policy, not a correctness one, and is worth sweeping. PS2X_RASTER_QUEUE
    // overrides it; the memory cost is roughly half a kilobyte per entry.
    size_t rasterQueueLimit()
    {
        static const size_t s_limit = []() -> size_t
        {
            const char *value = std::getenv("PS2X_RASTER_QUEUE");
            if (value == nullptr || *value == 0)
                return 65536u;
            const long parsed = std::strtol(value, nullptr, 10);
            if (parsed < 64)
                return 64u;
            if (parsed > (1 << 20))
                return static_cast<size_t>(1) << 20;
            return static_cast<size_t>(parsed);
        }();
        return s_limit;
    }

    // How many bands each worker's share is cut into. 1 reproduces the old one-band-per-worker
    // assignment exactly, which is what makes this an A/B on a single binary rather than an
    // argument. Higher values trade a rescan of the queue per band (two integer compares per
    // queued primitive) for a shorter tail on the critical path the guest waits out.
    // PS2X_RASTER_BANDS_PER_WORKER overrides it.
    uint32_t rasterBandsPerWorker()
    {
        static const uint32_t s_value = []() -> uint32_t
        {
            const char *value = std::getenv("PS2X_RASTER_BANDS_PER_WORKER");
            if (value == nullptr || *value == 0)
                return 4u;
            const long parsed = std::strtol(value, nullptr, 10);
            if (parsed < 1)
                return 1u;
            if (parsed > 64)
                return 64u;
            return static_cast<uint32_t>(parsed);
        }();
        return s_value;
    }

    // PS2X_RASTER_STATS=1: where the queued primitives actually go, which is the only way to tell
    // "the pool is not helping" from "almost nothing reaches the pool".
    // PS2X_RASTER_NULL - a MEASUREMENT ONLY, and it draws a black screen by design.
    //
    // The GPU backend is worth 1.44x by arithmetic (AMPLITUDE_RECOMP.md 4 #124), and arithmetic
    // about a lever has been beaten by a direct measurement five times in this project
    // (#64, #73, #89, #108, #111). This is that measurement: make the CPU rasterizer do nothing
    // and see what the frame actually becomes, which is the ceiling a perfect GPU backend
    // approaches from below.
    //
    //   1 = DrawPrimitive returns immediately. The queue, the band split and the whole pool
    //       handshake still run, so this isolates "if the pixel work were free".
    //   2 = Submit returns immediately. No queue, no flush, no pool at all - the closest thing to
    //       "the CPU rasterizer does not exist".
    //
    // The two bracket the answer: a real GPU backend still pays to parse GIF packets and issue
    // draws, so the truth sits between them and nearer 1.
    uint32_t rasterNullLevel()
    {
        static const uint32_t s_level = []() -> uint32_t
        {
            const char *value = std::getenv("PS2X_RASTER_NULL");
            if (value == nullptr || *value == 0)
                return 0u;
            const long parsed = std::strtol(value, nullptr, 10);
            if (parsed < 0)
                return 0u;
            if (parsed > 2)
                return 2u;
            return static_cast<uint32_t>(parsed);
        }();
        return s_level;
    }

    // PS2X_GS_STATES=1: enumerate the distinct GS pixel-pipeline states the game actually uses.
    //
    // This bounds the GPU backend before a line of shader is written: a fragment shader has to
    // implement whatever combinations of pixel format, alpha blend equation, alpha/Z test and
    // texture function actually occur, and guessing at the GS's full state space would be an
    // order of magnitude more work than Amplitude needs. Printed sorted by primitive count, so
    // the head of the list is what the shader must be fast at and the tail is what it merely has
    // to be correct about.
    struct GsStateKey
    {
        uint32_t fpsm;
        uint32_t zpsm;
        uint32_t texPsm;
        uint32_t alpha;   // ALPHA a/b/c/d selectors packed
        uint32_t test;    // ATST/AFAIL/DATE/ZTST
        uint32_t flags;   // tme | abe<<1 | fst<<2 | fge<<3 | linear<<4 | ztst<<5

        bool operator<(const GsStateKey &o) const
        {
            if (fpsm != o.fpsm) return fpsm < o.fpsm;
            if (zpsm != o.zpsm) return zpsm < o.zpsm;
            if (texPsm != o.texPsm) return texPsm < o.texPsm;
            if (alpha != o.alpha) return alpha < o.alpha;
            if (test != o.test) return test < o.test;
            return flags < o.flags;
        }
    };

    bool gsStatesEnabled()
    {
        static const bool s_on = []()
        {
            const char *value = std::getenv("PS2X_GS_STATES");
            return value != nullptr && *value != 0 && *value != '0';
        }();
        return s_on;
    }

    std::map<GsStateKey, uint64_t> g_gsStates;
    std::mutex g_gsStatesMutex;

    void recordGsState(const GSDrawState &state)
    {
        const auto &ctx = state.context;
        GsStateKey key{};
        key.fpsm = ctx.frame.psm;
        key.zpsm = ctx.zbuf.psm;
        key.texPsm = state.prim.tme ? ctx.tex0.psm : 0xFFu;
        const uint64_t a = ctx.alpha;
        key.alpha = static_cast<uint32_t>((a & 0xFFu) | (((a >> 32) & 0xFFu) << 8));
        key.test = static_cast<uint32_t>(ctx.test & 0x7FFFFu);
        key.flags = static_cast<uint32_t>(state.prim.tme) |
                    (static_cast<uint32_t>(state.prim.abe) << 1) |
                    (static_cast<uint32_t>(state.prim.fst) << 2) |
                    (static_cast<uint32_t>(state.prim.fge) << 3) |
                    (static_cast<uint32_t>(state.linearFilter ? 1u : 0u) << 4) |
                    (static_cast<uint32_t>(state.prim.type) << 5);
        std::lock_guard<std::mutex> lock(g_gsStatesMutex);
        ++g_gsStates[key];
    }

    void reportGsStates()
    {
        std::lock_guard<std::mutex> lock(g_gsStatesMutex);
        std::vector<std::pair<GsStateKey, uint64_t>> rows(g_gsStates.begin(), g_gsStates.end());
        std::sort(rows.begin(), rows.end(),
                  [](const auto &l, const auto &r) { return l.second > r.second; });
        uint64_t total = 0;
        for (const auto &row : rows)
            total += row.second;
        std::cerr << "[gsstate] " << rows.size() << " distinct states, " << total << " prims" << std::endl;
        size_t shown = 0;
        uint64_t covered = 0;
        for (const auto &row : rows)
        {
            covered += row.second;
            if (shown < 24u)
            {
                std::cerr << "[gsstate] " << row.second
                          << "  fpsm=0x" << std::hex << row.first.fpsm
                          << " zpsm=0x" << row.first.zpsm
                          << " tpsm=0x" << row.first.texPsm
                          << " alpha=0x" << row.first.alpha
                          << " test=0x" << row.first.test
                          << " flags=0x" << row.first.flags << std::dec
                          << "  (" << (100.0 * covered / (total ? total : 1)) << "% cumulative)"
                          << std::endl;
            }
            ++shown;
        }
    }


    // ---------------------------------------------------------------------------------------
    // PS2X_GS_RESOURCES=1: the GPU backend's RESOURCE working set, measured before it is built.
    //
    // AMPLITUDE_RECOMP.md 4 #126 scoped the pixel-pipeline state space (126 states, one
    // framebuffer format, one Z format) and that is what bounds the fragment shader. It did not
    // bound the thing that decides whether a GPU backend is fast: how much texture data has to
    // cross the bus every frame, and how often the game samples a buffer it has just drawn into.
    //
    // Those two numbers pick the design outright:
    //   * if the per-frame set of distinct textures is small, decoding them on the CPU and
    //     uploading RGBA8 with a cache keyed like EnsureClutCache is enough;
    //   * if it is large, the palettised source has to live in a GPU-resident copy of local
    //     memory with the CLUT lookup done in the shader - an order of magnitude more work.
    // Guessing costs a session, and a lever estimated from reasoning has lost to a direct
    // measurement five times in this file.
    struct GsTexKey
    {
        uint32_t tbp0;
        uint32_t cbp;
        uint16_t tbw;
        uint8_t psm;
        uint8_t cpsm;
        uint8_t csa;
        uint8_t csm;
        uint8_t tw;
        uint8_t th;

        bool operator<(const GsTexKey &o) const
        {
            if (tbp0 != o.tbp0) return tbp0 < o.tbp0;
            if (cbp != o.cbp) return cbp < o.cbp;
            if (tbw != o.tbw) return tbw < o.tbw;
            if (psm != o.psm) return psm < o.psm;
            if (cpsm != o.cpsm) return cpsm < o.cpsm;
            if (csa != o.csa) return csa < o.csa;
            if (csm != o.csm) return csm < o.csm;
            if (tw != o.tw) return tw < o.tw;
            return th < o.th;
        }
    };

    bool gsResourcesEnabled()
    {
        static const bool s_on = []()
        {
            const char *value = std::getenv("PS2X_GS_RESOURCES");
            return value != nullptr && *value != 0 && *value != '0';
        }();
        return s_on;
    }

    struct GsResourceCensus
    {
        std::mutex mutex;

        uint64_t frames = 0;              // Present() calls, i.e. real frame boundaries
        uint64_t prims = 0;
        uint64_t texturedPrims = 0;

        std::map<GsTexKey, uint64_t> lifetimeTextures; // key -> prims drawn with it
        std::map<GsTexKey, uint64_t> frameTextures;    // reset every frame

        // Per-frame distinct-texture totals, folded at each frame boundary.
        uint64_t frameTexCountSum = 0;
        uint64_t frameTexCountMax = 0;
        uint64_t frameTexBytesSum = 0;    // RGBA8 bytes if every distinct texture were uploaded
        uint64_t frameTexBytesMax = 0;

        // An LRU of decoded textures, simulated at three sizes. A miss is an upload; the counts
        // are what a real cache would move across the bus. Invalidated by vram epoch so a
        // host-to-local transfer into a texture's pages counts as a re-upload, which is the
        // conservative reading.
        static constexpr size_t kLruSizes = 3;
        static constexpr size_t kLruCapacity[kLruSizes] = {64, 256, 1024};
        std::vector<GsTexKey> lru[kLruSizes];
        uint64_t lruHits[kLruSizes] = {0, 0, 0};
        uint64_t lruMisses[kLruSizes] = {0, 0, 0};
        uint64_t lruUploadBytes[kLruSizes] = {0, 0, 0};

        // Render targets and render-to-texture.
        std::map<uint64_t, uint64_t> targets;   // (fbp<<24 | fbw<<8 | psm) -> prims
        uint64_t targetSwitches = 0;
        uint64_t lastTargetKey = ~0ull;
        std::map<uint32_t, uint64_t> targetFbps; // fbp -> prims, for the render-to-texture test
        uint64_t renderToTexturePrims = 0;
        std::map<uint32_t, uint64_t> renderToTextureFbps;
        std::map<uint32_t, uint64_t> texPages; // tbp0>>5, to see the texture pages next to the targets

        // Transfers, split by direction. These are the CPU sync points a GPU backend has to
        // honour, so their per-frame rate is what decides whether async submission is possible.
        uint64_t hostToLocal = 0, hostToLocalBytes = 0;
        uint64_t localToHost = 0, localToHostBytes = 0;
        uint64_t localToLocal = 0, localToLocalBytes = 0;

        // Explicit CPU reads of local memory outside a transfer.
        uint64_t readVram = 0;
        uint64_t snapshots = 0;
    };

    GsResourceCensus g_gsResources;

    uint32_t texBytesPerPixelNumerator(uint8_t psm)
    {
        switch (psm)
        {
        case GS_PSM_T4:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH:
            return 1u; // 4bpp, halved below
        default:
            return 2u;
        }
    }

    void recordGsResourcePrim(const GSDrawState &state)
    {
        const auto &ctx = state.context;
        std::lock_guard<std::mutex> lock(g_gsResources.mutex);
        GsResourceCensus &c = g_gsResources;
        ++c.prims;

        const uint64_t targetKey = (static_cast<uint64_t>(ctx.frame.fbp) << 24) |
                                   (static_cast<uint64_t>(ctx.frame.fbw) << 8) |
                                   static_cast<uint64_t>(ctx.frame.psm);
        ++c.targets[targetKey];
        ++c.targetFbps[ctx.frame.fbp];
        if (targetKey != c.lastTargetKey)
        {
            ++c.targetSwitches;
            c.lastTargetKey = targetKey;
        }

        if (!state.prim.tme)
            return;
        ++c.texturedPrims;

        GsTexKey key{};
        key.tbp0 = ctx.tex0.tbp0;
        key.cbp = ctx.tex0.cbp;
        key.tbw = ctx.tex0.tbw;
        key.psm = ctx.tex0.psm;
        key.cpsm = ctx.tex0.cpsm;
        key.csa = ctx.tex0.csa;
        key.csm = ctx.tex0.csm;
        key.tw = ctx.tex0.tw;
        key.th = ctx.tex0.th;
        ++c.lifetimeTextures[key];
        ++c.frameTextures[key];

        // Does this draw sample a buffer the game also renders into? That is the
        // render-to-texture case #126 lists as load-bearing rather than theoretical, and it
        // decides whether GPU targets have to be sampleable.
        //
        // UNITS: FRAME.FBP counts 2048-word PAGES, TEX0.TBP0 counts 64-word BLOCKS, so a
        // target at fbp 427 starts at block 13664 (4 #74 states this explicitly). Comparing
        // the two raw reports zero every time, which is also what a true zero reports.
        const uint32_t texPage = key.tbp0 / 32u;
        if (c.targetFbps.find(texPage) != c.targetFbps.end())
        {
            ++c.renderToTexturePrims;
            ++c.renderToTextureFbps[texPage];
        }
        ++c.texPages[texPage];

        const uint64_t texels = (1ull << std::min<uint32_t>(key.tw, 10u)) *
                                (1ull << std::min<uint32_t>(key.th, 10u));
        const uint64_t rgbaBytes = texels * 4ull;

        for (size_t i = 0; i < GsResourceCensus::kLruSizes; ++i)
        {
            auto &entries = c.lru[i];
            auto it = std::find_if(entries.begin(), entries.end(),
                                   [&key](const GsTexKey &e)
                                   { return !(e < key) && !(key < e); });
            if (it != entries.end())
            {
                ++c.lruHits[i];
                std::rotate(entries.begin(), it, it + 1); // move to front
                continue;
            }
            ++c.lruMisses[i];
            c.lruUploadBytes[i] += rgbaBytes;
            if (entries.size() >= GsResourceCensus::kLruCapacity[i])
                entries.pop_back();
            entries.insert(entries.begin(), key);
        }
    }

    void recordGsResourceTransfer(uint32_t direction, uint64_t pixels, uint8_t psm)
    {
        const uint32_t num = texBytesPerPixelNumerator(psm);
        uint64_t bytes = pixels * num;
        if (num == 1u)
            bytes = (pixels + 1ull) / 2ull;
        else if (psm == GS_PSM_CT32 || psm == GS_PSM_CT24 || psm == GS_PSM_Z32 || psm == GS_PSM_Z24)
            bytes = pixels * 4ull;
        else if (psm == GS_PSM_T8 || psm == GS_PSM_T8H)
            bytes = pixels;

        std::lock_guard<std::mutex> lock(g_gsResources.mutex);
        if (direction == 0u)
        {
            ++g_gsResources.hostToLocal;
            g_gsResources.hostToLocalBytes += bytes;
        }
        else if (direction == 1u)
        {
            ++g_gsResources.localToHost;
            g_gsResources.localToHostBytes += bytes;
        }
        else if (direction == 2u)
        {
            ++g_gsResources.localToLocal;
            g_gsResources.localToLocalBytes += bytes;
        }
    }

    void gsResourceFrameBoundary()
    {
        std::lock_guard<std::mutex> lock(g_gsResources.mutex);
        GsResourceCensus &c = g_gsResources;
        ++c.frames;
        const uint64_t count = static_cast<uint64_t>(c.frameTextures.size());
        uint64_t bytes = 0;
        for (const auto &row : c.frameTextures)
        {
            const uint64_t texels = (1ull << std::min<uint32_t>(row.first.tw, 10u)) *
                                    (1ull << std::min<uint32_t>(row.first.th, 10u));
            bytes += texels * 4ull;
        }
        c.frameTexCountSum += count;
        c.frameTexBytesSum += bytes;
        c.frameTexCountMax = std::max(c.frameTexCountMax, count);
        c.frameTexBytesMax = std::max(c.frameTexBytesMax, bytes);
        c.frameTextures.clear();
    }

    void reportGsResources()
    {
        std::lock_guard<std::mutex> lock(g_gsResources.mutex);
        GsResourceCensus &c = g_gsResources;
        const double frames = static_cast<double>(std::max<uint64_t>(c.frames, 1ull));
        std::cerr << "[gsres] frames=" << c.frames
                  << " prims=" << c.prims
                  << " textured=" << c.texturedPrims
                  << " distinctTex=" << c.lifetimeTextures.size()
                  << std::endl;
        uint64_t residentBytes = 0;
        for (const auto &row : c.lifetimeTextures)
        {
            const uint64_t texels = (1ull << std::min<uint32_t>(row.first.tw, 10u)) *
                                    (1ull << std::min<uint32_t>(row.first.th, 10u));
            residentBytes += texels * 4ull;
        }
        std::cerr << "[gsres] residentBytes(all distinct, rgba8)=" << residentBytes << std::endl;
        std::cerr << "[gsres] perFrame distinctTex mean=" << (c.frameTexCountSum / frames)
                  << " max=" << c.frameTexCountMax
                  << "  rgba8 bytes mean=" << (c.frameTexBytesSum / frames)
                  << " max=" << c.frameTexBytesMax
                  << std::endl;
        for (size_t i = 0; i < GsResourceCensus::kLruSizes; ++i)
        {
            const double lookups = static_cast<double>(std::max<uint64_t>(c.lruHits[i] + c.lruMisses[i], 1ull));
            std::cerr << "[gsres] lru" << GsResourceCensus::kLruCapacity[i]
                      << " hit=" << (100.0 * c.lruHits[i] / lookups) << "%"
                      << " miss=" << c.lruMisses[i]
                      << " uploadBytes/frame=" << (static_cast<double>(c.lruUploadBytes[i]) / frames)
                      << std::endl;
        }
        std::cerr << "[gsres] targets=" << c.targets.size()
                  << " switches/frame=" << (static_cast<double>(c.targetSwitches) / frames)
                  << " rtt prims=" << c.renderToTexturePrims
                  << " (" << (100.0 * c.renderToTexturePrims /
                              static_cast<double>(std::max<uint64_t>(c.texturedPrims, 1ull)))
                  << "% of textured)"
                  << std::endl;
        for (const auto &row : c.targets)
            std::cerr << "[gsres]   target fbp=" << ((row.first >> 24) & 0xFFFFFFull)
                      << " fbw=" << ((row.first >> 8) & 0xFFull)
                      << " psm=0x" << std::hex << (row.first & 0xFFull) << std::dec
                      << " prims=" << row.second << std::endl;
        for (const auto &row : c.renderToTextureFbps)
            std::cerr << "[gsres]   sampled-target fbp=" << row.first
                      << " prims=" << row.second << std::endl;
        std::cerr << "[gsres] texture pages in use: " << c.texPages.size() << std::endl;
        std::cerr << "[gsres] transfers/frame host->local=" << (static_cast<double>(c.hostToLocal) / frames)
                  << " (" << (static_cast<double>(c.hostToLocalBytes) / frames) << " B)"
                  << " local->host=" << (static_cast<double>(c.localToHost) / frames)
                  << " (" << (static_cast<double>(c.localToHostBytes) / frames) << " B)"
                  << " local->local=" << (static_cast<double>(c.localToLocal) / frames)
                  << " (" << (static_cast<double>(c.localToLocalBytes) / frames) << " B)"
                  << std::endl;
        std::cerr << "[gsres] readVram=" << c.readVram
                  << " snapshots=" << c.snapshots
                  << std::endl;
    }


    // ---------------------------------------------------------------------------------------
    // PS2X_GS_GIANT=<pixels>: find the primitives behind the user-reported "vertex explosion" -
    // a green wash that covers most of the screen when notes are hit and during a song intro.
    //
    // WHY A COORDINATE DETECTOR AND NOT A FRAME DUMP: the GS takes X/Y as UNSIGNED 16-bit 12.4
    // fixed point, so the whole coordinate space is 0..4095.9375 and anything outside it WRAPS.
    // A vertex that should be far off-screen (or behind the camera, where the perspective divide
    // blows up) therefore does not vanish - it lands back inside the space at an unrelated
    // position, and the triangle through it sweeps across the visible 640x448 window. That is
    // what a wash looks like. So the signature to look for is not "off screen", it is a
    // primitive whose vertices are spread far wider than the screen inside that 4096 space.
    //
    // A normal full-screen quad spans 640x448, so a threshold well above that separates the two
    // without any judgement call.
    uint32_t gsGiantThreshold()
    {
        static const uint32_t s_threshold = []() -> uint32_t
        {
            const char *value = std::getenv("PS2X_GS_GIANT");
            if (value == nullptr || *value == 0 || *value == '0')
                return 0u;
            const long parsed = std::strtol(value, nullptr, 10);
            return (parsed > 1) ? static_cast<uint32_t>(parsed) : 1500u;
        }();
        return s_threshold;
    }

    struct GsGiantCensus
    {
        std::mutex mutex;
        uint64_t prims = 0;
        uint64_t giants = 0;
        uint64_t printed = 0;
        // Which effect it is: giants grouped by the state that drew them.
        std::map<uint64_t, uint64_t> byTexture; // tbp0<<8 | psm
        std::map<uint32_t, uint64_t> byPrimType;
        uint64_t frameGiants = 0;   // reset at each Present
        uint64_t framePrims = 0;
        static constexpr size_t kBuckets = 10;   // 0..512, 512..1024, ... , >4608
        uint64_t spanHistogram[kBuckets] = {};
    };
    GsGiantCensus g_gsGiant;

    void recordGsGiant(const GSPrimitiveBatch &batch, uint32_t threshold)
    {
        const GSDrawState &state = batch.state;
        const auto &ctx = state.context;
        const float ofx = static_cast<float>(ctx.xyoffset.ofx) / 16.0f;
        const float ofy = static_cast<float>(ctx.xyoffset.ofy) / 16.0f;

        float xMin = 1.0e9f, xMax = -1.0e9f, yMin = 1.0e9f, yMax = -1.0e9f;
        for (uint32_t i = 0; i < batch.vertexCount; ++i)
        {
            const float sx = batch.vertices[i].x - ofx;
            const float sy = batch.vertices[i].y - ofy;
            xMin = std::min(xMin, sx);
            xMax = std::max(xMax, sx);
            yMin = std::min(yMin, sy);
            yMax = std::max(yMax, sy);
        }
        const float spanX = xMax - xMin;
        const float spanY = yMax - yMin;

        const float span = std::max(spanX, spanY);

        std::lock_guard<std::mutex> lock(g_gsGiant.mutex);
        ++g_gsGiant.prims;
        ++g_gsGiant.framePrims;
        {
            const size_t bucket = std::min<size_t>(static_cast<size_t>(std::max(span, 0.0f) / 512.0f),
                                                   GsGiantCensus::kBuckets - 1u);
            ++g_gsGiant.spanHistogram[bucket];
        }
        if (spanX <= static_cast<float>(threshold) && spanY <= static_cast<float>(threshold))
            return;

        ++g_gsGiant.giants;
        ++g_gsGiant.frameGiants;
        ++g_gsGiant.byTexture[(static_cast<uint64_t>(ctx.tex0.tbp0) << 8) | ctx.tex0.psm];
        ++g_gsGiant.byPrimType[static_cast<uint32_t>(state.prim.type)];
        if (g_gsGiant.printed >= 48u)
            return;
        ++g_gsGiant.printed;

        std::cerr << "[gsgiant] #" << g_gsGiant.giants
                  << " type=" << static_cast<uint32_t>(state.prim.type)
                  << " n=" << static_cast<uint32_t>(batch.vertexCount)
                  << " span=" << spanX << "x" << spanY
                  << " tme=" << static_cast<uint32_t>(state.prim.tme)
                  << " abe=" << static_cast<uint32_t>(state.prim.abe)
                  << " fst=" << static_cast<uint32_t>(state.prim.fst)
                  << " iip=" << static_cast<uint32_t>(state.prim.iip)
                  << " fbp=" << ctx.frame.fbp
                  << " tbp0=" << ctx.tex0.tbp0
                  << " tpsm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.psm) << std::dec
                  << " ofx=" << ofx << " ofy=" << ofy
                  << std::endl;
        for (uint32_t i = 0; i < batch.vertexCount; ++i)
        {
            const GSVertex &v = batch.vertices[i];
            std::cerr << "[gsgiant]    v" << i
                      << " raw=(" << v.x << "," << v.y << ")"
                      << " screen=(" << (v.x - ofx) << "," << (v.y - ofy) << ")"
                      << " z=" << v.z
                      << " q=" << v.q
                      << " st=(" << v.s << "," << v.t << ")"
                      << " uv=(" << v.u << "," << v.v << ")"
                      << " rgba=(" << static_cast<uint32_t>(v.r) << "," << static_cast<uint32_t>(v.g)
                      << "," << static_cast<uint32_t>(v.b) << "," << static_cast<uint32_t>(v.a) << ")"
                      << std::endl;
        }
    }

    void reportGsGiant()
    {
        std::lock_guard<std::mutex> lock(g_gsGiant.mutex);
        for (size_t i = 0; i < GsGiantCensus::kBuckets; ++i)
            std::cerr << "[gsgiant]   span[" << (i * 512) << ".." << ((i + 1) * 512)
                      << "] = " << g_gsGiant.spanHistogram[i] << std::endl;
        std::cerr << "[gsgiant] prims=" << g_gsGiant.prims
                  << " giants=" << g_gsGiant.giants
                  << " (" << (100.0 * static_cast<double>(g_gsGiant.giants) /
                              static_cast<double>(std::max<uint64_t>(g_gsGiant.prims, 1ull)))
                  << "%)" << std::endl;
        for (const auto &row : g_gsGiant.byPrimType)
            std::cerr << "[gsgiant]   primType=" << row.first << " count=" << row.second << std::endl;
        size_t shown = 0;
        std::vector<std::pair<uint64_t, uint64_t>> rows(g_gsGiant.byTexture.begin(), g_gsGiant.byTexture.end());
        std::sort(rows.begin(), rows.end(), [](const auto &l, const auto &r) { return l.second > r.second; });
        for (const auto &row : rows)
        {
            if (shown++ >= 12u)
                break;
            std::cerr << "[gsgiant]   tbp0=" << (row.first >> 8)
                      << " tpsm=0x" << std::hex << (row.first & 0xFFull) << std::dec
                      << " count=" << row.second << std::endl;
        }
    }


    // ---------------------------------------------------------------------------------------
    // PS2X_GS_PRIMDUMP=<tick>[,<tick>...]: write every primitive of the named frames to
    // primdump_<tick>.txt.
    //
    // This is only usable because attract mode turned out to be BIT-DETERMINISTIC per vsync tick:
    // the frame dumped at tick 2311 has the same MD5 whether VU1 runs recompiled or interpreted,
    // so a tick names a reproducible frame and a glitch frame can be trapped by number. (That is
    // also what killed the XGKICK-race hypothesis - the interpreter reports drop=0 and glitches
    // identically.)
    //
    // Coverage is measured CLIPPED TO THE SCISSOR, not as a raw span in the GS's 4096-unit
    // coordinate space. The first version of this hunt used the raw span and ranked ordinary
    // tunnel geometry - long triangles that pass beside the camera - above the primitive that
    // actually washes the screen.
    struct GsPrimDump
    {
        std::mutex mutex;
        std::vector<std::string> pending;   // lines for the frame being recorded
        std::vector<uint64_t> wantTicks;
        bool armed = false;
        std::vector<uint8_t> inputBlob;   // VU1 data memory behind the exploded primitive
        std::vector<uint8_t> preBlob;     // the same memory at MSCAL, before the program ran
        std::string inputLine;
        unsigned int inputTop = 0;
        bool inputWritten = false;
    };
    GsPrimDump g_primDump;

    bool gsPrimDumpEnabled()
    {
        static const bool s_on = []()
        {
            const char *value = std::getenv("PS2X_GS_PRIMDUMP");
            if (value == nullptr || *value == 0)
                return false;
            const char *p = value;
            while (*p != 0)
            {
                char *end = nullptr;
                const unsigned long long tick = std::strtoull(p, &end, 10);
                if (end == p)
                    break;
                g_primDump.wantTicks.push_back(static_cast<uint64_t>(tick));
                p = end;
                while (*p == ',' || *p == ' ')
                    ++p;
            }
            return !g_primDump.wantTicks.empty();
        }();
        return s_on;
    }

    void recordPrimDump(const GSPrimitiveBatch &batch)
    {
        const GSDrawState &state = batch.state;
        const auto &ctx = state.context;
        const float ofx = static_cast<float>(ctx.xyoffset.ofx) / 16.0f;
        const float ofy = static_cast<float>(ctx.xyoffset.ofy) / 16.0f;

        float xMin = 1.0e9f, xMax = -1.0e9f, yMin = 1.0e9f, yMax = -1.0e9f;
        for (uint32_t i = 0; i < batch.vertexCount; ++i)
        {
            const float sx = batch.vertices[i].x - ofx;
            const float sy = batch.vertices[i].y - ofy;
            xMin = std::min(xMin, sx); xMax = std::max(xMax, sx);
            yMin = std::min(yMin, sy); yMax = std::max(yMax, sy);
        }
        // Clip to the scissor: what the primitive can actually put on the screen.
        const float sx0 = static_cast<float>(ctx.scissor.x0);
        const float sx1 = static_cast<float>(ctx.scissor.x1);
        const float sy0 = static_cast<float>(ctx.scissor.y0);
        const float sy1 = static_cast<float>(ctx.scissor.y1);
        const float cw = std::max(0.0f, std::min(xMax, sx1) - std::max(xMin, sx0));
        const float ch = std::max(0.0f, std::min(yMax, sy1) - std::max(yMin, sy0));
        const double coverage = static_cast<double>(cw) * static_cast<double>(ch);

        char line[1024];
        int n = std::snprintf(line, sizeof(line),
                              "cov=%.0f box=%.1fx%.1f type=%u n=%u tme=%u abe=%u fst=%u iip=%u fge=%u "
                              "fbp=%u fbw=%u fpsm=0x%X tbp0=%u tbw=%u tpsm=0x%X tw=%u th=%u tfx=%u tcc=%u "
                              "cbp=%u cpsm=0x%X csa=%u csm=%u prog=0x%X rout=0x%X src=%u "
                              "alpha=0x%llX test=0x%llX scissor=%u,%u,%u,%u",
                              coverage, xMax - xMin, yMax - yMin,
                              static_cast<unsigned>(state.prim.type), static_cast<unsigned>(batch.vertexCount),
                              static_cast<unsigned>(state.prim.tme), static_cast<unsigned>(state.prim.abe),
                              static_cast<unsigned>(state.prim.fst), static_cast<unsigned>(state.prim.iip),
                              static_cast<unsigned>(state.prim.fge),
                              ctx.frame.fbp, ctx.frame.fbw, static_cast<unsigned>(ctx.frame.psm),
                              ctx.tex0.tbp0, static_cast<unsigned>(ctx.tex0.tbw),
                              static_cast<unsigned>(ctx.tex0.psm), static_cast<unsigned>(ctx.tex0.tw),
                              static_cast<unsigned>(ctx.tex0.th), static_cast<unsigned>(ctx.tex0.tfx),
                              static_cast<unsigned>(ctx.tex0.tcc),
                              ctx.tex0.cbp, static_cast<unsigned>(ctx.tex0.cpsm),
                              static_cast<unsigned>(ctx.tex0.csa), static_cast<unsigned>(ctx.tex0.csm),
                              ps2xgfx::g_path1Program, ps2xgfx::g_path1Routine, ps2xgfx::g_path1Source,
                              static_cast<unsigned long long>(ctx.alpha),
                              static_cast<unsigned long long>(ctx.test),
                              ctx.scissor.x0, ctx.scissor.x1, ctx.scissor.y0, ctx.scissor.y1);
        for (uint32_t i = 0; i < batch.vertexCount && n > 0 && n < static_cast<int>(sizeof(line)); ++i)
        {
            const GSVertex &v = batch.vertices[i];
            n += std::snprintf(line + n, sizeof(line) - static_cast<size_t>(n),
                               " | v%u=(%.2f,%.2f) z=%.0f q=%.5g st=(%.4g,%.4g) uv=(%u,%u) rgba=(%u,%u,%u,%u)",
                               i, v.x - ofx, v.y - ofy, static_cast<double>(v.z), v.q, v.s, v.t,
                               static_cast<unsigned>(v.u), static_cast<unsigned>(v.v),
                               static_cast<unsigned>(v.r), static_cast<unsigned>(v.g),
                               static_cast<unsigned>(v.b), static_cast<unsigned>(v.a));
        }

        std::lock_guard<std::mutex> lock(g_primDump.mutex);
        g_primDump.pending.emplace_back(line);

        // The exploded primitive, and the VU1 memory that produced it, written together.
        // One per frame: the first primitive over 100,000 pixels of scissored coverage that
        // is textured, which is the signature of the wash and of nothing else in the scene.
        if (ps2xgfx::vuInputCaptureEnabled() && ps2xgfx::g_vuInputValid != 0u &&
            state.prim.tme &&
            ctx.tex0.tbp0 == ps2xgfx::vuInputCaptureTbp() && !g_primDump.inputWritten)
        {
            g_primDump.inputWritten = true;
            g_primDump.inputBlob.assign(ps2xgfx::g_vuInputSnapshot,
                                        ps2xgfx::g_vuInputSnapshot + ps2xgfx::g_vuInputValid);
            g_primDump.preBlob.assign(ps2xgfx::g_vuPreSnapshot,
                                      ps2xgfx::g_vuPreSnapshot + ps2xgfx::g_vuPreValid);
            g_primDump.inputLine = line;
            g_primDump.inputTop = ps2xgfx::g_vuInputTop;
        }
    }

    // Called at Present: the frame that just finished carries `tick`. Write it out if wanted,
    // then start the next frame's list either way.
    void primDumpFrameBoundary(uint64_t tick)
    {
        std::lock_guard<std::mutex> lock(g_primDump.mutex);
        const bool want = std::find(g_primDump.wantTicks.begin(), g_primDump.wantTicks.end(), tick) !=
                          g_primDump.wantTicks.end();
        if (want && !g_primDump.pending.empty())
        {
            char name[128];
            std::snprintf(name, sizeof(name), "primdump_%llu.txt", static_cast<unsigned long long>(tick));
            std::ofstream out(name, std::ios::binary | std::ios::trunc);
            if (out)
            {
                out << "# primitives submitted for the frame presented at vsync tick " << tick
                    << " (" << g_primDump.pending.size() << " prims)\n";
                for (const std::string &l : g_primDump.pending)
                    out << l << "\n";
            }
            std::cerr << "[primdump] tick=" << tick << " wrote " << g_primDump.pending.size()
                      << " prims to " << name << std::endl;
            if (!g_primDump.preBlob.empty())
            {
                char preName[128];
                std::snprintf(preName, sizeof(preName), "vupre_%llu.bin",
                              static_cast<unsigned long long>(tick));
                std::ofstream pre(preName, std::ios::binary | std::ios::trunc);
                if (pre)
                    pre.write(reinterpret_cast<const char *>(g_primDump.preBlob.data()),
                              static_cast<std::streamsize>(g_primDump.preBlob.size()));
            }
            if (!g_primDump.inputBlob.empty())
            {
                char vuName[128];
                std::snprintf(vuName, sizeof(vuName), "vuin_%llu.bin",
                              static_cast<unsigned long long>(tick));
                std::ofstream vu(vuName, std::ios::binary | std::ios::trunc);
                if (vu)
                    vu.write(reinterpret_cast<const char *>(g_primDump.inputBlob.data()),
                             static_cast<std::streamsize>(g_primDump.inputBlob.size()));
                std::cerr << "[primdump] tick=" << tick << " vu1 input -> " << vuName
                          << " top=" << g_primDump.inputTop
                          << " for: " << g_primDump.inputLine.substr(0, 200) << std::endl;
            }
        }
        g_primDump.pending.clear();
        g_primDump.inputBlob.clear();
        g_primDump.preBlob.clear();
        g_primDump.inputLine.clear();
        g_primDump.inputWritten = false;
    }

    bool rasterStatsEnabled()
    {
        static const bool s_on = []()
        {
            const char *value = std::getenv("PS2X_RASTER_STATS");
            return value != nullptr && *value != 0 && *value != '0';
        }();
        return s_on;
    }

    struct RasterStats
    {
        uint64_t serialFlushes = 0;
        uint64_t serialBatches = 0;
        uint64_t parallelFlushes = 0;
        uint64_t parallelBatches = 0;
        uint64_t hazardTarget = 0;
        uint64_t hazardTexture = 0;
        uint64_t hazardClut = 0;
        uint64_t hazardTexFrame = 0;
        uint64_t hazardTexZ = 0;
        uint64_t bandBusyMaxNanos = 0;   // summed over flushes: the slowest band each time
        uint64_t bandBusyMeanNanos = 0;  // summed over flushes: the mean band each time
        uint64_t bandPixelMax = 0;       // same, by pixels handed to the band rather than by time
        uint64_t bandPixelMean = 0;
        uint64_t hazardExternal = 0;
        uint64_t queueFull = 0;
        uint64_t bandRows = 0;
        // Session 13: what the GUEST pays for a parallel flush, as opposed to what the bands do.
        // poolWaitNanos is measured on the submitting thread across notify_all .. all-bands-done,
        // so poolWaitNanos - bandBusyMaxNanos is the handshake: waking 30 workers, 60 contended
        // acquisitions of m_poolMutex, and the final notify. Nothing before this separated
        // "the pool is slow" from "the handshake is slow", and the two want opposite fixes.
        uint64_t poolWaitNanos = 0;
        uint64_t bandBusyMinNanos = 0;
        uint64_t submits = 0;
        uint64_t submitBlocked = 0;
        uint64_t submitBlockNanos = 0;
        uint64_t externalHoldNanos = 0;  // presentation thread holding m_mutex over drain + copy
        uint64_t externalHolds = 0;
    };
    RasterStats g_rasterStats;
    RasterStats g_rasterStatsPrev;
    std::chrono::steady_clock::time_point g_rasterStatsLast{};

    // Reported as a DELTA over a fixed wall interval, not cumulatively. The old x4 flush ladder
    // meant every late line was dominated by early-boot history, so its numbers never described
    // the screen being measured (AMPLITUDE_RECOMP.md 3, session 13 plan item 1).
    void reportRasterStats()
    {
        const auto now = std::chrono::steady_clock::now();
        if (g_rasterStatsLast.time_since_epoch().count() == 0)
        {
            g_rasterStatsLast = now;
            g_rasterStatsPrev = g_rasterStats;
            return;
        }
        const double windowMs =
            std::chrono::duration<double, std::milli>(now - g_rasterStatsLast).count();
        if (windowMs < 2000.0)
            return;

        const RasterStats &st = g_rasterStats;
        const RasterStats &pv = g_rasterStatsPrev;
        const uint64_t parallel = st.parallelFlushes - pv.parallelFlushes;
        const uint64_t serial = st.serialFlushes - pv.serialFlushes;
        const uint64_t poolWait = st.poolWaitNanos - pv.poolWaitNanos;
        const uint64_t bandMax = st.bandBusyMaxNanos - pv.bandBusyMaxNanos;
        const uint64_t bandMean = st.bandBusyMeanNanos - pv.bandBusyMeanNanos;
        const uint64_t bandMin = st.bandBusyMinNanos - pv.bandBusyMinNanos;
        const uint64_t pixMax = st.bandPixelMax - pv.bandPixelMax;
        const uint64_t pixMean = st.bandPixelMean - pv.bandPixelMean;
        const auto ms = [](uint64_t nanos) { return static_cast<double>(nanos) / 1.0e6; };

        std::cerr << "[raster] window=" << windowMs << "ms"
                  << " serial=" << serial << "/" << (st.serialBatches - pv.serialBatches) << "prims"
                  << " parallel=" << parallel << "/" << (st.parallelBatches - pv.parallelBatches) << "prims"
                  << " avgParallelBatch=" << (parallel ? (st.parallelBatches - pv.parallelBatches) / parallel : 0)
                  // The three numbers the plan's candidates (b) and (c) disagree about.
                  << " poolWaitMs=" << ms(poolWait)
                  << " bandMaxMs=" << ms(bandMax)
                  << " bandMeanMs=" << ms(bandMean)
                  << " bandMinMs=" << ms(bandMin)
                  << " handshakeMs=" << ms(poolWait > bandMax ? poolWait - bandMax : 0)
                  << " poolWaitShare=" << (100.0 * ms(poolWait) / windowMs) << "%"
                  << " bandImbalance=" << (bandMean ? static_cast<double>(bandMax) / static_cast<double>(bandMean) : 0.0)
                  << " pixelImbalance=" << (pixMean ? static_cast<double>(pixMax) / static_cast<double>(pixMean) : 0.0)
                  << " submits=" << (st.submits - pv.submits)
                  << " submitBlocked=" << (st.submitBlocked - pv.submitBlocked)
                  << " submitBlockMs=" << ms(st.submitBlockNanos - pv.submitBlockNanos)
                  << " externalHolds=" << (st.externalHolds - pv.externalHolds)
                  << " externalHoldMs=" << ms(st.externalHoldNanos - pv.externalHoldNanos)
                  << " hazards: target=" << (st.hazardTarget - pv.hazardTarget)
                  << " texture=" << (st.hazardTexture - pv.hazardTexture)
                  << " clut=" << (st.hazardClut - pv.hazardClut)
                  << " external=" << (st.hazardExternal - pv.hazardExternal)
                  << " queueFull=" << (st.queueFull - pv.queueFull) << std::endl;

        g_rasterStatsPrev = st;
        g_rasterStatsLast = now;
    }
}

void GSCpuBackend::Submit(const GSPrimitiveBatch &batch)
{
    if (rasterNullLevel() >= 2u)
        return; // PS2X_RASTER_NULL=2: measurement only, see rasterNullLevel()

    // Submit is the guest thread's hot entry into the backend, so this is where contention for
    // m_mutex - the presentation thread's SnapshotVram holds it across a drain and a 4 MB copy -
    // shows up. try_lock first so the uncontended case costs the same as before and only a real
    // wait is timed; a profile cannot separate this from a pool wait, because both are
    // ZwWaitForAlertByThreadId at the innermost frame (AMPLITUDE_RECOMP.md 4 #91).
    std::unique_lock<std::mutex> lock(m_mutex, std::try_to_lock);
    if (!lock.owns_lock())
    {
        const std::chrono::steady_clock::time_point blockStart = std::chrono::steady_clock::now();
        lock.lock();
        g_rasterStats.submitBlockNanos += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - blockStart).count());
        ++g_rasterStats.submitBlocked;
    }
    ++g_rasterStats.submits;
    if (!m_vram || batch.vertexCount == 0u)
        return;

    if (gsResourcesEnabled())
        recordGsResourcePrim(batch.state);
    if (gsPrimDumpEnabled())
        recordPrimDump(batch);
    if (const uint32_t giantThreshold = gsGiantThreshold())
        recordGsGiant(batch, giantThreshold);

    if (m_workerCount == 0u)
    {
        m_raster.bandY0 = INT_MIN;
        m_raster.bandY1 = INT_MAX;
        DrawPrimitive(m_raster, batch);
        FoldCensus(m_raster);
        return;
    }

    if (QueueHazardUnlocked(batch))
        FlushQueueUnlocked();

    EnqueueUnlocked(batch);

    if (m_queue.size() >= rasterQueueLimit())
    {
        ++g_rasterStats.queueFull;
        FlushQueueUnlocked();
    }
}

void GSCpuBackend::EnqueueUnlocked(const GSPrimitiveBatch &batch)
{
    const auto &ctx = batch.state.context;
    if (m_queue.empty())
    {
        m_queueFbp = ctx.frame.fbp;
        m_queueFbw = ctx.frame.fbw;
        m_queueFpsm = ctx.frame.psm;
        m_queueZbp = ctx.zbuf.zbp;
        m_queueZpsm = ctx.zbuf.psm;
    }

    int minY = INT_MAX;
    int maxY = INT_MIN;
    int minX = INT_MAX;
    int maxX = INT_MIN;
    for (uint32_t i = 0; i < batch.vertexCount; ++i)
    {
        const int y = (static_cast<int>(batch.vertices[i].y) - (ctx.xyoffset.ofy >> 4));
        minY = std::min(minY, y - 1);
        maxY = std::max(maxY, y + 1);
        const int x = (static_cast<int>(batch.vertices[i].x) - (ctx.xyoffset.ofx >> 4));
        minX = std::min(minX, x);
        maxX = std::max(maxX, x);
    }
    minY = std::max(minY, static_cast<int>(ctx.scissor.y0));
    maxY = std::min(maxY, static_cast<int>(ctx.scissor.y1));
    if (minY <= maxY)
    {
        m_queueMinY = std::min(m_queueMinY, minY);
        m_queueMaxY = std::max(m_queueMaxY, maxY);
    }
    const int clampedLeft = std::max(minX, static_cast<int>(ctx.scissor.x0));
    const int clampedRight = std::min(maxX, static_cast<int>(ctx.scissor.x1));
    int width = clampedRight >= clampedLeft ? (clampedRight - clampedLeft + 1) : 0;
    // A sprite fills its bounding box; a triangle's span runs from zero to the full width and
    // averages half of it across its rows, so half the box is the right estimate for one.
    if (batch.vertexCount == 3u)
        width = (width + 1) / 2;
    m_queueBounds.push_back(QueuedBounds{minY, maxY, width});

    const uint32_t frameLo = GSInternal::framePageBaseToBlock(ctx.frame.fbp);
    const uint32_t frameHi = frameLo + bufferBlockSpan(ctx.frame.psm, ctx.frame.fbw, static_cast<int>(ctx.scissor.y1));
    m_queueFrameLo = std::min(m_queueFrameLo, frameLo);
    m_queueFrameHi = std::max(m_queueFrameHi, frameHi);
    if (ctx.zbuf.zmask == 0)
    {
        const uint32_t zLo = GSInternal::framePageBaseToBlock(ctx.zbuf.zbp);
        const uint32_t zHi = zLo + bufferBlockSpan(ctx.zbuf.psm, ctx.frame.fbw, static_cast<int>(ctx.scissor.y1));
        m_queueZLo = std::min(m_queueZLo, zLo);
        m_queueZHi = std::max(m_queueZHi, zHi);
    }

    m_queue.push_back(batch);
}

bool GSCpuBackend::QueueHazardUnlocked(const GSPrimitiveBatch &batch) const
{
    if (m_queue.empty())
        return false;

    const auto &ctx = batch.state.context;
    if (ctx.frame.fbp != m_queueFbp || ctx.frame.fbw != m_queueFbw || ctx.frame.psm != m_queueFpsm ||
        ctx.zbuf.zbp != m_queueZbp || ctx.zbuf.psm != m_queueZpsm)
    {
        ++g_rasterStats.hazardTarget;
        return true;
    }

    if (batch.state.prim.tme)
    {
        const uint32_t texLo = ctx.tex0.tbp0;
        // bufferBlockSpan takes an *inclusive* maximum Y - the frame call passes scissor.y1, which
        // is one. textureHeight is a count, so passing it directly added a whole extra page row
        // to every texture whose height is a multiple of the page height, which for power-of-two
        // textures is all of them. A 64x64 CT16 texture reported two pages instead of one, and the
        // phantom page landed on whatever came next in VRAM - here the render target 32 blocks
        // above it, which is what produced 53,591 "hazards" a run that were nothing of the kind.
        const uint32_t texHi = texLo + bufferBlockSpan(ctx.tex0.psm, ctx.tex0.tbw,
                                                       static_cast<int>(batch.state.textureHeight) - 1);
        const bool hitsFrame = queueRangeOverlaps(m_queueFrameLo, m_queueFrameHi, texLo, texHi);
        const bool hitsZ = queueRangeOverlaps(m_queueZLo, m_queueZHi, texLo, texHi);
        if (hitsFrame || hitsZ)
        {
            ++g_rasterStats.hazardTexture; // would sample what the queue has not drawn yet
            if (hitsFrame)
                ++g_rasterStats.hazardTexFrame;
            else
                ++g_rasterStats.hazardTexZ;
            if (rasterStatsEnabled() && g_rasterStats.hazardTexture <= 10u)
            {
                std::cerr << "[rasterhaz] tex[" << texLo << "," << texHi << "] tbw=" << ctx.tex0.tbw
                          << " texH=" << batch.state.textureHeight
                          << " vs frame[" << m_queueFrameLo << "," << m_queueFrameHi << "]"
                          << " z[" << m_queueZLo << "," << m_queueZHi << "]"
                          << " fbp=" << m_queueFbp << " fbw=" << m_queueFbw
                          << " zbp=" << m_queueZbp << " zmask=" << ctx.zbuf.zmask
                          << " scissorY1=" << ctx.scissor.y1 << std::endl;
            }
            return true;
        }
        if (textureFormatUsesClut(ctx.tex0.psm))
        {
            const uint32_t clutLo = ctx.tex0.cbp;
            if (queueRangeOverlaps(m_queueFrameLo, m_queueFrameHi, clutLo, clutLo + 4u) ||
                queueRangeOverlaps(m_queueZLo, m_queueZHi, clutLo, clutLo + 4u))
            {
                ++g_rasterStats.hazardClut;
                if (rasterStatsEnabled() && g_rasterStats.hazardClut <= 10u)
                {
                    std::cerr << "[rasterclut] cbp=" << clutLo << " psm=0x" << std::hex
                              << ctx.tex0.psm << std::dec << " cpsm=0x" << std::hex
                              << ctx.tex0.cpsm << std::dec
                              << " vs frame[" << m_queueFrameLo << "," << m_queueFrameHi << "]"
                              << std::endl;
                }
                return true;
            }
        }
    }
    return false;
}

void GSCpuBackend::FoldCensus(RasterContext &rc)
{
    ps2xgfx::g_census.primsDrawn += rc.primsDrawn;
    ps2xgfx::g_census.pixelsTried += rc.pixelsTried;
    ps2xgfx::g_census.pixelsWritten += rc.pixelsWritten;
    ps2xgfx::g_census.texelsSampled += rc.texelsSampled;
    rc.primsDrawn = 0;
    rc.pixelsTried = 0;
    rc.pixelsWritten = 0;
    rc.texelsSampled = 0;
}

void GSCpuBackend::FlushQueueUnlocked()
{
    if (m_queue.empty())
        return;

    if (m_queue.size() < kMinParallelBatches || m_workerCount == 0u)
    {
        ++g_rasterStats.serialFlushes;
        g_rasterStats.serialBatches += m_queue.size();
        m_raster.bandY0 = INT_MIN;
        m_raster.bandY1 = INT_MAX;
        for (const GSPrimitiveBatch &batch : m_queue)
            DrawPrimitive(m_raster, batch);
        FoldCensus(m_raster);
    }
    else
    {
        const int lo = m_queueMinY;
        const int rows = m_queueMaxY - m_queueMinY + 1;
        const uint32_t workers = m_workerCount;
        ++g_rasterStats.parallelFlushes;
        g_rasterStats.parallelBatches += m_queue.size();
        g_rasterStats.bandRows += static_cast<uint64_t>(rows < 0 ? 0 : rows);

        // How much work each row carries, as a difference array over the queue's Y bounds. Equal
        // row counts assume the primitives are spread evenly down the screen; they are not, and
        // the guest waits for the slowest band, so that assumption cost about half the pool.
        const size_t rowCount = static_cast<size_t>(rows < 0 ? 0 : rows);
        m_bandRowLoad.assign(rowCount + 1u, 0);
        for (const QueuedBounds &bounds : m_queueBounds)
        {
            const int first = std::max(bounds.minY, lo);
            const int last = std::min(bounds.maxY, m_queueMaxY);
            if (first > last)
                continue;
            // Weighted by the primitive's width: what a row costs is the pixels crossing it.
            const int weight = bounds.width > 0 ? bounds.width : 1;
            m_bandRowLoad[static_cast<size_t>(first - lo)] += weight;
            m_bandRowLoad[static_cast<size_t>(last - lo) + 1u] -= weight;
        }
        int64_t totalLoad = 0;
        int running = 0;
        for (size_t row = 0; row < rowCount; ++row)
        {
            running += m_bandRowLoad[row];
            m_bandRowLoad[row] = running;      // now the per-row cost
            totalLoad += running;
        }

        // Cut the rows where the running cost crosses each band's share. A row with no work still
        // has to belong to a band, so bands stay contiguous and cover every row.
        //
        // More bands than workers, claimed by whoever is free: the split's cost model is only an
        // estimate (a bounding box is not a coverage mask, and a textured alpha-blended pixel is
        // not an untextured one), so assigning one band per worker up front left the busiest
        // worker 64% over the mean and the guest waiting on it. Finer bands make the tail one
        // band instead of one whole share, and the estimate only has to be roughly right.
        const uint32_t bandCount = std::min<uint32_t>(
            workers * rasterBandsPerWorker(),
            std::max<uint32_t>(static_cast<uint32_t>(rowCount), 1u));
        m_bands.resize(bandCount);
        int64_t consumed = 0;
        size_t row = 0;
        for (uint32_t i = 0; i < bandCount; ++i)
        {
            const int bandStart = lo + static_cast<int>(row);
            const int64_t target = totalLoad * (i + 1) / bandCount;
            if (i + 1u == bandCount)
            {
                row = rowCount;
            }
            else
            {
                while (row < rowCount && consumed < target)
                {
                    consumed += m_bandRowLoad[row];
                    ++row;
                }
            }
            m_bands[i].y0 = bandStart;
            m_bands[i].y1 = lo + static_cast<int>(row) - 1;
        }
        m_bandNext.store(0u, std::memory_order_relaxed);
        for (uint32_t i = 0; i < workers; ++i)
        {
            // Once per flush, not once per band: the palette a band decodes is just as valid for
            // the next band of the same flush, and this is what the single-band code did too.
            m_workerCtx[i].clutCacheValid = false;
        }

        const std::chrono::steady_clock::time_point poolWaitStart =
            std::chrono::steady_clock::now();
        {
            std::lock_guard<std::mutex> poolLock(m_poolMutex);
            m_poolPending = workers;
            ++m_poolGeneration;
        }
        m_poolStart.notify_all();
        {
            std::unique_lock<std::mutex> poolLock(m_poolMutex);
            m_poolDone.wait(poolLock, [this]() { return m_poolPending == 0u; });
        }
        g_rasterStats.poolWaitNanos += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - poolWaitStart).count());

        // Two imbalance measures, because they answer different questions. Wall time per worker
        // includes being descheduled - with 30 workers on 16 physical cores that is not noise, it
        // is most of the variance - so it cannot tell a badly split queue from a busy machine.
        // Pixels tried is the work the split actually handed out, and nothing can deschedule it.
        uint64_t bandMax = 0;
        uint64_t bandMin = std::numeric_limits<uint64_t>::max();
        uint64_t bandSum = 0;
        uint64_t pixelMax = 0;
        uint64_t pixelSum = 0;
        for (uint32_t i = 0; i < workers; ++i)
        {
            const uint64_t busy = m_workerCtx[i].bandBusyNanos;
            bandMax = std::max(bandMax, busy);
            bandMin = std::min(bandMin, busy);
            bandSum += busy;
            const uint64_t pixels = m_workerCtx[i].pixelsTried;
            pixelMax = std::max(pixelMax, pixels);
            pixelSum += pixels;
        }
        g_rasterStats.bandBusyMaxNanos += bandMax;
        g_rasterStats.bandBusyMinNanos += (bandMin == std::numeric_limits<uint64_t>::max()) ? 0u : bandMin;
        g_rasterStats.bandBusyMeanNanos += bandSum / std::max<uint32_t>(workers, 1u);
        g_rasterStats.bandPixelMax += pixelMax;
        g_rasterStats.bandPixelMean += pixelSum / std::max<uint32_t>(workers, 1u);

        for (uint32_t i = 0; i < workers; ++i)
            FoldCensus(m_workerCtx[i]);
    }

    if (rasterStatsEnabled())
        reportRasterStats();
    if (gsStatesEnabled())
    {
        static uint32_t s_gsStateReports = 0u;
        if (++s_gsStateReports % 2048u == 0u)
            reportGsStates();
    }

    m_queue.clear();
    m_queueBounds.clear();
    m_queueFrameLo = 0xFFFFFFFFu;
    m_queueFrameHi = 0;
    m_queueZLo = 0xFFFFFFFFu;
    m_queueZHi = 0;
    m_queueMinY = INT_MAX;
    m_queueMaxY = INT_MIN;
}

void GSCpuBackend::DrainForExternalAccess() const
{
    if (!m_queue.empty())
        ++g_rasterStats.hazardExternal;
    // Called with m_mutex held, from methods that are const only because they do not change
    // the backend's own configuration - draining is exactly what makes their view correct.
    const_cast<GSCpuBackend *>(this)->FlushQueueUnlocked();
}

void GSCpuBackend::RasterWorkerMain(uint32_t index)
{
    ThreadNaming::SetCurrentThreadName("RasterWorker" + std::to_string(index));
    uint64_t seen = 0;
    for (;;)
    {
        {
            std::unique_lock<std::mutex> poolLock(m_poolMutex);
            m_poolStart.wait(poolLock, [this, seen]() { return m_poolStop || m_poolGeneration != seen; });
            if (m_poolStop)
                return;
            seen = m_poolGeneration;
        }

        // The submitting thread is blocked in FlushQueueUnlocked for the whole of this, so the
        // queue and the band list are stable and no lock is needed to read them.
        RasterContext &rc = m_workerCtx[index];
        const std::chrono::steady_clock::time_point bandStart = std::chrono::steady_clock::now();
        const size_t count = m_queue.size();
        const uint32_t bandCount = static_cast<uint32_t>(m_bands.size());
        for (;;)
        {
            const uint32_t band = m_bandNext.fetch_add(1u, std::memory_order_relaxed);
            if (band >= bandCount)
                break;
            rc.bandY0 = m_bands[band].y0;
            rc.bandY1 = m_bands[band].y1;
            for (size_t i = 0; i < count; ++i)
            {
                const QueuedBounds &bounds = m_queueBounds[i];
                if (bounds.maxY < rc.bandY0 || bounds.minY > rc.bandY1)
                    continue; // no scanline of this primitive belongs to us
                DrawPrimitive(rc, m_queue[i]);
            }
        }

        rc.bandBusyNanos = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - bandStart).count());

        {
            std::lock_guard<std::mutex> poolLock(m_poolMutex);
            if (--m_poolPending == 0u)
                m_poolDone.notify_one();
        }
    }
}

void GSCpuBackend::StartWorkers()
{
    const uint32_t count = rasterThreadCount();
    if (count == 0u)
        return;
    m_workerCount = count;
    m_workerCtx.resize(count);
    // Reserve a working set, not the limit: the limit is now large enough that reserving it
    // outright would cost tens of megabytes for a queue that rarely fills.
    const size_t reserve = std::min<size_t>(rasterQueueLimit(), 8192u);
    m_queue.reserve(reserve);
    m_queueBounds.reserve(reserve);
    m_workers.reserve(count);
    for (uint32_t i = 0; i < count; ++i)
        m_workers.emplace_back([this, i]() { RasterWorkerMain(i); });
    std::cerr << "[gs] rasterizer band threads: " << count << std::endl;
}

void GSCpuBackend::StopWorkers()
{
    if (m_workers.empty())
        return;
    {
        std::lock_guard<std::mutex> poolLock(m_poolMutex);
        m_poolStop = true;
        ++m_poolGeneration;
    }
    m_poolStart.notify_all();
    for (std::thread &worker : m_workers)
    {
        if (worker.joinable())
            worker.join();
    }
    m_workers.clear();
    m_workerCount = 0;
}

GSCpuBackend::~GSCpuBackend()
{
    StopWorkers();
}

void GSCpuBackend::Flush()
{
    // Submit() queues primitives now, so this is the point that makes them visible: everything
    // that reads local memory without going through the backend has to call it first.
    std::lock_guard<std::mutex> lock(m_mutex);
    FlushQueueUnlocked();
}

void GSCpuBackend::TextureFlush()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    // Deliberately does NOT drain. TEXFLUSH only invalidates the texture cache - it does not
    // change local memory - and everything that does change it (UploadImage, BeginTransfer,
    // WriteVram, the local-to-local copy) drains first. Amplitude issues TEXFLUSH once per
    // material, so draining here split the queue hundreds of times a frame and cost ~18%.
    ++m_vramEpoch; // a palette may have been reloaded
    // CPU texture reads are coherent with local memory. Future cached/GPU
    // backends use this boundary to invalidate texture views.
}

void GSCpuBackend::Sync(GSSyncReason)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    FlushQueueUnlocked();
    // GPU backends may also wait on fences/readbacks here.
}

uint32_t GSCpuBackend::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    if (gsResourcesEnabled())
    {
        std::lock_guard<std::mutex> resLock(g_gsResources.mutex);
        ++g_gsResources.readVram;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    DrainForExternalAccess();
    return ReadVramUnlocked(psm, base, bw, x, y);
}

uint32_t GSCpuBackend::ReadVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    if (!m_vram)
        return 0u;
    return m_readVramFuncs[psm & 0x3Fu](m_vram, base, bw, x, y);
}

void GSCpuBackend::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    DrainForExternalAccess();
    WriteVramUnlocked(psm, base, bw, x, y, value);
}

void GSCpuBackend::WriteVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    if (!m_vram)
        return;
    m_writeVramFuncs[psm & 0x3Fu](m_vram, base, bw, x, y, value);
}

void GSCpuBackend::SnapshotVram(std::vector<uint8_t> &out) const
{
    if (gsResourcesEnabled())
    {
        std::lock_guard<std::mutex> resLock(g_gsResources.mutex);
        ++g_gsResources.snapshots;
    }
    std::lock_guard<std::mutex> lock(m_mutex);
    const std::chrono::steady_clock::time_point holdStart = std::chrono::steady_clock::now();
    DrainForExternalAccess();
    if (m_vram && m_vramSize != 0u)
    {
        out.resize(m_vramSize);
        std::memcpy(out.data(), m_vram, m_vramSize);
    }
    else
    {
        out.clear();
    }
    // How long the presentation thread keeps the guest out of the backend, once per presented
    // frame: a queue drain plus a 4 MB copy. Paired with submitBlockMs, which is what the guest
    // actually pays for it.
    g_rasterStats.externalHoldNanos += static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - holdStart).count());
    ++g_rasterStats.externalHolds;
}

GSTransferSnapshot GSCpuBackend::GetTransferSnapshot() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    DrainForExternalAccess();
    GSTransferSnapshot result = m_transferState;
    result.localToHostPendingBytes = m_localToHostReadPos < m_localToHostBuffer.size()
                                         ? m_localToHostBuffer.size() - m_localToHostReadPos
                                         : 0u;
    return result;
}

void GSCpuBackend::DrawPrimitive(RasterContext &rc, const GSPrimitiveBatch &batch)
{
    if (rasterNullLevel() >= 1u)
        return; // PS2X_RASTER_NULL=1: measurement only, see rasterNullLevel()
    const GSDrawState &state = batch.state;
    if (gsStatesEnabled())
        recordGsState(state);
    const auto &ctx = state.context;
    EnsureClutCache(rc, state);
    SetupPixelPipeline(rc, state);
    ++rc.primsDrawn;
    PS2_IF_AGRESSIVE_LOGS({
        const uint32_t primitiveIndex = s_debugPrimitiveCount.fetch_add(1u, std::memory_order_relaxed);
        if (primitiveIndex < 64u)
        {
            std::cout << "[gs:prim] idx=" << primitiveIndex
                      << " type=" << static_cast<uint32_t>(state.prim.type)
                      << " tme=" << static_cast<uint32_t>(state.prim.tme)
                      << " abe=" << static_cast<uint32_t>(state.prim.abe)
                      << " fst=" << static_cast<uint32_t>(state.prim.fst)
                      << " ctxt=" << static_cast<uint32_t>(state.prim.ctxt)
                      << " fbp=" << ctx.frame.fbp
                      << " fbw=" << ctx.frame.fbw
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.frame.psm) << std::dec
                      << " tex0=("
                      << "tbp0=" << ctx.tex0.tbp0
                      << " tbw=" << static_cast<uint32_t>(ctx.tex0.tbw)
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.psm) << std::dec
                      << " tw=" << static_cast<uint32_t>(ctx.tex0.tw)
                      << " th=" << static_cast<uint32_t>(ctx.tex0.th)
                      << " tcc=" << static_cast<uint32_t>(ctx.tex0.tcc)
                      << " tfx=" << static_cast<uint32_t>(ctx.tex0.tfx)
                      << " cbp=" << ctx.tex0.cbp
                      << " cpsm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.cpsm) << std::dec
                      << " csm=" << static_cast<uint32_t>(ctx.tex0.csm)
                      << " csa=" << static_cast<uint32_t>(ctx.tex0.csa)
                      << ")"
                      << " texclut=("
                      << "cbw=" << static_cast<uint32_t>(state.texclut.cbw)
                      << " cou=" << static_cast<uint32_t>(state.texclut.cou)
                      << " cov=" << state.texclut.cov
                      << ")"
                      << " ofx=" << (ctx.xyoffset.ofx >> 4)
                      << " ofy=" << (ctx.xyoffset.ofy >> 4)
                      << " scissor=(" << ctx.scissor.x0
                      << "," << ctx.scissor.y0
                      << ")-(" << ctx.scissor.x1
                      << "," << ctx.scissor.y1 << ")"
                      << " test=0x" << std::hex << ctx.test
                      << " alpha=0x" << ctx.alpha
                      << std::dec
                      << " v0=(" << batch.vertices[0].x << "," << batch.vertices[0].y << ")"
                      << " uv0=(" << (batch.vertices[0].u >> 4) << "," << (batch.vertices[0].v >> 4) << ")"
                      << " stq0=(" << batch.vertices[0].s << "," << batch.vertices[0].t << "," << batch.vertices[0].q << ")"
                      << " v1=(" << batch.vertices[1].x << "," << batch.vertices[1].y << ")"
                      << " uv1=(" << (batch.vertices[1].u >> 4) << "," << (batch.vertices[1].v >> 4) << ")"
                      << " stq1=(" << batch.vertices[1].s << "," << batch.vertices[1].t << "," << batch.vertices[1].q << ")"
                      << " v2=(" << batch.vertices[2].x << "," << batch.vertices[2].y << ")"
                      << " uv2=(" << (batch.vertices[2].u >> 4) << "," << (batch.vertices[2].v >> 4) << ")"
                      << " stq2=(" << batch.vertices[2].s << "," << batch.vertices[2].t << "," << batch.vertices[2].q << ")"
                      << " rgba0=(" << static_cast<uint32_t>(batch.vertices[0].r) << ","
                      << static_cast<uint32_t>(batch.vertices[0].g) << ","
                      << static_cast<uint32_t>(batch.vertices[0].b) << ","
                      << static_cast<uint32_t>(batch.vertices[0].a) << ")"
                      << " rgba1=(" << static_cast<uint32_t>(batch.vertices[1].r) << ","
                      << static_cast<uint32_t>(batch.vertices[1].g) << ","
                      << static_cast<uint32_t>(batch.vertices[1].b) << ","
                      << static_cast<uint32_t>(batch.vertices[1].a) << ")"
                      << " rgba2=(" << static_cast<uint32_t>(batch.vertices[2].r) << ","
                      << static_cast<uint32_t>(batch.vertices[2].g) << ","
                      << static_cast<uint32_t>(batch.vertices[2].b) << ","
                      << static_cast<uint32_t>(batch.vertices[2].a) << ")"
                      << std::endl;
        }
    });

    PS2_IF_AGRESSIVE_LOGS({
        if ((state.prim.ctxt != 0u || ctx.frame.fbp == 150u) &&
            s_debugContext1PrimitiveCount.fetch_add(1u, std::memory_order_relaxed) < 32u)
        {
            std::cout << "[gs:copy-prim]"
                      << " type=" << static_cast<uint32_t>(state.prim.type)
                      << " tme=" << static_cast<uint32_t>(state.prim.tme)
                      << " abe=" << static_cast<uint32_t>(state.prim.abe)
                      << " fst=" << static_cast<uint32_t>(state.prim.fst)
                      << " ctxt=" << static_cast<uint32_t>(state.prim.ctxt)
                      << " fbp=" << ctx.frame.fbp
                      << " fbw=" << ctx.frame.fbw
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.frame.psm) << std::dec
                      << " tex0=("
                      << "tbp0=" << ctx.tex0.tbp0
                      << " tbw=" << static_cast<uint32_t>(ctx.tex0.tbw)
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.psm) << std::dec
                      << " tcc=" << static_cast<uint32_t>(ctx.tex0.tcc)
                      << " tfx=" << static_cast<uint32_t>(ctx.tex0.tfx)
                      << " cbp=" << ctx.tex0.cbp
                      << " cpsm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.cpsm) << std::dec
                      << " csm=" << static_cast<uint32_t>(ctx.tex0.csm)
                      << " csa=" << static_cast<uint32_t>(ctx.tex0.csa)
                      << ")"
                      << " texclut=("
                      << "cbw=" << static_cast<uint32_t>(state.texclut.cbw)
                      << " cou=" << static_cast<uint32_t>(state.texclut.cou)
                      << " cov=" << state.texclut.cov
                      << ")"
                      << " ofx=" << (ctx.xyoffset.ofx >> 4)
                      << " ofy=" << (ctx.xyoffset.ofy >> 4)
                      << " scissor=(" << ctx.scissor.x0
                      << "," << ctx.scissor.y0
                      << ")-(" << ctx.scissor.x1
                      << "," << ctx.scissor.y1 << ")"
                      << " test=0x" << std::hex << ctx.test
                      << " alpha=0x" << ctx.alpha
                      << std::dec << std::endl;
        }
    });

    switch (state.prim.type)
    {
    case GS_PRIM_SPRITE:
        DrawSprite(rc, batch);
        break;
    case GS_PRIM_TRIANGLE:
    case GS_PRIM_TRISTRIP:
    case GS_PRIM_TRIFAN:
        DrawTriangle(rc, batch);
        break;
    case GS_PRIM_LINE:
    case GS_PRIM_LINESTRIP:
        DrawLine(rc, batch);
        break;
    case GS_PRIM_POINT:
    {
        const GSVertex &v = batch.vertices[0];
        const auto &ctx = state.context;
        int px = static_cast<int>(v.x) - (ctx.xyoffset.ofx >> 4);
        int py = static_cast<int>(v.y) - (ctx.xyoffset.ofy >> 4);
        WritePixel(rc, state, px, py, static_cast<u32>(v.z), v.r, v.g, v.b, v.a, v.fog);
        break;
    }
    default:
        break;
    }
}

void GSCpuBackend::SetupPixelPipeline(RasterContext &rc, const GSDrawState &state)
{
    const auto &ctx = state.context;
    PixelSetup &ps = rc.pixelSetup;

    ps.scissorX0 = ctx.scissor.x0;
    ps.scissorX1 = ctx.scissor.x1;
    ps.scissorY0 = ctx.scissor.y0;
    ps.scissorY1 = ctx.scissor.y1;
    ps.fbp = GSInternal::framePageBaseToBlock(ctx.frame.fbp);
    ps.fbw = std::max<uint32_t>(ctx.frame.fbw, 1u);
    ps.fpsm = ctx.frame.psm;
    ps.zbp = GSInternal::framePageBaseToBlock(ctx.zbuf.zbp);
    ps.zpsm = ctx.zbuf.psm;
    ps.fbmsk = ctx.frame.fbmsk;
    ps.ztestMethod = static_cast<uint32_t>((ctx.test >> 17) & 3u);
    ps.zmask = ctx.zbuf.zmask != 0;
    ps.fge = state.prim.fge;
    // TEMP diag (PS2X_NO_ABE=1): draw everything opaque. Amplitude's tunnel is almost all additive
    // sprites, which saturate the frame; with blending off the geometry underneath is visible.
    static const bool s_noAbe = []()
    {
        const char *value = std::getenv("PS2X_NO_ABE");
        return value != nullptr && *value != '0' && *value != '\0';
    }();
    ps.abe = state.prim.abe && !s_noAbe;
    ps.fbaSet = (ctx.fba & 0x1ull) != 0ull && ctx.frame.psm != GS_PSM_CT24;
    ps.destAlphaTestNeedsRead = ((ctx.test >> 14) & 0x1u) != 0u &&
                                (ps.fpsm == GS_PSM_CT32 || ps.fpsm == GS_PSM_CT16 || ps.fpsm == GS_PSM_CT16S);
    ps.frameIs16Bit = bitsPerPixel(ps.fpsm) == 16;
    ps.frameIsCt24 = ps.fpsm == GS_PSM_CT24;
    ps.frameIsCt32 = ps.fpsm == GS_PSM_CT32;
    ps.readFrame = m_readVramFuncs[ps.fpsm & 0x3Fu];
    ps.readDepth = m_readVramFuncs[ps.zpsm & 0x3Fu];
    ps.writeFrame = m_writeVramFuncs[ps.fpsm & 0x3Fu];
    ps.writeDepth = m_writeVramFuncs[ps.zpsm & 0x3Fu];

    // Everything SampleTexture needs that is fixed for the primitive, resolved once here rather
    // than per texel. See the comment on PixelSetup's texture block.
    const auto &tex = ctx.tex0;
    const uint64_t clamp = ctx.clamp;
    ps.texWidth = state.textureWidth;
    ps.texHeight = state.textureHeight;
    ps.texWrapU = static_cast<uint8_t>(clamp & 0x3u);
    ps.texWrapV = static_cast<uint8_t>((clamp >> 2) & 0x3u);
    ps.texMinU = static_cast<uint16_t>((clamp >> 4) & 0x3FFu);
    ps.texMaxU = static_cast<uint16_t>((clamp >> 14) & 0x3FFu);
    ps.texMinV = static_cast<uint16_t>((clamp >> 24) & 0x3FFu);
    ps.texMaxV = static_cast<uint16_t>((clamp >> 34) & 0x3FFu);
    ps.texPsm = tex.psm;
    ps.texBase = tex.tbp0;
    ps.texBufferWidth = tex.tbw;
    ps.readTexel = m_readVramFuncs[tex.psm & 0x3Fu];

    const uint64_t alphaReg = ctx.alpha;
    ps.blendASel = static_cast<uint8_t>(alphaReg & 3u);
    ps.blendBSel = static_cast<uint8_t>((alphaReg >> 2) & 3u);
    ps.blendCSel = static_cast<uint8_t>((alphaReg >> 4) & 3u);
    ps.blendDSel = static_cast<uint8_t>((alphaReg >> 6) & 3u);
    ps.blendFix = static_cast<uint8_t>((alphaReg >> 32) & 0xFFu);
    ps.alphaTestEnabled = (ctx.test & 0x1u) != 0u;
    ps.alphaTestFunc = static_cast<uint8_t>((ctx.test >> 1) & 0x7u);
    ps.alphaTestRef = static_cast<uint8_t>((ctx.test >> 4) & 0xFFu);
    ps.alphaFailMode = static_cast<uint8_t>((ctx.test >> 12) & 0x3u);
    ps.destAlphaTestEnabled = ((ctx.test >> 14) & 0x1u) != 0u;
    ps.destAlphaTestMode = ((ctx.test >> 15) & 0x1u) != 0u;
    switch (tex.psm)
    {
    case GS_PSM_CT32:
    case GS_PSM_Z32:
    case GS_PSM_CT24:
    case GS_PSM_Z24:
        ps.texelKind = PixelSetup::TexelKind::Direct;
        break;
    case GS_PSM_CT16:
    case GS_PSM_CT16S:
    case GS_PSM_Z16:
    case GS_PSM_Z16S:
        ps.texelKind = PixelSetup::TexelKind::Rgba5551;
        break;
    case GS_PSM_T8:
    case GS_PSM_T8H:
    case GS_PSM_T4:
    case GS_PSM_T4HL:
    case GS_PSM_T4HH:
        ps.texelKind = PixelSetup::TexelKind::Palettised;
        break;
    default:
        ps.texelKind = PixelSetup::TexelKind::Unsupported;
        break;
    }
}

void GSCpuBackend::WritePixel(RasterContext &rc, const GSDrawState &state, int x, int y, int z, uint8_t r, uint8_t g, uint8_t b, uint8_t a, uint8_t fog)
{
    ++rc.pixelsTried;
    const auto &ctx = state.context;
    const PixelSetup &ps = rc.pixelSetup;
    if (!m_vram) // the accessors below are called directly, so the guard moves here
        return;
    if (x < ps.scissorX0 || x > ps.scissorX1 || y < ps.scissorY0 || y > ps.scissorY1)
        return;
    if (y < rc.bandY0 || y > rc.bandY1) // another worker owns this scanline
        return;

    if (ps.fge)
    {
        const uint32_t inverseFog = 255u - fog;
        auto applyFog = [&](uint8_t input, uint8_t fogColor) -> uint8_t
        {
            return static_cast<uint8_t>(((static_cast<uint32_t>(fog) * input) >> 8) + ((inverseFog * fogColor) >> 8));
        };

        r = applyFog(r, state.fogR);
        g = applyFog(g, state.fogG);
        b = applyFog(b, state.fogB);
    }

    const u32 fbp = ps.fbp;
    const u32 fbw = ps.fbw;
    const u32 fpsm = ps.fpsm;
    const u32 zbp = ps.zbp;
    const u32 zpsm = ps.zpsm;

    const PixelWriteMask writeMask = classifyAlphaTestDecoded(
        ps.alphaTestEnabled, ps.alphaTestFunc, ps.alphaTestRef, ps.alphaFailMode,
        a, static_cast<uint8_t>(fpsm));
    if (!writeMask.writesAnything())
    {
        return;
    }

    const uint32_t ztestMethod = ps.ztestMethod;
    const bool alphaBlendEnabled = ps.abe;
    const bool preserveDestinationAlpha = writeMask.writeRgb && !writeMask.writeAlpha && ps.frameIsCt32;

    // small optimization, avoid reading the framebuffer for simple draws
    // TODO: only one address lookup for rmw
    const bool frmw = ps.destAlphaTestNeedsRead || (writeMask.writesFramebuffer() && ((ps.fbmsk != 0) || alphaBlendEnabled || preserveDestinationAlpha));

    u32 rawFramebufferPixel = 0;
    u32 fbrgba = 0;
    if (frmw)
    {
        rawFramebufferPixel = ps.readFrame(m_vram, fbp, fbw, x, y);
        fbrgba = rawFramebufferPixel;

        if (ps.frameIs16Bit)
        {
            fbrgba = Rgba5551ToRgba8888(fbrgba);
        }
        else if (ps.frameIsCt24)
        {
            // The GS supplies 0x80 as destination alpha for RGB24 blending.
            fbrgba |= 0x80000000u;
        }
    }

    if (!passesDestinationAlphaTestDecoded(ps.destAlphaTestEnabled, ps.destAlphaTestMode,
                                          static_cast<uint8_t>(fpsm), rawFramebufferPixel))
    {
        return;
    }

    bool zpass = false;
    uint32_t storedZ = 0u;
    switch (ztestMethod)
    {
    case 0:
        zpass = false;
        break;
    case 1:
        zpass = true;
        break;
    case 2:
        storedZ = ps.readDepth(m_vram, zbp, fbw, x, y);
        zpass = static_cast<uint32_t>(z) >= storedZ;
        break;
    case 3:
        storedZ = ps.readDepth(m_vram, zbp, fbw, x, y);
        zpass = static_cast<uint32_t>(z) > storedZ;
        break;
    }

    if (!zpass)
    {
        return;
    }

    if (writeMask.writesFramebuffer())
    {
        ++rc.pixelsWritten;
        const u8 srcR = r;
        const u8 srcG = g;
        const u8 srcB = b;

        if (ps.abe)
        {
            uint8_t dr = fbrgba & 0xFF;
            uint8_t dg = (fbrgba >> 8) & 0xFF;
            uint8_t db = (fbrgba >> 16) & 0xFF;
            uint8_t da = (fbrgba >> 24) & 0xFF;

            // PABE disables alpha blending when the source alpha MSB is clear.
            if (!(state.pabe && (a & 0x80u) == 0u))
            {
                const uint8_t asel = ps.blendASel;
                const uint8_t bsel = ps.blendBSel;
                const uint8_t csel = ps.blendCSel;
                const uint8_t dsel = ps.blendDSel;
                const uint8_t fix = ps.blendFix;

                auto pickRGB = [&](uint8_t sel, int cs, int cd) -> int
                {
                    if (sel == 0)
                        return cs;
                    if (sel == 1)
                        return cd;
                    return 0;
                };
                int cAlpha = (csel == 0) ? a : (csel == 1) ? da
                                                           : fix;

                r = clampU8(((pickRGB(asel, r, dr) - pickRGB(bsel, r, dr)) * cAlpha >> 7) + pickRGB(dsel, r, dr));
                g = clampU8(((pickRGB(asel, g, dg) - pickRGB(bsel, g, dg)) * cAlpha >> 7) + pickRGB(dsel, g, dg));
                b = clampU8(((pickRGB(asel, b, db) - pickRGB(bsel, b, db)) * cAlpha >> 7) + pickRGB(dsel, b, db));
            }
            else
            {
                r = srcR;
                g = srcG;
                b = srcB;
            }
        }

        if (writeMask.writeAlpha && ps.fbaSet)
        {
            a = static_cast<uint8_t>(a | 0x80u);
        }

        u32 pixel = pack32(r, g, b, a);

        if (ps.fbmsk != 0)
        {
            pixel = (pixel & ~ps.fbmsk) | (fbrgba & ps.fbmsk);
        }

        if (preserveDestinationAlpha)
        {
            pixel = (pixel & 0x00FFFFFFu) | (fbrgba & 0xFF000000u);
        }

        // format conversion
        if (ps.frameIs16Bit)
        {
            pixel = Rgba8888ToRgba5551(pixel);
        }

        ps.writeFrame(m_vram, fbp, fbw, x, y, pixel);
    }

    if (writeMask.writeDepth && !ps.zmask)
    {
        ps.writeDepth(m_vram, zbp, fbw, x, y, z);
    }
}

void GSCpuBackend::EnsureClutCache(RasterContext &rc, const GSDrawState &state)
{
    const auto &tex = state.context.tex0;
    const uint8_t psm = tex.psm;

    uint32_t count = 0;
    switch (psm)
    {
    case GS_PSM_T8:
    case GS_PSM_T8H:
        count = 256u;
        break;
    case GS_PSM_T4:
    case GS_PSM_T4HL:
    case GS_PSM_T4HH:
        count = 16u;
        break;
    default:
        rc.clutCacheValid = false;
        return;
    }

    uint64_t key = static_cast<uint64_t>(tex.cbp) & 0x3FFFu;
    key |= static_cast<uint64_t>(tex.cpsm & 0x3Fu) << 14;
    key |= static_cast<uint64_t>(tex.csm & 0x1u) << 20;
    key |= static_cast<uint64_t>(tex.csa & 0x1Fu) << 21;
    key |= static_cast<uint64_t>(psm & 0x3Fu) << 26;
    key |= static_cast<uint64_t>(state.texclut.cbw & 0x3Fu) << 32;
    key |= static_cast<uint64_t>(state.texclut.cou & 0x3Fu) << 38;
    key |= static_cast<uint64_t>(state.texclut.cov & 0x3FFu) << 44;
    key ^= static_cast<uint64_t>(state.texa.ta0) << 54;
    key ^= static_cast<uint64_t>(state.texa.ta1) << 46;
    key ^= static_cast<uint64_t>(state.texa.aem ? 1u : 0u) << 63;

    if (rc.clutCacheValid && rc.clutCacheKey == key && rc.clutCacheEpoch == m_vramEpoch && rc.clutCacheCount >= count)
    {
        return;
    }

    for (uint32_t index = 0; index < count; ++index)
    {
        rc.clutCache[index] = LookupClutUncached(state, static_cast<uint8_t>(index), tex.cbp, tex.cpsm,
                                                tex.csm, tex.csa, psm);
    }

    rc.clutCacheKey = key;
    rc.clutCacheEpoch = m_vramEpoch;
    rc.clutCacheCount = count;
    rc.clutCacheValid = true;
}

uint32_t GSCpuBackend::LookupCLUT(const GSDrawState &state,
                                  uint8_t index,
                                  uint32_t cbp,
                                  uint8_t cpsm,
                                  uint8_t csm,
                                  uint8_t csa,
                                  uint8_t sourcePsm)
{
    return LookupClutUncached(state, index, cbp, cpsm, csm, csa, sourcePsm);
}

bool GSCpuBackend::ClutReadRect(const GSDrawState &state, uint32_t &bw, uint32_t &x0, uint32_t &y0, uint32_t &x1,
                                uint32_t &y1)
{
    const auto &tex = state.context.tex0;
    uint32_t count = 0;
    switch (tex.psm)
    {
    case GS_PSM_T8:
    case GS_PSM_T8H:
        count = 256u;
        break;
    case GS_PSM_T4:
    case GS_PSM_T4HL:
    case GS_PSM_T4HH:
        count = 16u;
        break;
    default:
        return false;
    }
    uint32_t minX = 0xFFFFFFFFu, minY = 0xFFFFFFFFu, maxX = 0u, maxY = 0u;
    for (uint32_t index = 0; index < count; ++index)
    {
        const uint32_t clutIndex = resolveClutIndex(static_cast<uint8_t>(index), tex.cpsm, tex.csm, tex.csa, tex.psm);
        minX = std::min(minX, clutIndex & 0x0Fu);
        maxX = std::max(maxX, clutIndex & 0x0Fu);
        minY = std::min(minY, clutIndex >> 4);
        maxY = std::max(maxY, clutIndex >> 4);
    }
    bw = (state.texclut.cbw != 0u) ? static_cast<uint32_t>(state.texclut.cbw) : 1u;
    x0 = static_cast<uint32_t>(state.texclut.cou) + minX;
    x1 = static_cast<uint32_t>(state.texclut.cou) + maxX + 1u;
    y0 = static_cast<uint32_t>(state.texclut.cov) + minY;
    y1 = static_cast<uint32_t>(state.texclut.cov) + maxY + 1u;
    return true;
}

uint32_t GSCpuBackend::LookupClutUncached(const GSDrawState &state,
                                  uint8_t index,
                                  uint32_t cbp,
                                  uint8_t cpsm,
                                  uint8_t csm,
                                  uint8_t csa,
                                  uint8_t sourcePsm)
{
    const uint32_t clutIndex = resolveClutIndex(index, cpsm, csm, csa, sourcePsm);
    const uint32_t clutWidth = (state.texclut.cbw != 0u) ? static_cast<uint32_t>(state.texclut.cbw) : 1u;
    const uint32_t clutX = static_cast<uint32_t>(state.texclut.cou) + (clutIndex & 0x0Fu);
    const uint32_t clutY = static_cast<uint32_t>(state.texclut.cov) + (clutIndex >> 4);

    switch (cpsm)
    {
    case GS_PSM_CT32:
        return applyTexa(state.texa, cpsm, GSMem::ReadCT32(m_vram, cbp, clutWidth, clutX, clutY));
    case GS_PSM_CT24:
        return applyTexa(state.texa, cpsm, GSMem::ReadCT24(m_vram, cbp, clutWidth, clutX, clutY));
    case GS_PSM_CT16:
        return applyTexa(state.texa, cpsm, Rgba5551ToRgba8888(GSMem::ReadCT16(m_vram, cbp, clutWidth, clutX, clutY)));
    case GS_PSM_CT16S:
        return applyTexa(state.texa, cpsm, Rgba5551ToRgba8888(GSMem::ReadCT16S(m_vram, cbp, clutWidth, clutX, clutY)));
    default:
        break;
    }

    return 0xFFFF00FFu;
}

uint32_t GSCpuBackend::SampleTexture(RasterContext &rc, const GSDrawState &state, float s, float t, float q, uint16_t u, uint16_t v)
{
    ++rc.texelsSampled;
    const PixelSetup &ps = rc.pixelSetup;

    const int texW = ps.texWidth;
    const int texH = ps.texHeight;
    const uint8_t wrapU = ps.texWrapU;
    const uint8_t wrapV = ps.texWrapV;
    const uint16_t minU = ps.texMinU;
    const uint16_t maxU = ps.texMaxU;
    const uint16_t minV = ps.texMinV;
    const uint16_t maxV = ps.texMaxV;

    float texUf, texVf;
    if (state.prim.fst)
    {
        texUf = static_cast<float>(u) / 16.0f;
        texVf = static_cast<float>(v) / 16.0f;
    }
    else
    {
        const float invQ = 1.0f / fabsQ(q);
        texUf = s * invQ * static_cast<float>(texW);
        texVf = t * invQ * static_cast<float>(texH);
    }

    auto samplePoint = [&](int sampleU, int sampleV) -> uint32_t
    {
        sampleU = wrapTextureCoordinate(sampleU, texW, wrapU, minU, maxU);
        sampleV = wrapTextureCoordinate(sampleV, texH, wrapV, minV, maxV);

        if (!m_vram || ps.readTexel == nullptr)
            return 0xFFFF00FFu;
        const u32 out = ps.readTexel(m_vram, ps.texBase, ps.texBufferWidth,
                                     static_cast<uint32_t>(sampleU), static_cast<uint32_t>(sampleV));

        switch (ps.texelKind)
        {
        case PixelSetup::TexelKind::Direct:
            return applyTexa(state.texa, static_cast<uint8_t>(ps.texPsm), out);
        case PixelSetup::TexelKind::Rgba5551:
            return applyTexa(state.texa, static_cast<uint8_t>(ps.texPsm), Rgba5551ToRgba8888(out));
        case PixelSetup::TexelKind::Palettised:
            if (rc.clutCacheValid)
                return rc.clutCache[static_cast<u8>(out) & (rc.clutCacheCount - 1u)];
            return LookupClutUncached(state, static_cast<u8>(out), state.context.tex0.cbp,
                                      state.context.tex0.cpsm, state.context.tex0.csm,
                                      state.context.tex0.csa, static_cast<uint8_t>(ps.texPsm));
        default:
            break;
        }

        return 0xFFFF00FFu;
    };

    if (!state.linearFilter)
    {
        return samplePoint(static_cast<int>(texUf), static_cast<int>(texVf));
    }

    const float sampleU = texUf - 0.5f;
    const float sampleV = texVf - 0.5f;
    const int u0 = static_cast<int>(std::floor(sampleU));
    const int v0 = static_cast<int>(std::floor(sampleV));
    const int u1 = u0 + 1;
    const int v1 = v0 + 1;
    const float fx = sampleU - static_cast<float>(u0);
    const float fy = sampleV - static_cast<float>(v0);

    const uint32_t c00 = samplePoint(u0, v0);
    const uint32_t c10 = samplePoint(u1, v0);
    const uint32_t c01 = samplePoint(u0, v1);
    const uint32_t c11 = samplePoint(u1, v1);

    return bilinearBlendRgba(c00, c10, c01, c11, fx, fy);
}


void GSCpuBackend::DrawSprite(RasterContext &rc, const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    const auto &ctx = state.context;

    int ofx = ctx.xyoffset.ofx >> 4;
    int ofy = ctx.xyoffset.ofy >> 4;

    int x0 = static_cast<int>(v0.x) - ofx;
    int y0 = static_cast<int>(v0.y) - ofy;
    int x1 = static_cast<int>(v1.x) - ofx;
    int y1 = static_cast<int>(v1.y) - ofy;
    u32 z1 = static_cast<u32>(v1.z);

    if (x0 > x1)
        std::swap(x0, x1);
    if (y0 > y1)
        std::swap(y0, y1);

    const int unclippedX0 = x0;
    const int unclippedY0 = y0;
    const int spanX = std::max(1, x1 - x0);
    const int spanY = std::max(1, y1 - y0);
    const int unclippedX1 = unclippedX0 + spanX - 1;
    const int unclippedY1 = unclippedY0 + spanY - 1;

    // If the sprite rectangle is fully outside scissor, nothing should render.
    if (unclippedX1 < ctx.scissor.x0 || unclippedX0 > ctx.scissor.x1 ||
        unclippedY1 < ctx.scissor.y0 || unclippedY0 > ctx.scissor.y1)
        return;

    const int drawX0 = clampInt(unclippedX0, ctx.scissor.x0, ctx.scissor.x1);
    const int drawY0 = clampInt(unclippedY0, ctx.scissor.y0, ctx.scissor.y1);
    const int drawX1 = clampInt(unclippedX1, ctx.scissor.x0, ctx.scissor.x1);
    const int drawY1 = clampInt(unclippedY1, ctx.scissor.y0, ctx.scissor.y1);

    const uint64_t alphaReg = ctx.alpha;
    const uint8_t alphaMode = static_cast<uint8_t>(alphaReg & 0xFFu);
    const uint8_t alphaFix = static_cast<uint8_t>((alphaReg >> 32) & 0xFFu);

    uint8_t r = v1.r, g = v1.g, b = v1.b, a = v1.a;

    if (state.prim.tme)
    {
        const auto &tex = ctx.tex0;
        const int texW = state.textureWidth;
        const int texH = state.textureHeight;

        float u0f, v0f, u1f, v1f;
        if (state.prim.fst)
        {
            u0f = static_cast<float>(v0.u >> 4);
            v0f = static_cast<float>(v0.v >> 4);
            u1f = static_cast<float>(v1.u >> 4);
            v1f = static_cast<float>(v1.v >> 4);
        }
        else
        {
            const float q0 = fabsQ(v0.q);
            const float q1 = fabsQ(v1.q);
            u0f = (v0.s / q0) * static_cast<float>(texW);
            v0f = (v0.t / q0) * static_cast<float>(texH);
            u1f = (v1.s / q1) * static_cast<float>(texW);
            v1f = (v1.t / q1) * static_cast<float>(texH);
        }

        float spriteW = static_cast<float>(spanX);
        float spriteH = static_cast<float>(spanY);
        if (spriteW < 1.0f)
            spriteW = 1.0f;
        if (spriteH < 1.0f)
            spriteH = 1.0f;

        for (int y = std::max(drawY0, rc.bandY0); y <= std::min(drawY1, rc.bandY1); ++y)
        {
            float ty = (static_cast<float>(y - unclippedY0) + 0.5f) / spriteH;
            float texVf = v0f + (v1f - v0f) * ty;

            for (int x = drawX0; x <= drawX1; ++x)
            {
                float tx = (static_cast<float>(x - unclippedX0) + 0.5f) / spriteW;
                float texUf = u0f + (u1f - u0f) * tx;
                uint32_t texel = 0xFFFF00FFu;
                if (state.prim.fst)
                {
                    const int fixedU = static_cast<int>((texUf * 16.0f) + 0.5f);
                    const int fixedV = static_cast<int>((texVf * 16.0f) + 0.5f);
                    const uint16_t sampleU = static_cast<uint16_t>(clampInt(fixedU, 0, 0xFFFF));
                    const uint16_t sampleV = static_cast<uint16_t>(clampInt(fixedV, 0, 0xFFFF));
                    texel = SampleTexture(rc, state, 0.0f, 0.0f, 1.0f, sampleU, sampleV);
                }
                else
                {
                    texel = SampleTexture(rc, state, texUf / static_cast<float>(texW), texVf / static_cast<float>(texH), 1.0f, 0u, 0u);
                }

                uint8_t tr = static_cast<uint8_t>(texel & 0xFF);
                uint8_t tg = static_cast<uint8_t>((texel >> 8) & 0xFF);
                uint8_t tb = static_cast<uint8_t>((texel >> 16) & 0xFF);
                uint8_t ta = static_cast<uint8_t>((texel >> 24) & 0xFF);

                const TextureCombineResult color = combineTexture(tex, r, g, b, a, tr, tg, tb, ta);
                WritePixel(rc, state, x, y, z1, color.r, color.g, color.b, color.a, v1.fog);
            }
        }
    }
    else
    {
        for (int y = std::max(drawY0, rc.bandY0); y <= std::min(drawY1, rc.bandY1); ++y)
            for (int x = drawX0; x <= drawX1; ++x)
                WritePixel(rc, state, x, y, z1, r, g, b, a, v1.fog);
    }
}



void GSCpuBackend::DrawTriangle(RasterContext &rc, const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    const GSVertex &v2 = batch.vertices[2];
    const auto &ctx = state.context;

    int ofx = ctx.xyoffset.ofx >> 4;
    int ofy = ctx.xyoffset.ofy >> 4;

    float fx0 = v0.x - static_cast<float>(ofx);
    float fy0 = v0.y - static_cast<float>(ofy);
    float fx1 = v1.x - static_cast<float>(ofx);
    float fy1 = v1.y - static_cast<float>(ofy);
    float fx2 = v2.x - static_cast<float>(ofx);
    float fy2 = v2.y - static_cast<float>(ofy);

    int minX = static_cast<int>(std::floor(std::min({fx0, fx1, fx2})));
    int maxX = static_cast<int>(std::ceil(std::max({fx0, fx1, fx2})));
    int minY = static_cast<int>(std::floor(std::min({fy0, fy1, fy2})));
    int maxY = static_cast<int>(std::ceil(std::max({fy0, fy1, fy2})));

    minX = clampInt(minX, ctx.scissor.x0, ctx.scissor.x1);
    maxX = clampInt(maxX, ctx.scissor.x0, ctx.scissor.x1);
    minY = clampInt(minY, ctx.scissor.y0, ctx.scissor.y1);
    maxY = clampInt(maxY, ctx.scissor.y0, ctx.scissor.y1);
    // Skip rows another worker owns before any interpolation or texture sampling happens -
    // rejecting them per pixel would make every worker sample the whole primitive.
    minY = std::max(minY, rc.bandY0);
    maxY = std::min(maxY, rc.bandY1);
    if (minY > maxY)
        return;

    float denom = (fy1 - fy2) * (fx0 - fx2) + (fx2 - fx1) * (fy0 - fy2);
    if (std::fabs(denom) < 0.001f)
        return;


    const float winding = (denom < 0.0f) ? -1.0f : 1.0f;
    const float invAbsDenom = 1.0f / std::fabs(denom);
    constexpr float kEdgeEpsilon = 1.0e-4f;

    // Along a row each barycentric weight is linear in x, so the pixels that can pass the edge
    // test form one span. Scanning only that span avoids walking the whole bounding box of long,
    // thin triangles. The span is widened by a bound on the float error of the per-pixel test
    // (which still decides coverage), so no pixel the full scan would draw is skipped.
    const double invDenom = static_cast<double>(invAbsDenom);
    const double rowA0 = static_cast<double>((fy1 - fy2) * winding) * invDenom;
    const double rowA1 = static_cast<double>((fy2 - fy0) * winding) * invDenom;
    const double rowA2 = -(rowA0 + rowA1);
    const double extent = 2.0 + std::max({std::fabs(static_cast<double>(minX) - fx2), std::fabs(static_cast<double>(maxX) - fx2),
                                          std::fabs(static_cast<double>(minY) - fy2), std::fabs(static_cast<double>(maxY) - fy2)});
    constexpr double kFloatErrorScale = 1.0e-6; // several float ops at ~1.2e-7 relative error each
    const double numErr0 = kFloatErrorScale * extent * (std::fabs(fy1 - fy2) + std::fabs(fx2 - fx1)) * invDenom;
    const double numErr1 = kFloatErrorScale * extent * (std::fabs(fy2 - fy0) + std::fabs(fx0 - fx2)) * invDenom;
    const double numErr2 = numErr0 + numErr1 + kFloatErrorScale;
    auto edgeMargin = [](double slope, double weightError)
    {
        return std::fabs(slope) > 0.0 ? 2.0 + weightError / std::fabs(slope) : std::numeric_limits<double>::infinity();
    };
    const double margin0 = edgeMargin(rowA0, numErr0);
    const double margin1 = edgeMargin(rowA1, numErr1);
    const double margin2 = edgeMargin(rowA2, numErr2);

    for (int y = minY; y <= maxY; ++y)
    {
        float py = static_cast<float>(y) + 0.5f;

        const double rowB0 = (static_cast<double>(fy1 - fy2) * -fx2 + static_cast<double>(fx2 - fx1) * (py - fy2)) * winding * invDenom;
        const double rowB1 = (static_cast<double>(fy2 - fy0) * -fx2 + static_cast<double>(fx0 - fx2) * (py - fy2)) * winding * invDenom;
        const double rowB2 = 1.0 - rowB0 - rowB1;
        double spanStart = static_cast<double>(minX);
        double spanEnd = static_cast<double>(maxX);
        auto narrowSpan = [&](double a, double b, double margin)
        {
            // Pixels with a * (x + 0.5) + b >= -kEdgeEpsilon, widened by margin pixels.
            if (!(margin < 1.0e6))
                return;
            const double edgeX = (-kEdgeEpsilon - b) / a - 0.5;
            if (a > 0.0)
                spanStart = std::max(spanStart, std::floor(edgeX - margin));
            else
                spanEnd = std::min(spanEnd, std::ceil(edgeX + margin));
        };
        narrowSpan(rowA0, rowB0, margin0);
        narrowSpan(rowA1, rowB1, margin1);
        narrowSpan(rowA2, rowB2, margin2);
        if (!(spanStart <= spanEnd))
            continue;
        const int rowMinX = static_cast<int>(spanStart);
        const int rowMaxX = static_cast<int>(spanEnd);

        for (int x = rowMinX; x <= rowMaxX; ++x)
        {
            float px = static_cast<float>(x) + 0.5f;

            float w0 = (((fy1 - fy2) * (px - fx2) + (fx2 - fx1) * (py - fy2)) * winding) * invAbsDenom;
            float w1 = (((fy2 - fy0) * (px - fx2) + (fx0 - fx2) * (py - fy2)) * winding) * invAbsDenom;
            float w2 = 1.0f - w0 - w1;

            if (w0 < -kEdgeEpsilon || w1 < -kEdgeEpsilon || w2 < -kEdgeEpsilon)
                continue;

            double z = v0.z * w0 + v1.z * w1 + v2.z * w2;

            uint8_t r, g, b, a;
            if (state.prim.iip)
            {
                r = clampU8(static_cast<int>(v0.r * w0 + v1.r * w1 + v2.r * w2));
                g = clampU8(static_cast<int>(v0.g * w0 + v1.g * w1 + v2.g * w2));
                b = clampU8(static_cast<int>(v0.b * w0 + v1.b * w1 + v2.b * w2));
                a = clampU8(static_cast<int>(v0.a * w0 + v1.a * w1 + v2.a * w2));
            }
            else
            {
                r = v2.r;
                g = v2.g;
                b = v2.b;
                a = v2.a;
            }

            if (state.prim.tme)
            {
                float is, it, iq;
                uint16_t iu, iv;
                if (state.prim.fst)
                {
                    iu = static_cast<uint16_t>(v0.u * w0 + v1.u * w1 + v2.u * w2);
                    iv = static_cast<uint16_t>(v0.v * w0 + v1.v * w1 + v2.v * w2);
                    is = 0.0f;
                    it = 0.0f;
                    iq = 1.0f;
                }
                else
                {
                    // The GS DDA interpolates the homogeneous S, T and Q
                    // values. Texel coordinates are calculated from S/Q and
                    // T/Q only after interpolation.
                    is = v0.s * w0 + v1.s * w1 + v2.s * w2;
                    it = v0.t * w0 + v1.t * w1 + v2.t * w2;
                    iq = v0.q * w0 + v1.q * w1 + v2.q * w2;
                    iu = 0;
                    iv = 0;
                }

                uint32_t texel = SampleTexture(rc, state, is, it, iq, iu, iv);

                uint8_t tr = static_cast<uint8_t>(texel & 0xFF);
                uint8_t tg = static_cast<uint8_t>((texel >> 8) & 0xFF);
                uint8_t tb = static_cast<uint8_t>((texel >> 16) & 0xFF);
                uint8_t ta = static_cast<uint8_t>((texel >> 24) & 0xFF);

                const auto &tex = ctx.tex0;
                const uint8_t shadeR = r;
                const uint8_t shadeG = g;
                const uint8_t shadeB = b;
                const uint8_t shadeA = a;
                const TextureCombineResult color = combineTexture(tex, shadeR, shadeG, shadeB, shadeA, tr, tg, tb, ta);

                r = color.r;
                g = color.g;
                b = color.b;
                a = color.a;
            }

            const uint8_t fog = clampU8(static_cast<int>(v0.fog * w0 + v1.fog * w1 + v2.fog * w2));
            WritePixel(rc, state, x, y, static_cast<u32>(z + 0.5), r, g, b, a, fog);
        }
    }
}

void GSCpuBackend::DrawLine(RasterContext &rc, const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    const auto &ctx = state.context;

    int ofx = ctx.xyoffset.ofx >> 4;
    int ofy = ctx.xyoffset.ofy >> 4;

    int x0 = static_cast<int>(v0.x) - ofx;
    int y0 = static_cast<int>(v0.y) - ofy;
    int x1 = static_cast<int>(v1.x) - ofx;
    int y1 = static_cast<int>(v1.y) - ofy;

    int dx = std::abs(x1 - x0);
    int dy = -std::abs(y1 - y0);
    int sx = (x0 < x1) ? 1 : -1;
    int sy = (y0 < y1) ? 1 : -1;
    int err = dx + dy;

    int totalSteps = std::max(std::abs(x1 - x0), std::abs(y1 - y0));
    if (totalSteps == 0)
        totalSteps = 1;
    int step = 0;

    for (;;)
    {
        float t = static_cast<float>(step) / static_cast<float>(totalSteps);
        uint8_t r, g, b, a;
        if (state.prim.iip)
        {
            r = clampU8(static_cast<int>(v0.r + (v1.r - v0.r) * t));
            g = clampU8(static_cast<int>(v0.g + (v1.g - v0.g) * t));
            b = clampU8(static_cast<int>(v0.b + (v1.b - v0.b) * t));
            a = clampU8(static_cast<int>(v0.a + (v1.a - v0.a) * t));
        }
        else
        {
            r = v1.r;
            g = v1.g;
            b = v1.b;
            a = v1.a;
        }

        double z = (v0.z + (v1.z - v0.z) * t);
        const uint8_t fog = clampU8(static_cast<int>(v0.fog + (v1.fog - v0.fog) * t));
        WritePixel(rc, state, x0, y0, static_cast<u32>(z), r, g, b, a, fog);

        if (x0 == x1 && y0 == y1)
            break;

        int e2 = 2 * err;
        if (e2 >= dy)
        {
            err += dy;
            x0 += sx;
        }
        if (e2 <= dx)
        {
            err += dx;
            y0 += sy;
        }
        ++step;
    }
}

void GSCpuBackend::BeginTransfer(const GSTransferCommand &command)
{
    ++m_vramEpoch;
    std::lock_guard<std::mutex> lock(m_mutex);
    DrainForExternalAccess();
    m_transfer = command;
    m_transferState.x = command.trxpos.dsax;
    m_transferState.y = command.trxpos.dsay;
    m_transferState.totalPixels = static_cast<uint32_t>(command.trxreg.rrw) * static_cast<uint32_t>(command.trxreg.rrh);
    m_transferState.copiedPixels = 0u;
    m_transferState.direction = command.direction;
    m_transferState.localToHostPendingBytes = 0u;

    if (gsResourcesEnabled())
    {
        const uint8_t psm = (command.direction == 1u) ? command.bitbltbuf.spsm : command.bitbltbuf.dpsm;
        recordGsResourceTransfer(command.direction, m_transferState.totalPixels, psm);
    }

    if (command.direction == 2u)
        PerformLocalToLocalTransfer();
    else if (command.direction == 1u)
        PerformLocalToHostTransfer();
}

void GSCpuBackend::UploadImage(const uint8_t *data, uint32_t sizeBytes)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    DrainForExternalAccess();
    if (!data || sizeBytes == 0u || !m_vram || m_transferState.direction != 0u)
        return;
    if (m_transfer.trxreg.rrw == 0u || m_transfer.trxreg.rrh == 0u || m_transferState.totalPixels == 0u)
        return;

    const uint32_t dbp = m_transfer.bitbltbuf.dbp;
    const uint32_t dbw = std::max<uint32_t>(m_transfer.bitbltbuf.dbw, 1u);
    const uint8_t dpsm = m_transfer.bitbltbuf.dpsm;
    const uint32_t rrw = m_transfer.trxreg.rrw;
    const uint32_t dsax = m_transfer.trxpos.dsax;
    uint32_t offset = 0u;

    auto advancePixel = [&](uint32_t count)
    {
        const uint32_t totalPixels = m_transferState.totalPixels;
        m_transferState.copiedPixels =
            std::min<uint32_t>(totalPixels, m_transferState.copiedPixels + count);

        if (m_transferState.copiedPixels >= totalPixels)
        {
            m_transferState.direction = 3u;
            m_transferState.totalPixels = 0u;
            return;
        }

        m_transferState.x = dsax + (m_transferState.copiedPixels % rrw);
        m_transferState.y = m_transfer.trxpos.dsay + (m_transferState.copiedPixels / rrw);
    };

    while (offset < sizeBytes && m_transferState.direction == 0u)
    {
        switch (dpsm)
        {
        case GS_PSM_CT32:
        case GS_PSM_Z32:
        {
            if (sizeBytes - offset < 4u)
                return;
            uint32_t value = 0u;
            std::memcpy(&value, data + offset, sizeof(value));
            WriteVramUnlocked(dpsm, dbp, dbw, m_transferState.x, m_transferState.y, value);
            offset += 4u;
            advancePixel(1u);
            break;
        }
        case GS_PSM_CT24:
        case GS_PSM_Z24:
        {
            if (sizeBytes - offset < 3u)
                return;
            const uint32_t value = static_cast<uint32_t>(data[offset]) |
                                   (static_cast<uint32_t>(data[offset + 1u]) << 8u) |
                                   (static_cast<uint32_t>(data[offset + 2u]) << 16u);
            WriteVramUnlocked(dpsm, dbp, dbw, m_transferState.x, m_transferState.y, value);
            offset += 3u;
            advancePixel(1u);
            break;
        }
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
        {
            if (sizeBytes - offset < 2u)
                return;
            uint16_t value = 0u;
            std::memcpy(&value, data + offset, sizeof(value));
            WriteVramUnlocked(dpsm, dbp, dbw, m_transferState.x, m_transferState.y, value);
            offset += 2u;
            advancePixel(1u);
            break;
        }
        case GS_PSM_T8:
        case GS_PSM_T8H:
            WriteVramUnlocked(dpsm, dbp, dbw, m_transferState.x, m_transferState.y, data[offset++]);
            advancePixel(1u);
            break;
        case GS_PSM_T4:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH:
        {
            const uint8_t packed = data[offset++];
            const uint32_t firstPixel = m_transferState.copiedPixels;
            WriteVramUnlocked(dpsm, dbp, dbw,
                              dsax + (firstPixel % rrw),
                              m_transfer.trxpos.dsay + (firstPixel / rrw),
                              packed & 0x0Fu);
            if (firstPixel + 1u < m_transferState.totalPixels)
            {
                const uint32_t secondPixel = firstPixel + 1u;
                WriteVramUnlocked(dpsm, dbp, dbw,
                                  dsax + (secondPixel % rrw),
                                  m_transfer.trxpos.dsay + (secondPixel / rrw),
                                  (packed >> 4u) & 0x0Fu);
            }
            advancePixel(std::min<uint32_t>(2u, m_transferState.totalPixels - firstPixel));
            break;
        }
        default:
            return;
        }
    }
}

void GSCpuBackend::PerformLocalToLocalTransfer()
{
    ++m_vramEpoch;
    if (!m_vram)
        return;

    const uint32_t rrw = m_transfer.trxreg.rrw;
    const uint32_t rrh = m_transfer.trxreg.rrh;
    const uint32_t total = rrw * rrh;
    if (total == 0u)
    {
        m_transferState.direction = 3u;
        return;
    }
    for (uint32_t pixel = 0; pixel < total; ++pixel)
    {
        uint32_t x = pixel % rrw;
        uint32_t y = pixel / rrw;
        if ((m_transfer.trxpos.dir & 0x2u) != 0u)
            x = rrw - x - 1u;
        if ((m_transfer.trxpos.dir & 0x1u) != 0u)
            y = rrh - y - 1u;

        const uint32_t value = ReadVramUnlocked(m_transfer.bitbltbuf.spsm,
                                                m_transfer.bitbltbuf.sbp,
                                                std::max<uint32_t>(m_transfer.bitbltbuf.sbw, 1u),
                                                x + m_transfer.trxpos.ssax,
                                                y + m_transfer.trxpos.ssay);
        WriteVramUnlocked(m_transfer.bitbltbuf.dpsm,
                          m_transfer.bitbltbuf.dbp,
                          std::max<uint32_t>(m_transfer.bitbltbuf.dbw, 1u),
                          x + m_transfer.trxpos.dsax,
                          y + m_transfer.trxpos.dsay,
                          value);
    }

    m_transferState.copiedPixels = total;
    m_transferState.direction = 3u;
}

void GSCpuBackend::PerformLocalToHostTransfer()
{
    m_localToHostBuffer.clear();
    m_localToHostReadPos = 0u;
    if (!m_vram)
        return;

    const uint32_t rrw = m_transfer.trxreg.rrw;
    const uint32_t rrh = m_transfer.trxreg.rrh;
    const uint32_t sbw = std::max<uint32_t>(m_transfer.bitbltbuf.sbw, 1u);
    const uint8_t spsm = m_transfer.bitbltbuf.spsm;
    const uint32_t bpp = static_cast<uint32_t>(GSMem::BitsPerPixel(static_cast<GSMem::PixelStorageMode>(spsm)));
    const uint32_t total = rrw * rrh;
    m_localToHostBuffer.reserve((static_cast<size_t>(total) * bpp + 7u) / 8u);

    for (uint32_t pixel = 0u; pixel < total; ++pixel)
    {
        const uint32_t x = pixel % rrw;
        const uint32_t y = pixel / rrw;
        const uint32_t value = ReadVramUnlocked(spsm,
                                                m_transfer.bitbltbuf.sbp,
                                                sbw,
                                                x + m_transfer.trxpos.ssax,
                                                y + m_transfer.trxpos.ssay);
        switch (bpp)
        {
        case 32:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 8u));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 16u));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 24u));
            break;
        case 24:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 8u));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 16u));
            break;
        case 16:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 8u));
            break;
        case 8:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            break;
        case 4:
        {
            if ((pixel & 1u) != 0u)
                break;
            uint32_t next = 0u;
            if (pixel + 1u < total)
            {
                const uint32_t nextPixel = pixel + 1u;
                const uint32_t nextX = nextPixel % rrw;
                const uint32_t nextY = nextPixel / rrw;
                next = ReadVramUnlocked(spsm, m_transfer.bitbltbuf.sbp, sbw,
                                        nextX + m_transfer.trxpos.ssax,
                                        nextY + m_transfer.trxpos.ssay);
            }
            m_localToHostBuffer.push_back(static_cast<uint8_t>((value & 0x0Fu) | ((next & 0x0Fu) << 4u)));
            break;
        }
        default:
            break;
        }
    }

    m_transferState.copiedPixels = total;
    m_transferState.localToHostPendingBytes = m_localToHostBuffer.size();
}

uint32_t GSCpuBackend::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    DrainForExternalAccess();
    if (!dst || maxBytes == 0u || m_localToHostReadPos >= m_localToHostBuffer.size())
        return 0u;
    const size_t count = std::min<size_t>(maxBytes, m_localToHostBuffer.size() - m_localToHostReadPos);
    std::memcpy(dst, m_localToHostBuffer.data() + m_localToHostReadPos, count);
    m_localToHostReadPos += count;
    m_transferState.localToHostPendingBytes = m_localToHostBuffer.size() - m_localToHostReadPos;
    return static_cast<uint32_t>(count);
}

bool GSCpuBackend::ClearFramebuffer(const GSContext &context, uint32_t rgba)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    DrainForExternalAccess();
    if (!m_vram || context.frame.fbw == 0u)
        return false;

    const uint32_t x0 = context.scissor.x0;
    const uint32_t x1 = std::max<uint32_t>(x0, context.scissor.x1);
    const uint32_t y0 = context.scissor.y0;
    const uint32_t y1 = std::max<uint32_t>(y0, context.scissor.y1);
    uint8_t r = static_cast<uint8_t>(rgba);
    uint8_t g = static_cast<uint8_t>(rgba >> 8u);
    uint8_t b = static_cast<uint8_t>(rgba >> 16u);
    uint8_t a = static_cast<uint8_t>(rgba >> 24u);
    if ((context.fba & 1ull) != 0ull && context.frame.psm != GS_PSM_CT24)
        a |= 0x80u;

    const uint32_t fbp = GSInternal::framePageBaseToBlock(context.frame.fbp);
    const uint32_t fbw = std::max<uint32_t>(context.frame.fbw, 1u);
    if (context.frame.psm == GS_PSM_CT32 || context.frame.psm == GS_PSM_CT24)
    {
        const uint32_t source = static_cast<uint32_t>(r) |
                                (static_cast<uint32_t>(g) << 8u) |
                                (static_cast<uint32_t>(b) << 16u) |
                                (static_cast<uint32_t>(a) << 24u);
        for (uint32_t y = y0; y <= y1; ++y)
            for (uint32_t x = x0; x <= x1; ++x)
            {
                uint32_t pixel = source;
                if (context.frame.fbmsk != 0u)
                {
                    const uint32_t old = ReadVramUnlocked(context.frame.psm, fbp, fbw, x, y);
                    pixel = (pixel & ~context.frame.fbmsk) | (old & context.frame.fbmsk);
                }
                WriteVramUnlocked(context.frame.psm, fbp, fbw, x, y, pixel);
            }
        return true;
    }

    if (context.frame.psm == GS_PSM_CT16 || context.frame.psm == GS_PSM_CT16S)
    {
        const uint16_t source = encodeFramePixelPSMCT16(r, g, b, a);
        const uint16_t mask = static_cast<uint16_t>(context.frame.fbmsk);
        for (uint32_t y = y0; y <= y1; ++y)
            for (uint32_t x = x0; x <= x1; ++x)
            {
                uint16_t pixel = source;
                if (mask != 0u)
                {
                    const uint16_t old = static_cast<uint16_t>(ReadVramUnlocked(context.frame.psm, fbp, fbw, x, y));
                    pixel = static_cast<uint16_t>((pixel & ~mask) | (old & mask));
                }
                WriteVramUnlocked(context.frame.psm, fbp, fbw, x, y, pixel);
            }
        return true;
    }
    return false;
}

bool GSCpuBackend::CopyFrameToHostRgba(const GSFrameReg &frame,
                                       uint32_t width,
                                       uint32_t height,
                                       std::vector<uint8_t> &outPixels,
                                       bool preserveAlpha,
                                       bool useLocalMemoryLayout,
                                       bool frameBaseIsPages,
                                       uint32_t sourceOriginX,
                                       uint32_t sourceOriginY) const
{
    if (!m_vram || m_vramSize == 0u)
        return false;

    outPixels.assign(kHostFrameWidth * kHostFrameHeight * 4u, 0u);
    const uint32_t baseBytes = frameBaseIsPages ? frame.fbp * 8192u : frame.fbp * 256u;
    const uint32_t basePtr = frameBaseIsPages ? GSInternal::framePageBaseToBlock(frame.fbp) : frame.fbp;
    const uint32_t fbw = frame.fbw ? frame.fbw : kHostFrameWidth / 64u;
    const uint32_t bytesPerPixel = (frame.psm == GS_PSM_CT16 || frame.psm == GS_PSM_CT16S) ? 2u : 4u;
    const uint32_t stride = fbw * 64u * bytesPerPixel;

    for (uint32_t y = 0; y < height; ++y)
    {
        uint8_t *dst = outPixels.data() + y * kHostFrameWidth * 4u;
        for (uint32_t x = 0; x < width; ++x)
        {
            const uint32_t sx = sourceOriginX + x;
            const uint32_t sy = sourceOriginY + y;
            if (frame.psm == GS_PSM_CT32 || frame.psm == GS_PSM_CT24)
            {
                uint32_t color = 0u;
                if (useLocalMemoryLayout)
                    color = ReadVramUnlocked(frame.psm, basePtr, fbw, sx, sy);
                else
                {
                    const uint32_t pixelBytes = frame.psm == GS_PSM_CT24 ? 3u : 4u;
                    const uint64_t offset = static_cast<uint64_t>(baseBytes) + static_cast<uint64_t>(sy) * stride + static_cast<uint64_t>(sx) * pixelBytes;
                    if (offset + pixelBytes > m_vramSize)
                        return false;
                    color = m_vram[offset] | (static_cast<uint32_t>(m_vram[offset + 1u]) << 8u) |
                            (static_cast<uint32_t>(m_vram[offset + 2u]) << 16u);
                    if (pixelBytes == 4u)
                        color |= static_cast<uint32_t>(m_vram[offset + 3u]) << 24u;
                }
                dst[x * 4u] = static_cast<uint8_t>(color);
                dst[x * 4u + 1u] = static_cast<uint8_t>(color >> 8u);
                dst[x * 4u + 2u] = static_cast<uint8_t>(color >> 16u);
                dst[x * 4u + 3u] = preserveAlpha && frame.psm != GS_PSM_CT24 ? static_cast<uint8_t>(color >> 24u) : 255u;
            }
            else if (frame.psm == GS_PSM_CT16 || frame.psm == GS_PSM_CT16S)
            {
                uint16_t color = 0u;
                if (useLocalMemoryLayout)
                    color = static_cast<uint16_t>(ReadVramUnlocked(frame.psm, basePtr, fbw, sx, sy));
                else
                {
                    const uint64_t offset = static_cast<uint64_t>(baseBytes) + static_cast<uint64_t>(sy) * stride + static_cast<uint64_t>(sx) * 2u;
                    if (offset + 2u > m_vramSize)
                        return false;
                    std::memcpy(&color, m_vram + offset, sizeof(color));
                }
                const uint32_t r = color & 31u;
                const uint32_t g = (color >> 5u) & 31u;
                const uint32_t b = (color >> 10u) & 31u;
                dst[x * 4u] = static_cast<uint8_t>((r << 3u) | (r >> 2u));
                dst[x * 4u + 1u] = static_cast<uint8_t>((g << 3u) | (g >> 2u));
                dst[x * 4u + 2u] = static_cast<uint8_t>((b << 3u) | (b >> 2u));
                dst[x * 4u + 3u] = preserveAlpha ? ((color & 0x8000u) ? 0x80u : 0u) : 255u;
            }
            else
            {
                outPixels.clear();
                return false;
            }
        }
    }
    return true;
}

PresentationFrame GSCpuBackend::Present(const GSPresentationRequest &request)
{
    {
        // PS2X_VU_DIVSTATS=1: per-frame degenerate-divide counts, so the frame that washes
        // the screen green can be compared with the one before it.
        static const bool s_divStats = []()
        {
            const char *value = std::getenv("PS2X_VU_DIVSTATS");
            return value != nullptr && *value != 0 && *value != '0';
        }();
        if (s_divStats)
        {
            static uint64_t s_lastDiv = 0, s_lastRsq = 0, s_lastHuge = 0, s_lastTot = 0;
            const uint64_t d = ps2xgfx::g_census.vuDivZero;
            const uint64_t r = ps2xgfx::g_census.vuRsqrtZero;
            const uint64_t h = ps2xgfx::g_census.vuDivHuge;
            const uint64_t t = ps2xgfx::g_census.vuDivTotal;
            std::cerr << "[vudiv] tick=" << request.vsyncTick
                      << " total=" << (t - s_lastTot)
                      << " div0=" << (d - s_lastDiv)
                      << " rsqrt0=" << (r - s_lastRsq)
                      << " huge=" << (h - s_lastHuge) << std::endl;
            s_lastDiv = d; s_lastRsq = r; s_lastHuge = h; s_lastTot = t;
        }
    }
    if (gsPrimDumpEnabled())
        primDumpFrameBoundary(request.vsyncTick);
    if (gsGiantThreshold() != 0u)
    {
        {
            std::lock_guard<std::mutex> giantLock(g_gsGiant.mutex);
            if (g_gsGiant.frameGiants != 0u)
                std::cerr << "[gsgiantframe] tick=" << request.vsyncTick
                          << " giants=" << g_gsGiant.frameGiants
                          << " prims=" << g_gsGiant.framePrims << std::endl;
            g_gsGiant.frameGiants = 0u;
            g_gsGiant.framePrims = 0u;
        }
        static uint32_t s_gsGiantReports = 0u;
        if (++s_gsGiantReports % 128u == 0u)
            reportGsGiant();
    }
    if (gsResourcesEnabled())
    {
        gsResourceFrameBoundary();
        static uint32_t s_gsResourceReports = 0u;
        if (++s_gsResourceReports % 128u == 0u)
            reportGsResources();
    }
    // Snapshot local memory under the backend lock, then perform the expensive
    // display conversion without holding the producer-side raster lock.
    thread_local std::vector<uint8_t> snapshot;
    SnapshotVram(snapshot);
    if (snapshot.empty())
        return {};

    // Read-only: this backend only converts the snapshot for display, so it starts no raster
    // pool. It used to, which is why the process held sixty raster workers (§4 #97).
    thread_local GSCpuBackend snapshotBackend;
    snapshotBackend.InitializeStorage(snapshot.data(), static_cast<uint32_t>(snapshot.size()), false);
    return snapshotBackend.PresentFromLocalMemory(request);
}

PresentationFrame GSCpuBackend::PresentFromLocalMemory(const GSPresentationRequest &request)
{
    PresentationFrame result{};
    const GSPmodeState pmode = decodePmode(request.pmode);
    const GSSmode2State smode2 = decodeSMode2(request.smode2);
    const bool fieldMode = smode2.interlaced && !smode2.frameMode;
    const bool oddField = (request.vsyncTick & 1ull) != 0ull;
    const GSFrameReg displayFrame1 = decodeDisplayFrame(request.dispfb1);
    const GSFrameReg displayFrame2 = decodeDisplayFrame(request.dispfb2);
    const GSDisplayReadOrigin origin1 = decodeDisplayReadOrigin(request.dispfb1);
    const GSDisplayReadOrigin origin2 = decodeDisplayReadOrigin(request.dispfb2);
    uint32_t width1 = 0u, height1 = 0u, width2 = 0u, height2 = 0u;
    decodeDisplaySize(request.display1, width1, height1);
    decodeDisplaySize(request.display2, width2, height2);
    const bool valid1 = pmode.enableCrt1 && hasDisplaySetup(request.display1, displayFrame1);
    const bool valid2 = pmode.enableCrt2 && hasDisplaySetup(request.display2, displayFrame2);
    if (!valid1 && !valid2)
        return result;

    auto copySource = [&](const GSFrameReg &displayFrame,
                          const GSDisplayReadOrigin &origin,
                          uint32_t width,
                          uint32_t height,
                          bool allowPreferred,
                          bool preserveAlpha,
                          GSFrameReg &selected,
                          std::vector<uint8_t> &pixels,
                          bool &usedPreferred) -> bool
    {
        selected = displayFrame;
        pixels.clear();
        usedPreferred = false;
        if (allowPreferred && request.hasPreferredSource && request.preferredDestFbp == displayFrame.fbp &&
            (request.preferredSource.fbw != 0u || request.preferredSource.fbp != displayFrame.fbp) &&
            CopyFrameToHostRgba(request.preferredSource, width, height, pixels, preserveAlpha, true, false, 0u, 0u))
        {
            selected = request.preferredSource;
            usedPreferred = true;
        }
        if (pixels.empty() && !CopyFrameToHostRgba(displayFrame, width, height, pixels, preserveAlpha, true, true, origin.x, origin.y))
            return false;

        if (!usedPreferred && displayFrame.fbp == 0u && countNonBlackPixels(pixels, width, height) == 0u)
        {
            for (const GSFrameReg &candidate : request.contextFrames)
            {
                if (candidate.fbp == selected.fbp && candidate.fbw == selected.fbw && candidate.psm == selected.psm)
                    continue;
                std::vector<uint8_t> candidatePixels;
                if (!CopyFrameToHostRgba(candidate, width, height, candidatePixels, preserveAlpha, true, true, 0u, 0u))
                    continue;
                if (countNonBlackPixels(candidatePixels, width, height) == 0u)
                    continue;
                selected = candidate;
                pixels.swap(candidatePixels);
                break;
            }
        }
        return true;
    };

    if (valid1 && valid2)
    {
        GSFrameReg selected1{}, selected2{};
        std::vector<uint8_t> crt1, crt2;
        bool preferred1 = false, preferred2 = false;
        if (copySource(displayFrame1, origin1, width1, height1, false, true, selected1, crt1, preferred1) &&
            copySource(displayFrame2, origin2, width2, height2, false, true, selected2, crt2, preferred2))
        {
            result.width = std::max(width1, width2);
            result.height = std::max(height1, height2);
            result.pixels.assign(kHostFrameWidth * kHostFrameHeight * 4u, 0u);
            const uint8_t bgR = static_cast<uint8_t>(request.bgcolor);
            const uint8_t bgG = static_cast<uint8_t>(request.bgcolor >> 8u);
            const uint8_t bgB = static_cast<uint8_t>(request.bgcolor >> 16u);
            for (uint32_t y = 0; y < result.height; ++y)
                for (uint32_t x = 0; x < result.width; ++x)
                {
                    uint8_t *dst = result.pixels.data() + (y * kHostFrameWidth + x) * 4u;
                    dst[0] = bgR;
                    dst[1] = bgG;
                    dst[2] = bgB;
                    dst[3] = pmode.alp;
                }
            if (!pmode.slbg)
                for (uint32_t y = 0; y < height2; ++y)
                    std::memcpy(result.pixels.data() + y * kHostFrameWidth * 4u, crt2.data() + y * kHostFrameWidth * 4u, width2 * 4u);
            for (uint32_t y = 0; y < height1; ++y)
                for (uint32_t x = 0; x < width1; ++x)
                {
                    const uint8_t *src = crt1.data() + (y * kHostFrameWidth + x) * 4u;
                    uint8_t *dst = result.pixels.data() + (y * kHostFrameWidth + x) * 4u;
                    const uint32_t factor = pmode.mmod ? pmode.alp : std::min<uint32_t>(255u, static_cast<uint32_t>(src[3]) * 2u);
                    dst[0] = blendPresentationChannel(src[0], dst[0], factor);
                    dst[1] = blendPresentationChannel(src[1], dst[1], factor);
                    dst[2] = blendPresentationChannel(src[2], dst[2], factor);
                    dst[3] = pmode.amod ? dst[3] : src[3];
                }
            normalizePresentationAlpha(result.pixels, result.width, result.height);
            if (fieldMode)
                applyFieldPresentation(result.pixels, result.width, result.height, oddField);
            result.displayFbp = displayFrame1.fbp;
            result.sourceFbp = selected1.fbp;
            return result;
        }
    }

    const GSFrameReg &displayFrame = valid1 ? displayFrame1 : displayFrame2;
    const GSDisplayReadOrigin &origin = valid1 ? origin1 : origin2;
    result.width = valid1 ? width1 : width2;
    result.height = valid1 ? height1 : height2;
    GSFrameReg selected = displayFrame;
    if (!copySource(displayFrame, origin, result.width, result.height, true, false, selected, result.pixels, result.usedPreferred))
        return {};
    if (fieldMode)
        applyFieldPresentation(result.pixels, result.width, result.height, oddField);
    normalizePresentationAlpha(result.pixels, result.width, result.height);
    result.displayFbp = displayFrame.fbp;
    result.sourceFbp = selected.fbp;
    return result;
}
