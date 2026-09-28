#ifndef PS2_SPU2_REVERB_H
#define PS2_SPU2_REVERB_H

// One SPU2 core's effect unit (reverb / echo / delay), session 20.
//
// The hardware runs the PS1 SPU's reverb network - same-side and cross reflections, four combs, two
// all-pass stages - on a ring buffer in sound RAM between ESA and EEA, at half the output rate: at
// 48 kHz it alternates left and right each sample, behind a 39-tap half-band FIR on the way in and
// the same filter (x2) on the way out. The formula and filters are PCSX2's / no$psx's.
//
// What the registers hold is libsd's business (sceSdSetEffectAttr, LIBSD.IRX sub_C2C): a preset
// per mode (the PS1 libspu table, copied verbatim - byte_4A60 in the disc's LIBSD.IRX), address
// registers written as 4 x the preset value (sub_110: PS1 8-byte units -> SPU2 16-bit words), a work
// area of 8 x areaSize[mode] bytes ending at EEA, and for ECHO/DELAY the delay and feedback
// rewritten into the preset. setAttr() does exactly that; the ring is private (nothing else in
// Amplitude's sound RAM could alias it), sized to the mode.

#include <cstdint>
#include <vector>

class Spu2Reverb
{
public:
    enum Mode : uint8_t
    {
        Off = 0, Room, StudioA, StudioB, StudioC, Hall, Space, Echo, Delay, Pipe, ModeCount
    };

    // sceSdEffectAttr as the IOP passes it.
    struct Attr
    {
        uint8_t mode = Off;
        int16_t depthLeft = 0;  // EVOL
        int16_t depthRight = 0;
        uint32_t delay = 0;     // ECHO / DELAY only, 0..127
        uint32_t feedback = 0;  // ECHO / DELAY only, 0..127
        bool clear = false;     // SD_EFFECT_MODE_CLEAR: zero the work area
    };

    // The effect registers, in the SPU2's units: addresses in 16-bit words relative to the ring
    // position, volumes as signed 1.15.
    struct Registers
    {
        int32_t apf1Size = 0, apf2Size = 0;
        int32_t sameLDst = 0, sameRDst = 0, comb1L = 0, comb1R = 0, comb2L = 0, comb2R = 0;
        int32_t sameLSrc = 0, sameRSrc = 0, diffLDst = 0, diffRDst = 0, comb3L = 0, comb3R = 0;
        int32_t comb4L = 0, comb4R = 0, diffLSrc = 0, diffRSrc = 0, apf1LDst = 0, apf1RDst = 0;
        int32_t apf2LDst = 0, apf2RDst = 0;
        int16_t iirVol = 0, comb1Vol = 0, comb2Vol = 0, comb3Vol = 0, comb4Vol = 0, wallVol = 0;
        int16_t apf1Vol = 0, apf2Vol = 0, inCoefL = 0, inCoefR = 0;
        uint32_t ringWords = 0; // EEA - ESA + 1, in words
    };

    Spu2Reverb();

    // sceSdSetEffectAttr: registers, work area, EVOL.
    void setAttr(const Attr &attr);
    // sceSdSetParam(SD_P_EVOLL / SD_P_EVOLR): the output (return) volume alone.
    void setVolume(int16_t left, int16_t right);

    // One output frame. `inLeft/inRight` is the core's effect input (the wet sum, int16 scale);
    // returns the effect's output after EVOL. Cheap when the mode is Off (returns silence).
    void process(int32_t inLeft, int32_t inRight, int32_t &outLeft, int32_t &outRight);

    uint8_t mode() const { return m_mode; }
    const Registers &registers() const { return m_regs; }
    int16_t volumeLeft() const { return m_evolLeft; }
    int16_t volumeRight() const { return m_evolRight; }

    // The libsd tables, for tests: the work area in PS1 8-byte units, and a mode's preset as the
    // 32 register values libsd holds (dAPF1, dAPF2, vIIR, vCOMB1..4, vWALL, vAPF1, vAPF2, mLSAME,
    // mRSAME, mLCOMB1, mRCOMB1, mLCOMB2, mRCOMB2, dLSAME, dRSAME, mLDIFF, mRDIFF, mLCOMB3, mRCOMB3,
    // mLCOMB4, mRCOMB4, dLDIFF, dRDIFF, mLAPF1, mRAPF1, mLAPF2, mRAPF2, vLIN, vRIN).
    static uint32_t areaSize(uint8_t mode);
    static const uint16_t *preset(uint8_t mode);
    // The registers setAttr would load for `attr` (the preset, ECHO/DELAY-adjusted, x4).
    static Registers registersFor(const Attr &attr);

    static constexpr uint32_t kMaxRingWords = 4u * 0x3008u; // ECHO / DELAY, the largest area

private:
    int32_t downsample(bool right) const;
    int16_t &at(int32_t offset);

    Registers m_regs;
    uint8_t m_mode = Off;
    int16_t m_evolLeft = 0;
    int16_t m_evolRight = 0;
    std::vector<int16_t> m_ring; // kMaxRingWords, allocated once
    uint32_t m_x = 0;            // ring position (advances once per left/right pair)
    uint32_t m_cycle = 0;        // output frames; bit 0 = which side this frame computes
    uint32_t m_bufPos = 0;       // FIR history position, 0..63
    int32_t m_down[2][128] = {}; // input history, duplicated at +64 so a tap window never wraps
    int32_t m_up[2][128] = {};   // output history (the other side's slot zero-stuffed)
};

#endif
