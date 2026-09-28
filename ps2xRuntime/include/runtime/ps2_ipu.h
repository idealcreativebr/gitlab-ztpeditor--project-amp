#pragma once

#include <cstdint>
#include <functional>
#include <vector>

// The IPU (image processing unit): MPEG-2 intra macroblock decoding with colour conversion, fed by
// DMA channel 4 (IPU_TO) or the IN_FIFO and emptied by DMA channel 3 (IPU_FROM). See ps2_ipu.cpp.
//
// Commands run to completion when IPU_CMD is written, so the unit is never busy. Like the DMAC,
// an active IPU_TO channel keeps the input FIFO topped up to 8 qwords (on start and after every
// command), and MADR/QWC, the FIFO counts in IPU_BP and the bit pointer always agree - libipu's
// sceIpuStopDMA/RestartDMA save MADR right after starting a chain and rewind it by those counts to
// multiplex several streams through one IPU.
class Ps2Ipu
{
public:
    // How the IPU reaches the rest of the machine; PS2Memory provides it.
    struct Bus
    {
        std::function<uint32_t(uint32_t)> readDmaReg;          // DMAC channel registers
        std::function<void(uint32_t, uint32_t)> writeDmaReg;
        std::function<bool(uint32_t, void *)> readQword;       // guest RAM or scratchpad
        std::function<bool(uint32_t, const void *)> writeQword;
        std::function<void(uint32_t)> completeChannel;         // D_STAT bit + DMAC cause
    };

    explicit Ps2Ipu(Bus bus);

    void writeRegister(uint32_t address, uint32_t value); // 0x10002000..0x1000203C
    uint32_t readRegister(uint32_t address);
    void writeInFifo(const uint8_t qword[16]);            // 0x10007010
    bool readOutFifo(uint8_t qword[16]);                  // 0x10007000

    // CHCR writes of the two IPU channels (start or stop).
    void fromChannelControl(uint32_t chcr); // channel 3, IPU -> memory
    void toChannelControl(uint32_t chcr);   // channel 4, memory -> IPU

    struct Stats
    {
        uint64_t idecPictures = 0;
        uint64_t macroblocks = 0;
        uint64_t underruns = 0;
        uint64_t errors = 0;
    };
    const Stats &stats() const { return m_stats; }

    // IDEC's colour conversion of one macroblock (16x16 Y, 8x8 Cb and Cr) to RGBA32 (1024 bytes
    // out) or RGBA16 (512 bytes), with the TH0/TH1 alpha rule. The SSE2 version is what IDEC runs;
    // the scalar one is the reference it is tested against, bit for bit.
    static void convertMacroblock(const uint8_t y[256], const uint8_t cb[64], const uint8_t cr[64],
                                  uint32_t th0, uint32_t th1, bool rgb16, uint8_t *out);
    static void convertMacroblockScalar(const uint8_t y[256], const uint8_t cb[64], const uint8_t cr[64],
                                        uint32_t th0, uint32_t th1, bool rgb16, uint8_t *out);

private:
    // --- input bitstream ---
    bool pullQword();                 // one qword from IPU_TO into the input buffer
    void topUpFifo();                 // what the DMAC does while the channel runs
    bool ensureBits(uint32_t count);
    uint32_t peekBits(uint32_t count); // count <= 32
    uint32_t getBits(uint32_t count);
    void skipBits(uint32_t count);
    void dropConsumed();
    uint32_t queuedQwords() const { return static_cast<uint32_t>(m_in.size() / 16u); }

    // --- commands ---
    void execute(uint32_t command);
    void idec(uint32_t command);
    bool decodeIntraBlock(int component, int16_t out[64]);
    const struct IpuVlcEntry *decodeVlc(const struct IpuVlcTable &table); // nullptr: no such code
    void emitMacroblock(const uint8_t y[256], const uint8_t cb[64], const uint8_t cr[64], bool rgb16);

    // --- output ---
    void pushOutput(const uint8_t *bytes, size_t count);
    void drainOutput();
    void reset();

    Bus m_bus;

    std::vector<uint8_t> m_in; // whole qwords, the first partly consumed
    uint32_t m_bit = 0;        // bit position in m_in (always < 128 after dropConsumed)
    std::vector<uint8_t> m_out; // decoded bytes not yet taken by IPU_FROM
    size_t m_outRead = 0;

    uint32_t m_ctrl = 0;     // IDP/AS/IVF/QST/MP1/PCT as written; ECD/SCD as set
    uint32_t m_cmdData = 0;  // IPU_CMD read value (FDEC result)
    uint8_t m_iq[64] = {};   // intra quantiser matrix, scan order
    uint8_t m_niq[64] = {};  // non-intra (unused by IDEC)
    uint16_t m_vqclut[16] = {};
    uint32_t m_th0 = 0;
    uint32_t m_th1 = 0;

    bool m_toActive = false;
    bool m_toChainEnded = false;
    bool m_fromActive = false;

    // IDEC state
    int m_dcPred[3] = {};
    int m_qscale = 0;
    bool m_error = false;

    Stats m_stats;
};
