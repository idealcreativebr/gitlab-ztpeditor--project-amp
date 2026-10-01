#include "runtime/ps2_spu2_reverb.h"

#include <algorithm>
#include <cstring>

namespace
{
    // Each mode's work area in PS1 8-byte units: ps2sdk's EffectSizes (16-byte units) x 2.
    constexpr uint32_t kAreaSize[Spu2Reverb::ModeCount] = {
        0x0002u, 0x04D8u, 0x03E8u, 0x0908u, 0x0DFCu, 0x15BCu, 0x1ED8u, 0x3008u, 0x3008u, 0x0780u,
    };

    // The standard SPU2 reverb presets, 32 registers per mode: the values of ps2sdk's open-source
    // libsd (freesd, iop/sound/libsd/src/effect.c, EffectParams - (c) 2004 TyRaNiD and Lukasz Bruun,
    // AFL-2.0), which are also the ones the game's libsd uses.
    // Order: dAPF1 dAPF2 vIIR vCOMB1 vCOMB2 vCOMB3 vCOMB4 vWALL vAPF1 vAPF2 mLSAME mRSAME
    // mLCOMB1 mRCOMB1 mLCOMB2 mRCOMB2 dLSAME dRSAME mLDIFF mRDIFF mLCOMB3 mRCOMB3 mLCOMB4 mRCOMB4
    // dLDIFF dRDIFF mLAPF1 mRAPF1 mLAPF2 mRAPF2 vLIN vRIN.
    constexpr uint16_t kPresets[Spu2Reverb::ModeCount][32] = {
        {0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0001, 0x0001, 0x0000, 0x0000, 0x0000, 0x0000,
         0x0000, 0x0000, 0x0001, 0x0001, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000},
        {0x007D, 0x005B, 0x6D80, 0x54B8, 0xBED0, 0x0000, 0x0000, 0xBA80, 0x5800, 0x5300, 0x04D6, 0x0333, 0x03F0, 0x0227, 0x0374, 0x01EF,
         0x0336, 0x01B7, 0x0335, 0x01B6, 0x0334, 0x01B5, 0x0334, 0x01B5, 0x0334, 0x01B5, 0x01B4, 0x0136, 0x00B8, 0x005C, 0x8000, 0x8000},
        {0x0033, 0x0025, 0x70F0, 0x4FA8, 0xBCE0, 0x4410, 0xC0F0, 0x9C00, 0x5280, 0x4EC0, 0x03E4, 0x031B, 0x03A4, 0x02AF, 0x0372, 0x0266,
         0x031C, 0x025D, 0x025C, 0x018E, 0x022F, 0x0135, 0x01D2, 0x00B7, 0x018F, 0x00B5, 0x00B4, 0x0080, 0x004C, 0x0026, 0x8000, 0x8000},
        {0x00B1, 0x007F, 0x70F0, 0x4FA8, 0xBCE0, 0x4510, 0xBEF0, 0xB4C0, 0x5280, 0x4EC0, 0x0904, 0x076B, 0x0824, 0x065F, 0x07A2, 0x0616,
         0x076C, 0x05ED, 0x05EC, 0x042E, 0x050F, 0x0305, 0x0462, 0x02B7, 0x042F, 0x0265, 0x0264, 0x01B2, 0x0100, 0x0080, 0x8000, 0x8000},
        {0x00E3, 0x00A9, 0x6F60, 0x4FA8, 0xBCE0, 0x4510, 0xBEF0, 0xA680, 0x5680, 0x52C0, 0x0DFB, 0x0B58, 0x0D09, 0x0A3C, 0x0BD9, 0x0973,
         0x0B59, 0x08DA, 0x08D9, 0x05E9, 0x07EC, 0x04B0, 0x06EF, 0x03D2, 0x05EA, 0x031D, 0x031C, 0x0238, 0x0154, 0x00AA, 0x8000, 0x8000},
        {0x01A5, 0x0139, 0x6000, 0x5000, 0x4C00, 0xB800, 0xBC00, 0xC000, 0x6000, 0x5C00, 0x15BA, 0x11BB, 0x14C2, 0x10BD, 0x11BC, 0x0DC1,
         0x11C0, 0x0DC3, 0x0DC0, 0x09C1, 0x0BC4, 0x07C1, 0x0A00, 0x06CD, 0x09C2, 0x05C1, 0x05C0, 0x041A, 0x0274, 0x013A, 0x8000, 0x8000},
        {0x033D, 0x0231, 0x7E00, 0x5000, 0xB400, 0xB000, 0x4C00, 0xB000, 0x6000, 0x5400, 0x1ED6, 0x1A31, 0x1D14, 0x183B, 0x1BC2, 0x16B2,
         0x1A32, 0x15EF, 0x15EE, 0x1055, 0x1334, 0x0F2D, 0x11F6, 0x0C5D, 0x1056, 0x0AE1, 0x0AE0, 0x07A2, 0x0464, 0x0232, 0x8000, 0x8000},
        {0x0003, 0x0003, 0x7FFF, 0x7FFF, 0x0000, 0x0000, 0x0000, 0x8100, 0x0000, 0x0000, 0x1FFD, 0x0FFD, 0x1009, 0x0009, 0x0000, 0x0000,
         0x1009, 0x0009, 0x1FFF, 0x1FFF, 0x1FFE, 0x1FFE, 0x1FFE, 0x1FFE, 0x1FFE, 0x1FFE, 0x1008, 0x1004, 0x0008, 0x0004, 0x8000, 0x8000},
        {0x0003, 0x0003, 0x7FFF, 0x7FFF, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x1FFD, 0x0FFD, 0x1009, 0x0009, 0x0000, 0x0000,
         0x1009, 0x0009, 0x1FFF, 0x1FFF, 0x1FFE, 0x1FFE, 0x1FFE, 0x1FFE, 0x1FFE, 0x1FFE, 0x1008, 0x1004, 0x0008, 0x0004, 0x8000, 0x8000},
        {0x0017, 0x0013, 0x70F0, 0x4FA8, 0xBCE0, 0x4510, 0xBEF0, 0x8500, 0x5F80, 0x54C0, 0x0371, 0x02AF, 0x02E5, 0x01DF, 0x02B0, 0x01D7,
         0x0358, 0x026A, 0x01D6, 0x011E, 0x012D, 0x00B1, 0x011F, 0x0059, 0x01A0, 0x00E3, 0x0058, 0x0040, 0x0028, 0x0014, 0x8000, 0x8000},
    };

    // The SPU2's 39-tap half-band filter (PCSX2 ReverbResample.cpp). Down: as is, >> 15. Up: each
    // tap doubled (zero-stuffed input) and clamped to 16 bits - the centre 32768 becomes 32767.
    constexpr int32_t kTaps = 39;
    constexpr int32_t kFilter[kTaps] = {
        -1, 0, 2, 0, -10, 0, 35, 0, -103, 0, 266, 0, -616, 0, 1332, 0, -2960, 0, 10246, 16384,
        10246, 0, -2960, 0, 1332, 0, -616, 0, 266, 0, -103, 0, 35, 0, -10, 0, 2, 0, -1,
    };
    constexpr int32_t upTap(int32_t i)
    {
        return kFilter[i] * 2 > 32767 ? 32767 : kFilter[i] * 2;
    }

    int32_t clamp16(int32_t value)
    {
        return std::clamp<int32_t>(value, -32768, 32767);
    }

    int32_t mul(int32_t a, int32_t b)
    {
        return (a * b) >> 15;
    }
}

Spu2Reverb::Spu2Reverb() : m_ring(kMaxRingWords, 0)
{
    m_regs = registersFor(Attr{});
}

uint32_t Spu2Reverb::areaSize(uint8_t mode)
{
    return mode < ModeCount ? kAreaSize[mode] : 0u;
}

const uint16_t *Spu2Reverb::preset(uint8_t mode)
{
    return mode < ModeCount ? kPresets[mode] : nullptr;
}

Spu2Reverb::Registers Spu2Reverb::registersFor(const Attr &attr)
{
    const uint8_t mode = attr.mode < ModeCount ? attr.mode : Off;
    uint16_t v[32];
    std::memcpy(v, kPresets[mode], sizeof(v));
    if (mode == Echo || mode == Delay)
    {
        // sub_C2C, in its own 16-bit arithmetic: D = delay + 1.
        const uint16_t d = static_cast<uint16_t>(attr.delay + 1u);
        const uint16_t d32 = static_cast<uint16_t>(d << 5);
        v[10] = static_cast<uint16_t>((d << 6) - v[0]); // mLSAME = 64D - dAPF1
        v[11] = static_cast<uint16_t>(d32 - v[1]);      // mRSAME = 32D - dAPF2
        v[16] = static_cast<uint16_t>(v[17] + d32);     // dLSAME = dRSAME + 32D
        v[12] = static_cast<uint16_t>(v[13] + d32);     // mLCOMB1 = mRCOMB1 + 32D
        v[26] = static_cast<uint16_t>(v[28] + d32);     // mLAPF1 = mLAPF2 + 32D
        v[27] = static_cast<uint16_t>(v[29] + d32);     // mRAPF1 = mRAPF2 + 32D
        v[7] = static_cast<uint16_t>(258u * attr.feedback); // vWALL
    }
    auto address = [&](int index) { return 4 * static_cast<int32_t>(v[index]); }; // sub_110
    auto volume = [&](int index) { return static_cast<int16_t>(v[index]); };
    Registers r;
    r.apf1Size = address(0);
    r.apf2Size = address(1);
    r.iirVol = volume(2);
    r.comb1Vol = volume(3);
    r.comb2Vol = volume(4);
    r.comb3Vol = volume(5);
    r.comb4Vol = volume(6);
    r.wallVol = volume(7);
    r.apf1Vol = volume(8);
    r.apf2Vol = volume(9);
    r.sameLDst = address(10);
    r.sameRDst = address(11);
    r.comb1L = address(12);
    r.comb1R = address(13);
    r.comb2L = address(14);
    r.comb2R = address(15);
    r.sameLSrc = address(16);
    r.sameRSrc = address(17);
    r.diffLDst = address(18);
    r.diffRDst = address(19);
    r.comb3L = address(20);
    r.comb3R = address(21);
    r.comb4L = address(22);
    r.comb4R = address(23);
    r.diffLSrc = address(24);
    r.diffRSrc = address(25);
    r.apf1LDst = address(26);
    r.apf1RDst = address(27);
    r.apf2LDst = address(28);
    r.apf2RDst = address(29);
    r.inCoefL = volume(30);
    r.inCoefR = volume(31);
    r.ringWords = 4u * kAreaSize[mode]; // ESA = EEA - (8 * size - 1) bytes
    return r;
}

void Spu2Reverb::setAttr(const Attr &attr)
{
    m_mode = attr.mode < ModeCount ? attr.mode : Off;
    m_regs = registersFor(attr);
    m_evolLeft = attr.depthLeft;
    m_evolRight = attr.depthRight;
    if (m_x >= m_regs.ringWords)
        m_x = 0;
    if (attr.clear)
    {
        std::fill(m_ring.begin(), m_ring.begin() + m_regs.ringWords, int16_t{0});
        std::memset(m_down, 0, sizeof(m_down));
        std::memset(m_up, 0, sizeof(m_up));
    }
}

void Spu2Reverb::setVolume(int16_t left, int16_t right)
{
    m_evolLeft = left;
    m_evolRight = right;
}

int16_t &Spu2Reverb::at(int32_t offset)
{
    const int32_t size = static_cast<int32_t>(m_regs.ringWords);
    int32_t index = (static_cast<int32_t>(m_x) + offset) % size;
    if (index < 0)
        index += size;
    return m_ring[static_cast<size_t>(index)];
}

int32_t Spu2Reverb::downsample(bool right) const
{
    // The 39 inputs BEFORE the one just written, oldest first - PCSX2's window (pos - 39 .. pos - 1).
    const int32_t first = static_cast<int32_t>((m_bufPos + 64u - kTaps) & 63u);
    const int32_t *history = m_down[right ? 1 : 0] + first;
    int32_t sum = 0;
    for (int32_t i = 0; i < kTaps; i += 2) // the odd taps are zero, bar the centre
        sum += history[i] * kFilter[i];
    sum += history[19] * kFilter[19];
    return clamp16(sum >> 15);
}

void Spu2Reverb::process(int32_t inLeft, int32_t inRight, int32_t &outLeft, int32_t &outRight)
{
    if (m_mode == Off)
    {
        outLeft = 0;
        outRight = 0;
        return;
    }
    m_down[0][m_bufPos] = m_down[0][m_bufPos | 64u] = clamp16(inLeft);
    m_down[1][m_bufPos] = m_down[1][m_bufPos | 64u] = clamp16(inRight);

    const bool right = (m_cycle & 1u) != 0u;
    const Registers &r = m_regs;
    const int32_t in = mul(right ? r.inCoefR : r.inCoefL, downsample(right));

    int16_t &sameSrc = at(right ? r.sameRSrc : r.sameLSrc);
    int16_t &sameDst = at(right ? r.sameRDst : r.sameLDst);
    const int32_t samePrv = at((right ? r.sameRDst : r.sameLDst) - 1);
    int16_t &diffSrc = at(right ? r.diffLSrc : r.diffRSrc); // the cross reflection reads the other side
    int16_t &diffDst = at(right ? r.diffRDst : r.diffLDst);
    const int32_t diffPrv = at((right ? r.diffRDst : r.diffLDst) - 1);
    const int32_t comb1 = at(right ? r.comb1R : r.comb1L);
    const int32_t comb2 = at(right ? r.comb2R : r.comb2L);
    const int32_t comb3 = at(right ? r.comb3R : r.comb3L);
    const int32_t comb4 = at(right ? r.comb4R : r.comb4L);
    const int32_t apf1Src = at((right ? r.apf1RDst : r.apf1LDst) - r.apf1Size);
    int16_t &apf1Dst = at(right ? r.apf1RDst : r.apf1LDst);
    const int32_t apf2Src = at((right ? r.apf2RDst : r.apf2LDst) - r.apf2Size);
    int16_t &apf2Dst = at(right ? r.apf2RDst : r.apf2LDst);

    const int32_t same = mul(r.iirVol, in + mul(r.wallVol, sameSrc) - samePrv) + samePrv;
    const int32_t diff = mul(r.iirVol, in + mul(r.wallVol, diffSrc) - diffPrv) + diffPrv;
    int32_t out = mul(r.comb1Vol, comb1) + mul(r.comb2Vol, comb2) + mul(r.comb3Vol, comb3) + mul(r.comb4Vol, comb4);
    const int32_t apf1 = out - mul(r.apf1Vol, apf1Src);
    out = apf1Src + mul(r.apf1Vol, apf1);
    const int32_t apf2 = out - mul(r.apf2Vol, apf2Src);
    out = apf2Src + mul(r.apf2Vol, apf2);

    sameDst = static_cast<int16_t>(clamp16(same));
    diffDst = static_cast<int16_t>(clamp16(diff));
    apf1Dst = static_cast<int16_t>(clamp16(apf1));
    apf2Dst = static_cast<int16_t>(clamp16(apf2));
    out = clamp16(out);

    const uint32_t side = right ? 1u : 0u;
    m_up[side][m_bufPos] = m_up[side][m_bufPos | 64u] = out;
    m_up[side ^ 1u][m_bufPos] = m_up[side ^ 1u][m_bufPos | 64u] = 0;

    // Up: over the same pos - 39 .. pos - 1 window (the value just stored is heard from the next frame).
    const int32_t first = static_cast<int32_t>((m_bufPos + 64u - kTaps) & 63u);
    int32_t left = 0, rightSum = 0;
    for (int32_t i = 0; i < kTaps; ++i)
    {
        if (kFilter[i] == 0)
            continue;
        left += m_up[0][first + i] * upTap(i);
        rightSum += m_up[1][first + i] * upTap(i);
    }
    outLeft = mul(clamp16(left >> 15), m_evolLeft);
    outRight = mul(clamp16(rightSum >> 15), m_evolRight);

    m_bufPos = (m_bufPos + 1u) & 63u;
    if (right && ++m_x >= r.ringWords)
        m_x = 0;
    ++m_cycle;
}
