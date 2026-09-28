#ifndef PS2_AUDIO_VAG_H
#define PS2_AUDIO_VAG_H

#include <cstdint>
#include <vector>

// SPU2 ADPCM. Two entry points over the same block decoder:
//   decode()       - a whole .VAG file, header and all.
//   decodeBlocks() - a run of bare 16-byte blocks at an arbitrary offset, which is how the
//                    Harmonix banks store samples (one blob per bank, offsets in the SAMP chunk).
namespace ps2_vag
{
    struct BlockResult
    {
        uint32_t loopStart = 0;  // frame index of the block flagged 0x04, else 0
        uint32_t loopStartByte = 0; // byte offset (into `data`) of that block, else `offset`
        bool looped = false;     // the terminating block asked to repeat (flag 0x02)
        bool terminated = false; // a block flagged 0x01 was reached, rather than running out of data
        uint32_t blocks = 0;
        // The predictor history after the last decoded sample (s1 newest). The hardware's decoder
        // carries it across a loop jump, so a loop's second pass starts from the END's history,
        // not from whatever preceded the loop-start block the first time (session 21).
        int16_t s1 = 0;
        int16_t s2 = 0;
    };

    // Decodes from `data + offset` until a block sets the end flag, `maxBlocks` are consumed, or
    // the buffer runs out. Appends 28 frames per block to outPcm. `stopAtEnd` false runs the
    // whole span regardless of end flags, which is what a .VAG file wants - there the header's
    // size is authoritative and the predictor state must carry across an interior end block.
    // `s1`/`s2` seed the predictor (0 at a key-on). Arithmetic is the SPU2's: the filter term is
    // (k1*s1 + k2*s2 + 32) >> 6 (an arithmetic shift, not a division), clamped to 16 bits.
    BlockResult decodeBlocks(const uint8_t *data, uint32_t sizeBytes, uint32_t offset,
                             uint32_t maxBlocks, std::vector<int16_t> &outPcm,
                             bool stopAtEnd = true, int16_t s1 = 0, int16_t s2 = 0);

    bool decode(const uint8_t *data, uint32_t sizeBytes,
                std::vector<int16_t> &outPcm, uint32_t &outSampleRate);
}

#endif
