#include "runtime/ps2_audio_vag.h"
#include "runtime/ps2_memory.h"
#include <algorithm>
#include <cstdint>
#include <cstring>

namespace
{
    inline int16_t clamp16(int32_t v)
    {
        if (v < -32768)
            return -32768;
        if (v > 32767)
            return 32767;
        return static_cast<int16_t>(v);
    }

    inline int8_t signExtend4(uint8_t nibble)
    {
        uint8_t s = nibble & 0x0F;
        return static_cast<int8_t>((s & 8) ? static_cast<int8_t>(s | 0xF0) : static_cast<int8_t>(s));
    }

    // Block flags, shared by .VAG files and bare SPU2 sample data.
    constexpr uint8_t kFlagEnd = 0x01;
    constexpr uint8_t kFlagRepeat = 0x02;
    constexpr uint8_t kFlagLoopStart = 0x04;
}

namespace ps2_vag
{
    BlockResult decodeBlocks(const uint8_t *data, uint32_t sizeBytes, uint32_t offset,
                             uint32_t maxBlocks, std::vector<int16_t> &outPcm, bool stopAtEnd,
                             int16_t s1, int16_t s2)
    {
        BlockResult result;
        result.loopStartByte = offset;
        result.s1 = s1;
        result.s2 = s2;
        if (data == nullptr || offset >= sizeBytes)
            return result;

        // The SPU2's predictor pairs (PCSX2 tbl_XA_Factor; no$psx). Filters 5-7 are not defined;
        // like PCSX2 they predict nothing.
        static constexpr int32_t kK1[5] = {0, 60, 115, 98, 122};
        static constexpr int32_t kK2[5] = {0, 0, -52, -55, -60};

        const uint8_t *block = data + offset;
        const uint8_t *end = data + sizeBytes;

        while (result.blocks < maxBlocks && block + 16 <= end)
        {
            uint8_t shift = block[0] & 0x0F;
            if (shift > 12)
                shift = 9;
            uint8_t filter = (block[0] >> 4) & 0x07;
            if (filter > 4)
                filter = 0;
            const uint8_t flags = block[1];
            if (flags & kFlagLoopStart)
            {
                result.loopStart = static_cast<uint32_t>(outPcm.size());
                result.loopStartByte = static_cast<uint32_t>(block - data);
            }

            for (int sampleIdx = 0; sampleIdx < 28; ++sampleIdx)
            {
                const uint8_t byte = block[2 + sampleIdx / 2];
                const uint8_t nibble = (sampleIdx & 1) ? (byte >> 4) : (byte & 0x0F);
                const int8_t rawSample = signExtend4(nibble);
                const int32_t shiftedSample = rawSample * (1 << (12 - shift));
                // Session 21: `>> 6` as the hardware does - the old `/ 64` rounded negative sums
                // toward zero, a 1-LSB error the IIR filters then carried along.
                const int32_t filteredSample =
                    shiftedSample + ((kK1[filter] * static_cast<int32_t>(s1) + kK2[filter] * static_cast<int32_t>(s2) + 32) >> 6);

                const int16_t clamped = clamp16(filteredSample);
                s2 = s1;
                s1 = clamped;
                outPcm.push_back(clamped);
            }

            ++result.blocks;
            block += 16;
            if (flags & kFlagEnd)
            {
                result.terminated = true;
                result.looped = (flags & kFlagRepeat) != 0;
                if (stopAtEnd)
                    break;
            }
        }
        result.s1 = s1;
        result.s2 = s2;
        return result;
    }

    bool decode(const uint8_t *data, uint32_t sizeBytes,
                std::vector<int16_t> &outPcm, uint32_t &outSampleRate)
    {
        if (!data || sizeBytes < 48)
            return false;

        const uint32_t magic = (static_cast<uint32_t>(data[0]) << 24) |
                               (static_cast<uint32_t>(data[1]) << 16) |
                               (static_cast<uint32_t>(data[2]) << 8) |
                               static_cast<uint32_t>(data[3]);
        if (magic != 0x56414770u)
        {
            const uint32_t magicLE = (static_cast<uint32_t>(data[3]) << 24) |
                                     (static_cast<uint32_t>(data[2]) << 16) |
                                     (static_cast<uint32_t>(data[1]) << 8) |
                                     static_cast<uint32_t>(data[0]);
            if (magicLE != 0x56414770u)
                return false;
        }

        uint32_t dataSize = (static_cast<uint32_t>(data[0x0c]) << 24) |
                            (static_cast<uint32_t>(data[0x0d]) << 16) |
                            (static_cast<uint32_t>(data[0x0e]) << 8) |
                            static_cast<uint32_t>(data[0x0f]);
        outSampleRate = (static_cast<uint32_t>(data[0x10]) << 24) |
                        (static_cast<uint32_t>(data[0x11]) << 16) |
                        (static_cast<uint32_t>(data[0x12]) << 8) |
                        static_cast<uint32_t>(data[0x13]);
        if (outSampleRate == 0)
            outSampleRate = 44100;

        const uint32_t numBlocks = (dataSize + 15) / 16;
        outPcm.clear();
        outPcm.reserve(static_cast<size_t>(numBlocks) * 28u);
        // The .VAG path deliberately runs past end flags: the header's dataSize is authoritative
        // there, and the predictor state has to carry across an interior end block.
        (void)decodeBlocks(data, sizeBytes, 48u, numBlocks, outPcm, false);
        return true;
    }
}
