// Based on Blackline Interactive implementation
#include "runtime/ps2_memory.h"
#include "runtime/ps2_gfx_census.h" // TEMP diag
#include <cstdio>
#include <cstring>
#include <atomic>
#include <cstdlib>

enum VIFCmd : uint8_t
{
    VIF_NOP = 0x00,
    VIF_STCYCL = 0x01,
    VIF_OFFSET = 0x02,
    VIF_BASE = 0x03,
    VIF_ITOP = 0x04,
    VIF_STMOD = 0x05,
    VIF_MSKPATH3 = 0x06,
    VIF_MARK = 0x07,
    VIF_FLUSHE = 0x10,
    VIF_FLUSH = 0x11,
    VIF_FLUSHA = 0x13,
    VIF_MSCAL = 0x14,
    VIF_MSCALF = 0x15,
    VIF_MSCNT = 0x17,
    VIF_STMASK = 0x20,
    VIF_STROW = 0x30,
    VIF_STCOL = 0x31,
    VIF_MPG = 0x4A,
    VIF_DIRECT = 0x50,
    VIF_DIRECTHL = 0x51,
};

namespace
{
    constexpr uint8_t kGifFmtImage = 2u;

    // The diagnostic probes inside the UNPACK loop used to read their environment through
    // function-local statics - a guard check per VECTOR, ~12.5M vectors per 2 s in gameplay (the
    // #51/#90 trap). Read once here instead, and skip the probe blocks entirely when both are off.
    const unsigned long long g_vifMatchRaw = []() -> unsigned long long
    {
        const char *value = std::getenv("PS2X_VIF1_MATCH");
        return (value && *value) ? std::strtoull(value, nullptr, 16) : 0ull;
    }();
    const bool g_vifWild = []()
    {
        const char *value = std::getenv("PS2X_VIF1_WILD");
        return value != nullptr && *value != 0 && *value != '0';
    }();
    const unsigned long long g_vifWildTick = []() -> unsigned long long
    {
        const char *value = std::getenv("PS2X_VIF1_WILD");
        return value ? std::strtoull(value, nullptr, 10) : 0ull;
    }();
    const bool g_vifProbes = g_vifMatchRaw != 0ull || g_vifWild;

    bool vifEnvFlag(const char *name, bool fallback)
    {
        const char *value = std::getenv(name);
        if (value == nullptr || *value == 0)
            return fallback;
        return *value != '0';
    }
    // PS2X_VIF1_FAST=0 forces every UNPACK through the general per-field loop.
    const bool g_vifFast = vifEnvFlag("PS2X_VIF1_FAST", true);
    // PS2X_VIF1_VERIFY=1: every fast-path UNPACK is also run through the general loop, over a copy
    // of VU1 data memory, and the two 16 KB images compared. PS2X_VIF1_VERIFY_POISON=1 flips one
    // bit of the fast path's output - the positive control (4 #123).
    const bool g_vifVerify = vifEnvFlag("PS2X_VIF1_VERIFY", false);
    const bool g_vifVerifyPoison = vifEnvFlag("PS2X_VIF1_VERIFY_POISON", false);
    uint64_t g_vifVerifyChecked = 0;
    uint64_t g_vifVerifyMismatched = 0;

    inline uint32_t unpackExtend16(uint16_t raw, bool zeroExtend)
    {
        return zeroExtend ? static_cast<uint32_t>(raw)
                          : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(raw)));
    }

    inline uint32_t unpackExtend8(uint8_t raw, bool zeroExtend)
    {
        return zeroExtend ? static_cast<uint32_t>(raw)
                          : static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(raw)));
    }

    // UNPACK with no mask, MODE 0 and CL >= WL - every write consumes one source vector and
    // nothing but the decoded data is written. That is the case Amplitude sends ~12.5M vectors
    // a second through in gameplay, and in it the general loop's per-vector modulo, mask-field
    // walk and row/column logic all reduce to "decode and store". Same decode, same destination
    // sequence, same lanes preserved (V2/V3 keep the old W, V1 broadcasts), so the output is the
    // general loop's by construction - and PS2X_VIF1_VERIFY compares them anyway.
    template <int Components, int Bits>
    void unpackFastLoop(uint8_t *vuData, const uint8_t *src, bool zeroExtend,
                        uint32_t vuAddr, uint32_t count, uint32_t cl, uint32_t wl)
    {
        constexpr uint32_t kBytesPerVector = (Bits == 5) ? 2u : static_cast<uint32_t>(Components * Bits / 8);
        for (uint32_t i = 0; i < count; ++i)
        {
            const uint32_t destVec = (cl == wl) ? ((vuAddr + i) & 0x3FFu)
                                                : ((vuAddr + (i / wl) * cl + (i % wl)) & 0x3FFu);
            uint8_t *dst = vuData + destVec * 16u;
            const uint8_t *s = src + i * kBytesPerVector;
            uint32_t lanes[4];
            if constexpr (Bits == 5)
            {
                uint16_t packed;
                std::memcpy(&packed, s, sizeof(packed));
                lanes[0] = packed & 0x1Fu;
                lanes[1] = (packed >> 5) & 0x1Fu;
                lanes[2] = (packed >> 10) & 0x1Fu;
                lanes[3] = (packed >> 15) & 0x01u;
            }
            else
            {
                if constexpr (Components > 1 && Components < 4)
                    std::memcpy(lanes, dst, sizeof(lanes));
                if constexpr (Components == 1)
                {
                    uint32_t v;
                    if constexpr (Bits == 32)
                        std::memcpy(&v, s, 4);
                    else if constexpr (Bits == 16)
                    {
                        uint16_t raw;
                        std::memcpy(&raw, s, 2);
                        v = unpackExtend16(raw, zeroExtend);
                    }
                    else
                        v = unpackExtend8(s[0], zeroExtend);
                    lanes[0] = lanes[1] = lanes[2] = lanes[3] = v;
                }
                else
                {
                    for (int c = 0; c < Components; ++c)
                    {
                        if constexpr (Bits == 32)
                            std::memcpy(&lanes[c], s + c * 4, 4);
                        else if constexpr (Bits == 16)
                        {
                            uint16_t raw;
                            std::memcpy(&raw, s + c * 2, 2);
                            lanes[c] = unpackExtend16(raw, zeroExtend);
                        }
                        else
                            lanes[c] = unpackExtend8(s[c], zeroExtend);
                    }
                }
            }
            std::memcpy(dst, lanes, sizeof(lanes));
        }
    }

    // Returns false when the format is one only the general loop handles.
    bool unpackFast(uint8_t *vuData, const uint8_t *src, uint8_t vn, uint8_t vl, bool zeroExtend,
                    uint32_t vuAddr, uint32_t count, uint32_t cl, uint32_t wl)
    {
        switch ((vn << 2) | vl)
        {
        case (0 << 2) | 0: unpackFastLoop<1, 32>(vuData, src, zeroExtend, vuAddr, count, cl, wl); return true;
        case (0 << 2) | 1: unpackFastLoop<1, 16>(vuData, src, zeroExtend, vuAddr, count, cl, wl); return true;
        case (0 << 2) | 2: unpackFastLoop<1, 8>(vuData, src, zeroExtend, vuAddr, count, cl, wl); return true;
        case (1 << 2) | 0: unpackFastLoop<2, 32>(vuData, src, zeroExtend, vuAddr, count, cl, wl); return true;
        case (1 << 2) | 1: unpackFastLoop<2, 16>(vuData, src, zeroExtend, vuAddr, count, cl, wl); return true;
        case (1 << 2) | 2: unpackFastLoop<2, 8>(vuData, src, zeroExtend, vuAddr, count, cl, wl); return true;
        case (2 << 2) | 0: unpackFastLoop<3, 32>(vuData, src, zeroExtend, vuAddr, count, cl, wl); return true;
        case (2 << 2) | 1: unpackFastLoop<3, 16>(vuData, src, zeroExtend, vuAddr, count, cl, wl); return true;
        case (2 << 2) | 2: unpackFastLoop<3, 8>(vuData, src, zeroExtend, vuAddr, count, cl, wl); return true;
        case (3 << 2) | 0: unpackFastLoop<4, 32>(vuData, src, zeroExtend, vuAddr, count, cl, wl); return true;
        case (3 << 2) | 1: unpackFastLoop<4, 16>(vuData, src, zeroExtend, vuAddr, count, cl, wl); return true;
        case (3 << 2) | 2: unpackFastLoop<4, 8>(vuData, src, zeroExtend, vuAddr, count, cl, wl); return true;
        case (3 << 2) | 3: unpackFastLoop<4, 5>(vuData, src, zeroExtend, vuAddr, count, cl, wl); return true;
        default: return false;
        }
    }

    uint32_t gifImageQwcFromTag(const uint8_t *data, uint32_t sizeBytes)
    {
        if (!data || sizeBytes < 16u)
            return 0u;

        uint64_t tagLo = 0u;
        std::memcpy(&tagLo, data, sizeof(tagLo));
        const uint8_t flg = static_cast<uint8_t>((tagLo >> 58) & 0x3u);
        if (flg != kGifFmtImage)
            return 0u;

        return static_cast<uint32_t>(tagLo & 0x7FFFu);
    }
}

void PS2Memory::processVIF0Data(uint32_t srcPhys, uint32_t sizeBytes)
{
    if (sizeBytes == 0u || srcPhys >= PS2_RAM_SIZE)
        return;

    const uint64_t requestedEnd = static_cast<uint64_t>(srcPhys) + static_cast<uint64_t>(sizeBytes);
    if (requestedEnd > static_cast<uint64_t>(PS2_RAM_SIZE))
        sizeBytes = PS2_RAM_SIZE - srcPhys;

    processVIF0Data(m_rdram + srcPhys, sizeBytes);
}

void PS2Memory::processVIF0Data(const uint8_t *data, uint32_t sizeBytes)
{
    if (sizeBytes == 0u)
        return;

    uint32_t pos = 0;
    while (pos + 4 <= sizeBytes)
    {
        uint32_t cmd = 0u;
        std::memcpy(&cmd, data + pos, sizeof(cmd));
        pos += 4u;

        const uint8_t opcode = static_cast<uint8_t>((cmd >> 24) & 0x7Fu);
        const uint16_t imm = static_cast<uint16_t>(cmd & 0xFFFFu);
        const uint8_t num = static_cast<uint8_t>((cmd >> 16) & 0xFFu);
        const bool irq = (cmd & 0x80000000u) != 0u;

        vif0_regs.code = cmd;
        vif0_regs.num = num;
        if (irq)
            vif0_regs.stat |= (1u << 11);

        if (opcode == VIF_NOP)
        {
            continue;
        }
        else if (opcode == VIF_STCYCL)
        {
            vif0_regs.cycle = imm;
            continue;
        }
        else if (opcode == VIF_ITOP)
        {
            vif0_regs.itops = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_STMOD)
        {
            vif0_regs.mode = imm & 3u;
            continue;
        }
        else if (opcode == VIF_MARK)
        {
            vif0_regs.mark = imm;
            vif0_regs.stat |= (1u << 6);
            continue;
        }
        else if (opcode == VIF_FLUSHE || opcode == VIF_FLUSH || opcode == VIF_FLUSHA)
        {
            continue;
        }
        else if (opcode == VIF_STMASK)
        {
            if (pos + 4u > sizeBytes)
                break;
            std::memcpy(&vif0_regs.mask, data + pos, sizeof(vif0_regs.mask));
            pos += 4u;
            continue;
        }
        else if (opcode == VIF_STROW)
        {
            if (pos + 16u > sizeBytes)
                break;
            std::memcpy(vif0_regs.row, data + pos, 16u);
            pos += 16u;
            continue;
        }
        else if (opcode == VIF_STCOL)
        {
            if (pos + 16u > sizeBytes)
                break;
            std::memcpy(vif0_regs.col, data + pos, 16u);
            pos += 16u;
            continue;
        }
        else if (opcode == VIF_MPG)
        {
            const uint32_t destAddr = static_cast<uint32_t>(imm & 0x1FFu) * 8u;
            const uint32_t instructionCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            const uint32_t mpgBytes = instructionCount * 8u;
            uint32_t copyBytes = 0u;
            if (m_vu0Code && destAddr < PS2_VU0_CODE_SIZE && mpgBytes > 0u)
            {
                copyBytes = mpgBytes;
                if (destAddr + copyBytes > PS2_VU0_CODE_SIZE)
                    copyBytes = PS2_VU0_CODE_SIZE - destAddr;
                if (pos + copyBytes <= sizeBytes)
                {
                    std::memcpy(m_vu0Code + destAddr, data + pos, copyBytes);
                    markVU0CodeModified();
                }
            }

            pos += mpgBytes;
            if (pos > sizeBytes)
                break;
            continue;
        }
        else if ((opcode & 0x60u) == 0x60u)
        {
            const uint8_t vn = static_cast<uint8_t>((opcode >> 2) & 0x3u);
            const uint8_t vl = static_cast<uint8_t>(opcode & 0x3u);
            const int components = static_cast<int>(vn) + 1;
            int bitsPerComponent = 32;
            switch (vl)
            {
            case 0:
                bitsPerComponent = 32;
                break;
            case 1:
                bitsPerComponent = 16;
                break;
            case 2:
                bitsPerComponent = 8;
                break;
            case 3:
                bitsPerComponent = (vn == 3u) ? 4 : 16;
                break;
            default:
                break;
            }
            const int bitsPerVector = (vl == 3u && vn == 3u) ? 16 : (components * bitsPerComponent);
            uint32_t bytesPerVector = static_cast<uint32_t>((bitsPerVector + 7) / 8);
            const uint32_t writeVectorCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            uint32_t cl = vif0_regs.cycle & 0xFFu;
            uint32_t wl = (vif0_regs.cycle >> 8) & 0xFFu;
            if (cl == 0u)
                cl = 1u;
            if (wl == 0u)
                wl = 1u;
            uint32_t sourceVectorCount = writeVectorCount;
            if (cl < wl)
            {
                const uint32_t fullBlocks = writeVectorCount / wl;
                uint32_t remainder = writeVectorCount % wl;
                if (remainder > cl)
                    remainder = cl;
                sourceVectorCount = fullBlocks * cl + remainder;
            }
            uint32_t totalBytes = sourceVectorCount * bytesPerVector;
            totalBytes = (totalBytes + 3u) & ~3u;

            if (m_vu0Data && pos + totalBytes <= sizeBytes && vl == 0u)
            {
                uint32_t vuAddr = static_cast<uint32_t>(imm & 0x3FFu);
                if ((imm & 0x8000u) != 0u)
                    vuAddr = (vuAddr + (vif0_regs.tops & 0x3FFu)) & 0x3FFu;
                const uint8_t *srcBase = data + pos;
                uint32_t srcIndex = 0u;
                for (uint32_t writeIndex = 0; writeIndex < writeVectorCount; ++writeIndex)
                {
                    const uint32_t cyclePos = writeIndex % wl;
                    const bool sourceAvailable = (cl >= wl) || (cyclePos < cl);
                    uint32_t destVec = (cl >= wl) ? ((vuAddr + (writeIndex / wl) * cl + cyclePos) & 0x3FFu)
                                                  : ((vuAddr + writeIndex) & 0x3FFu);
                    const uint32_t destOff = destVec * 16u;
                    if (destOff + 16u > PS2_VU0_DATA_SIZE)
                    {
                        if (sourceAvailable && srcIndex < sourceVectorCount)
                            ++srcIndex;
                        continue;
                    }
                    if (!sourceAvailable || srcIndex >= sourceVectorCount)
                        continue;
                    const uint8_t *srcVec = srcBase + srcIndex * bytesPerVector;
                    ++srcIndex;
                    uint32_t lanes[4] = {0u, 0u, 0u, 0u};
                    std::memcpy(lanes, m_vu0Data + destOff, sizeof(lanes));
                    const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                    for (uint32_t c = 0; c < limit; ++c)
                    {
                        uint32_t scalar = 0u;
                        std::memcpy(&scalar, srcVec + c * 4u, sizeof(scalar));
                        lanes[c] = scalar;
                    }
                    _mm_storeu_si128(reinterpret_cast<__m128i *>(m_vu0Data + destOff), _mm_loadu_si128(reinterpret_cast<const __m128i *>(lanes)));
                }
            }
            pos += totalBytes;
            if (pos > sizeBytes)
                break;
            continue;
        }
        else
        {
            break;
        }
    }
}

void PS2Memory::processVIF1Data(uint32_t srcPhys, uint32_t sizeBytes)
{
    if (sizeBytes == 0u || srcPhys >= PS2_RAM_SIZE)
        return;

    const uint64_t requestedEnd = static_cast<uint64_t>(srcPhys) + static_cast<uint64_t>(sizeBytes);
    if (requestedEnd > static_cast<uint64_t>(PS2_RAM_SIZE))
        sizeBytes = PS2_RAM_SIZE - srcPhys;

    ps2xgfx::headerScan(m_rdram + srcPhys, sizeBytes, srcPhys, "rdram", m_rdram);
    // TEMP diag (session 15): the guest address this packet was DMA'd from, so the VIF1 wild
    // probe can report where in RAM a bad vertex actually lives - which is the handle needed
    // to find the EE code that wrote it.
    ps2xgfx::g_vif1PacketBase = m_rdram + srcPhys;
    ps2xgfx::g_vif1PacketPhys = srcPhys;
    ps2xgfx::g_vif1PacketKind = "rdram";
    processVIF1Data(m_rdram + srcPhys, sizeBytes);
    ps2xgfx::g_vif1PacketBase = nullptr;
}

void PS2Memory::processVIF1Data(const uint8_t *data, uint32_t sizeBytes)
{
    if (sizeBytes == 0u)
        return;

    ++ps2xgfx::g_census.vif1Calls; // TEMP diag
    ps2xgfx::g_census.vif1Bytes += sizeBytes;
    ps2xgfx::vif1Dump(data, sizeBytes);

    uint32_t pos = 0;

    while (pos + 4 <= sizeBytes)
    {
        if (m_vif1PendingPath2ImageQwc != 0u)
        {
            const uint32_t availableQw = (sizeBytes - pos) / 16u;
            if (availableQw == 0u)
            {
                break;
            }

            const uint32_t chunkQw = std::min<uint32_t>(m_vif1PendingPath2ImageQwc, availableQw);
            std::vector<uint8_t> imagePacket(16u + static_cast<size_t>(chunkQw) * 16u, 0u);
            const uint64_t imageTag =
                static_cast<uint64_t>(chunkQw & 0x7FFFu) |
                ((m_vif1PendingPath2ImageQwc == chunkQw) ? (1ull << 15) : 0ull) |
                (static_cast<uint64_t>(kGifFmtImage) << 58);
            std::memcpy(imagePacket.data(), &imageTag, sizeof(imageTag));
            std::memcpy(imagePacket.data() + 16u, data + pos, static_cast<size_t>(chunkQw) * 16u);
            submitGifPacket(GifPathId::Path2,
                            imagePacket.data(),
                            static_cast<uint32_t>(imagePacket.size()),
                            true,
                            m_vif1PendingPath2DirectHl);

            pos += chunkQw * 16u;
            m_vif1PendingPath2ImageQwc -= chunkQw;
            if (m_vif1PendingPath2ImageQwc == 0u)
            {
                m_vif1PendingPath2DirectHl = false;
            }
            continue;
        }

        uint32_t cmd;
        memcpy(&cmd, data + pos, 4);
        pos += 4;

        uint8_t opcode = (cmd >> 24) & 0x7F;
        uint16_t imm = cmd & 0xFFFF;
        uint8_t num = (cmd >> 16) & 0xFF;
        const bool irq = (cmd & 0x80000000u) != 0u;

        // Track most-recent command for VIFn_CODE emulation.
        vif1_regs.code = cmd;
        vif1_regs.num = num;
        if (irq)
            vif1_regs.stat |= (1u << 11); // INT

        if (opcode == VIF_NOP)
        {
            continue;
        }
        else if (opcode == VIF_STCYCL)
        {
            vif1_regs.cycle = imm;
            continue;
        }
        else if (opcode == VIF_OFFSET)
        {
            // VIF double-buffer setup. OFFSET clears DBF and resets TOPS to BASE.
            // Do not rewrite BASE from the previous TOPS value.
            vif1_regs.ofst = imm & 0x3FFu;
            vif1_regs.tops = vif1_regs.base & 0x3FFu;
            vif1_regs.stat &= ~(1u << 7); // clear DBF
            continue;
        }
        else if (opcode == VIF_BASE)
        {
            // BASE only updates the base register. TOPS changes on OFFSET/MSCAL.
            vif1_regs.base = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_ITOP)
        {
            // ITOP VIFcode writes pending ITOPS; VU XITOP observes it after MSCAL/MSCNT.
            vif1_regs.itops = imm & 0x3FFu;
            continue;
        }
        else if (opcode == VIF_STMOD)
        {
            vif1_regs.mode = imm & 3u;
            continue;
        }
        else if (opcode == VIF_MSKPATH3)
        {
            // VIF command docs: MSKPATH3 uses IMMEDIATE bit 15.
            const bool wasMasked = m_path3Masked;
            m_path3Masked = (imm & 0x8000u) != 0u;
            if (m_path3Masked)
                ++ps2xgfx::g_census.mskpath3On; // TEMP diag
            else
                ++ps2xgfx::g_census.mskpath3Off;
            if (wasMasked && !m_path3Masked)
                flushMaskedPath3Packets();
            continue;
        }
        else if (opcode == VIF_MARK)
        {
            vif1_regs.mark = imm;
            vif1_regs.stat |= (1u << 6); // MRK
            continue;
        }
        else if (opcode == VIF_FLUSHE || opcode == VIF_FLUSH || opcode == VIF_FLUSHA)
        {
            continue;
        }
        else if (opcode == VIF_MSCAL || opcode == VIF_MSCALF)
        {
            ++ps2xgfx::g_census.vif1Mscal; // TEMP diag
            uint32_t startPC = (uint32_t)imm * 8u;

            // Values visible to the VU program for this MSCAL.
            // DobieStation semantics: ITOP = ITOPS; TOP = current TOPS;
            // then TOPS/DBF are prepared for the next buffer.
            const uint32_t runTop = vif1_regs.tops & 0x3FFu;
            const uint32_t runItop = vif1_regs.itops & 0x3FFu;
            vif1_regs.top = runTop;
            vif1_regs.itop = runItop;

            const bool dbf = (vif1_regs.stat & (1u << 7)) != 0u;
            if (dbf)
                vif1_regs.tops = vif1_regs.base & 0x3FFu;
            else
                vif1_regs.tops = (vif1_regs.base + vif1_regs.ofst) & 0x3FFu;
            vif1_regs.stat ^= (1u << 7); // toggle DBF

            if (m_vu1MscalCallback)
                m_vu1MscalCallback(startPC, runTop, runItop);
            continue;
        }
        else if (opcode == VIF_MSCNT)
        {
            ++ps2xgfx::g_census.vif1Mscnt; // TEMP diag
            const uint32_t runTop = vif1_regs.tops & 0x3FFu;
            const uint32_t runItop = vif1_regs.itops & 0x3FFu;
            vif1_regs.top = runTop;
            vif1_regs.itop = runItop;

            const bool dbf = (vif1_regs.stat & (1u << 7)) != 0u;
            if (dbf)
                vif1_regs.tops = vif1_regs.base & 0x3FFu;
            else
                vif1_regs.tops = (vif1_regs.base + vif1_regs.ofst) & 0x3FFu;
            vif1_regs.stat ^= (1u << 7); // toggle DBF

            if (m_vu1MscntCallback)
                m_vu1MscntCallback(runTop, runItop);
            continue;
        }
        else if (opcode == VIF_STMASK)
        {
            if (pos + 4 > sizeBytes)
                break;
            uint32_t maskValue = 0;
            std::memcpy(&maskValue, data + pos, sizeof(maskValue));
            vif1_regs.mask = maskValue;
            pos += 4;
            continue;
        }
        else if (opcode == VIF_STROW)
        {
            if (pos + 16 > sizeBytes)
                break;
            std::memcpy(vif1_regs.row, data + pos, 16);
            pos += 16;
            continue;
        }
        else if (opcode == VIF_STCOL)
        {
            if (pos + 16 > sizeBytes)
                break;
            std::memcpy(vif1_regs.col, data + pos, 16);
            pos += 16;
            continue;
        }
        else if (opcode == VIF_MPG)
        {
            ++ps2xgfx::g_census.vif1Mpg; // TEMP diag
            uint32_t destAddr = (uint32_t)imm * 8u;
            // VIF MPG semantics: NUM==0 means 256 instructions (2048 bytes).
            // MPG payload is instruction-packed and should not be QW-aligned.
            const uint32_t instructionCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);
            const uint32_t mpgBytes = instructionCount * 8u;
            if (m_vu1Code && destAddr < PS2_VU1_CODE_SIZE && mpgBytes > 0)
            {
                uint32_t copyBytes = mpgBytes;
                if (destAddr + copyBytes > PS2_VU1_CODE_SIZE)
                    copyBytes = PS2_VU1_CODE_SIZE - destAddr;
                if (pos + copyBytes <= sizeBytes)
                {
                    std::memcpy(m_vu1Code + destAddr, data + pos, copyBytes);
                    markVU1CodeModified();
                }
            }
            pos += mpgBytes;
            if (pos > sizeBytes)
                break;
            continue;
        }
        else if (opcode == VIF_DIRECT || opcode == VIF_DIRECTHL)
        {
            uint32_t qwCount = imm;
            if (qwCount == 0)
                qwCount = 65536;
            const uint32_t availableQw = (sizeBytes - pos) / 16u;
            const bool truncated = qwCount > availableQw;
            if (qwCount > availableQw)
                qwCount = availableQw;

            if (qwCount > 0)
            {
                ps2xgfx::g_census.vif1DirectQw += qwCount; // TEMP diag
                const bool directHl = (opcode == VIF_DIRECTHL);
                submitGifPacket(GifPathId::Path2, data + pos, qwCount * 16, true, directHl);

                const uint32_t imageQw = gifImageQwcFromTag(data + pos, qwCount * 16u);
                if (imageQw != 0u)
                {
                    const uint32_t inlineImageQw = (qwCount > 0u) ? (qwCount - 1u) : 0u;
                    if (imageQw > inlineImageQw)
                    {
                        m_vif1PendingPath2ImageQwc = imageQw - inlineImageQw;
                        m_vif1PendingPath2DirectHl = directHl;
                    }
                }
            }

            pos += qwCount * 16;
            if (truncated)
            {
                pos = sizeBytes;
                break;
            }
            continue;
        }
        else if ((opcode & 0x60) == 0x60)
        {
            uint8_t vn = (opcode >> 2) & 0x3;
            uint8_t vl = opcode & 0x3;
            const bool maskEnable = (opcode & 0x10u) != 0u;
            int components = vn + 1;
            int bitsPerComponent = 32;
            switch (vl)
            {
            case 0:
                bitsPerComponent = 32;
                break;
            case 1:
                bitsPerComponent = 16;
                break;
            case 2:
                bitsPerComponent = 8;
                break;
            case 3:
                bitsPerComponent = (vn == 3) ? 4 : 16;
                break;
            default:
                break;
            }
            int bitsPerVector = (vl == 3 && vn == 3) ? 16 : (components * bitsPerComponent);
            uint32_t bytesPerVector = (bitsPerVector + 7) / 8;
            // UNPACK semantics: NUM is 8-bit and NUM==0 means 256 vectors (writes).
            const uint32_t writeVectorCount = (num == 0u) ? 256u : static_cast<uint32_t>(num);

            // STCYCL controls write cycles for UNPACK.
            uint32_t cl = vif1_regs.cycle & 0xFFu;
            uint32_t wl = (vif1_regs.cycle >> 8) & 0xFFu;
            if (cl == 0u)
                cl = 1u;
            if (wl == 0u)
                wl = 1u;

            uint32_t sourceVectorCount = writeVectorCount;
            if (cl < wl)
            {
                const uint32_t fullBlocks = writeVectorCount / wl;
                uint32_t remainder = writeVectorCount % wl;
                if (remainder > cl)
                    remainder = cl;
                sourceVectorCount = fullBlocks * cl + remainder;
            }

            uint32_t totalBytes = sourceVectorCount * bytesPerVector;
            totalBytes = (totalBytes + 3) & ~3u;

            uint32_t vuAddr = (uint32_t)imm & 0x3FFu;
            if ((imm & 0x8000u) != 0u)
                vuAddr = (vuAddr + (vif1_regs.tops & 0x3FFu)) & 0x3FFu;

            const bool zeroExtend = (imm & 0x4000u) != 0u;

            ++ps2xgfx::g_census.vif1Unpacks; // TEMP diag
            ps2xgfx::g_census.vif1UnpackBytes += totalBytes;
            // The fast path (unpackFast above) covers no mask, MODE 0, CL >= WL; the probes need
            // the general loop's per-vector context, so they force it.
            const bool fastCase = g_vifFast && !g_vifProbes && !maskEnable && (vif1_regs.mode & 3u) == 0u && cl >= wl;
            bool fastDone = false;
            std::vector<uint8_t> verifyImage;
            if (fastCase && m_vu1Data && totalBytes > 0 && pos + totalBytes <= sizeBytes)
            {
                if (g_vifVerify)
                {
                    verifyImage.assign(m_vu1Data, m_vu1Data + PS2_VU1_DATA_SIZE);
                    if (!unpackFast(verifyImage.data(), data + pos, vn, vl, zeroExtend, vuAddr, writeVectorCount, cl, wl))
                        verifyImage.clear();
                    else if (g_vifVerifyPoison)
                        verifyImage[(vuAddr & 0x3FFu) * 16u] ^= 1u;
                }
                else
                {
                    fastDone = unpackFast(m_vu1Data, data + pos, vn, vl, zeroExtend, vuAddr, writeVectorCount, cl, wl);
                }
            }
            if (!fastDone && m_vu1Data && totalBytes > 0 && pos + totalBytes <= sizeBytes)
            {
                const uint8_t *srcBase = data + pos;
                uint32_t srcIndex = 0u;
                for (uint32_t writeIndex = 0; writeIndex < writeVectorCount; ++writeIndex)
                {
                    const uint32_t cyclePos = writeIndex % wl;
                    const bool sourceAvailable = (cl >= wl) || (cyclePos < cl);

                    uint32_t destVec = 0;
                    if (cl >= wl)
                    {
                        destVec = (vuAddr + (writeIndex / wl) * cl + cyclePos) & 0x3FFu;
                    }
                    else
                    {
                        destVec = (vuAddr + writeIndex) & 0x3FFu;
                    }

                    uint32_t destOff = destVec * 16u;
                    if (destOff + 16u > PS2_VU1_DATA_SIZE)
                    {
                        if (sourceAvailable && srcIndex < sourceVectorCount)
                            ++srcIndex;
                        continue;
                    }

                    uint32_t lanes[4] = {0u, 0u, 0u, 0u};
                    std::memcpy(lanes, m_vu1Data + destOff, sizeof(lanes));
                    uint32_t decompressed[4] = {lanes[0], lanes[1], lanes[2], lanes[3]};
                    bool decoded = false;

                    const uint8_t *srcVec = nullptr;
                    if (sourceAvailable && srcIndex < sourceVectorCount)
                    {
                        srcVec = srcBase + srcIndex * bytesPerVector;
                        ++srcIndex;
                        decoded = true;
                    }

                    auto extend16 = [&](uint16_t raw) -> uint32_t
                    {
                        if (zeroExtend)
                            return static_cast<uint32_t>(raw);
                        return static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(raw)));
                    };

                    auto extend8 = [&](uint8_t raw) -> uint32_t
                    {
                        if (zeroExtend)
                            return static_cast<uint32_t>(raw);
                        return static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(raw)));
                    };

                    bool handledFormat = true;
                    if (!decoded)
                    {
                        handledFormat = false;
                    }
                    else if (vl == 0u)
                    {
                        if (components == 1)
                        {
                            uint32_t scalar = 0;
                            std::memcpy(&scalar, srcVec, sizeof(scalar));
                            decompressed[0] = scalar;
                            decompressed[1] = scalar;
                            decompressed[2] = scalar;
                            decompressed[3] = scalar;
                        }
                        else
                        {
                            const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                            for (uint32_t c = 0; c < limit; ++c)
                            {
                                uint32_t scalar = 0;
                                std::memcpy(&scalar, srcVec + c * 4u, sizeof(scalar));
                                decompressed[c] = scalar;
                            }
                        }
                    }
                    else if (vl == 1u)
                    {
                        if (components == 1)
                        {
                            uint16_t raw = 0;
                            std::memcpy(&raw, srcVec, sizeof(raw));
                            const uint32_t scalar = extend16(raw);
                            decompressed[0] = scalar;
                            decompressed[1] = scalar;
                            decompressed[2] = scalar;
                            decompressed[3] = scalar;
                        }
                        else
                        {
                            const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                            for (uint32_t c = 0; c < limit; ++c)
                            {
                                uint16_t raw = 0;
                                std::memcpy(&raw, srcVec + c * 2u, sizeof(raw));
                                decompressed[c] = extend16(raw);
                            }
                        }
                    }
                    else if (vl == 2u)
                    {
                        if (components == 1)
                        {
                            const uint32_t scalar = extend8(srcVec[0]);
                            decompressed[0] = scalar;
                            decompressed[1] = scalar;
                            decompressed[2] = scalar;
                            decompressed[3] = scalar;
                        }
                        else
                        {
                            const uint32_t limit = (components > 4) ? 4u : static_cast<uint32_t>(components);
                            for (uint32_t c = 0; c < limit; ++c)
                            {
                                decompressed[c] = extend8(srcVec[c]);
                            }
                        }
                    }
                    else if (vl == 3u && vn == 3u)
                    {
                        // V4-5: packed color-like format in a single 16-bit value.
                        uint16_t packed = 0;
                        std::memcpy(&packed, srcVec, sizeof(packed));
                        decompressed[0] = packed & 0x1Fu;
                        decompressed[1] = (packed >> 5) & 0x1Fu;
                        decompressed[2] = (packed >> 10) & 0x1Fu;
                        decompressed[3] = (packed >> 15) & 0x01u;
                    }
                    else
                    {
                        handledFormat = false;
                    }

                    // Unknown compressed format fallback: preserve legacy raw-copy behavior.
                    if (!handledFormat && decoded && !maskEnable && (vif1_regs.mode == 0u || vif1_regs.mode == 3u))
                    {
                        uint32_t copyBytes = (bytesPerVector < 16u) ? bytesPerVector : 16u;
                        std::memcpy(m_vu1Data + destOff, srcVec, copyBytes);
                        continue;
                    }

                    const bool canAdd = (vl != 3u || vn != 3u);
                    const uint32_t mode = vif1_regs.mode & 3u;
                    const uint32_t colIdx = (cyclePos > 3u) ? 3u : cyclePos;
                    const uint32_t maskCycle = (cyclePos > 3u) ? 3u : cyclePos;

                    for (uint32_t field = 0u; field < 4u; ++field)
                    {
                        uint32_t maskSpec = 0u;
                        if (maskEnable)
                        {
                            const uint32_t shift = ((maskCycle * 4u) + field) * 2u;
                            maskSpec = (vif1_regs.mask >> shift) & 0x3u;
                        }

                        // In fill-write cycles with suspended source reads, treat raw-data selections as row-fill.
                        if (!decoded && maskSpec == 0u)
                            maskSpec = 1u;

                        uint32_t writeVal = lanes[field];
                        if (maskSpec == 0u)
                        {
                            if (handledFormat)
                            {
                                writeVal = decompressed[field];
                                if (canAdd && (mode == 1u || mode == 2u))
                                {
                                    writeVal = writeVal + vif1_regs.row[field];
                                    if (mode == 2u)
                                        vif1_regs.row[field] = writeVal;
                                }
                            }
                        }
                        else if (maskSpec == 1u)
                        {
                            writeVal = vif1_regs.row[field];
                        }
                        else if (maskSpec == 2u)
                        {
                            writeVal = vif1_regs.col[colIdx];
                        }
                        else
                        {
                            continue; // write-protect
                        }

                        lanes[field] = writeVal;
                    }



                    // PS2X_VIF1_MATCH=<hex> - see the comment where s_matchBits is read.
                    if (g_vifProbes)
                    {
                        const unsigned long long s_matchRaw = g_vifMatchRaw;
                        static int s_matchLeft = 8;
                        if (s_matchRaw != 0ull && s_matchLeft > 0 &&
                            lanes[0] == static_cast<uint32_t>(s_matchRaw) && srcVec != nullptr &&
                            ps2xgfx::g_vif1PacketBase != nullptr)
                        {
                            --s_matchLeft;
                            const unsigned off = (unsigned)(srcVec - ps2xgfx::g_vif1PacketBase);
                            const bool chain = std::strcmp(ps2xgfx::g_vif1PacketKind, "chain") == 0;
                            const unsigned guest = chain ? ps2xgfx::chainGuestAddress(ps2xgfx::g_vif1PacketBase, off)
                                                         : ps2xgfx::g_vif1PacketPhys + off;
                            const unsigned long long tick =
                                ps2xgfx::g_scanVsyncTick
                                    ? static_cast<const std::atomic<uint64_t> *>(ps2xgfx::g_scanVsyncTick)->load()
                                    : 0ull;
                            float f[4];
                            std::memcpy(f, lanes, sizeof(f));
                            std::fprintf(stderr,
                                         "[vifmatch] tick=%llu dest=%u kind=%s chainOff=%u guest=0x%08X "
                                         "vn=%u vl=%u cl=%u wl=%u num=%u vuAddr=%u out=(%g,%g,%g,%g)\n",
                                         tick, destVec, ps2xgfx::g_vif1PacketKind, off, guest,
                                         (unsigned)vn, (unsigned)vl, cl, wl, writeVectorCount, vuAddr,
                                         f[0], f[1], f[2], f[3]);
                            const unsigned phys = guest & 0x01FFFFFFu;
                            if (guest != 0xFFFFFFFFu && phys >= 128u && phys + 128u <= PS2_RAM_SIZE)
                            {
                                std::fprintf(stderr, "[vifmatch]   host=%p (rdram base %p)\n",
                                             (const void *)(m_rdram + phys), (const void *)m_rdram);
                                const unsigned start = (phys - 128u) & ~15u;
                                for (unsigned a = start; a < start + 256u; a += 16u)
                                {
                                    float g[4];
                                    uint32_t w[4];
                                    std::memcpy(g, m_rdram + a, sizeof(g));
                                    std::memcpy(w, m_rdram + a, sizeof(w));
                                    std::fprintf(stderr,
                                                 "[vifmatch]   ram 0x%08X  %11.5g %11.5g %11.5g %11.5g   %08X %08X %08X %08X%s\n",
                                                 a, g[0], g[1], g[2], g[3], w[0], w[1], w[2], w[3],
                                                 (a <= phys && phys < a + 16u) ? "  <==" : "");
                                }
                            }
                        }
                    }
                    // PS2X_VIF1_WILD=1 - the last fork in the vertex-explosion hunt
                    // (AMPLITUDE_RECOMP.md 4 #133). The ribbon node that blows up is already wrong
                    // in VU1's memory before VU1 runs, so either the EE put it in the DMA chain or
                    // this unpack fabricated it while decoding. Printing the SOURCE bytes next to
                    // the decoded result settles that without tracing an address: if the source
                    // already holds the wild value the EE is at fault, and if it holds something
                    // sane the decode is.
                    //
                    // Filtered to the vertex array this object uses (qwords 356..472) and to a
                    // decoded x outside the band every healthy node sits in.
                    if (g_vifProbes)
                    {
                        const bool s_wild = g_vifWild;
                        static int s_left = 400;
                        const unsigned long long s_wildTick = g_vifWildTick;
                        bool inWindow = true;
                        unsigned long long nowTick = 0ull;
                        if (s_wildTick > 1ull && ps2xgfx::g_scanVsyncTick != nullptr)
                        {
                            nowTick = static_cast<const std::atomic<uint64_t> *>(ps2xgfx::g_scanVsyncTick)
                                          ->load(std::memory_order_relaxed);
                            inWindow = nowTick + 6ull >= s_wildTick && nowTick <= s_wildTick;
                        }
                        if (s_wild && inWindow && s_left > 0 && destVec >= 356u && destVec <= 472u)
                        {
                            float fx = 0.0f;
                            std::memcpy(&fx, &lanes[0], sizeof(fx));
                            // The front end unpacks a full-screen quad into this same range with
                            // x = +-320, which burned the print budget before the ribbon appeared.
                            const float ax = (fx < 0.0f) ? -fx : fx;
                            if (ax > 1.2f && ax < 100.0f)
                            {
                                --s_left;
                                std::fprintf(stderr,
                                             "[vifwild] tick=%llu dest=%u src=%s guest=0x%08X vn=%u vl=%u mask=%u mode=%u cl=%u wl=%u "
                                             "bpv=%u zx=%u decoded=%u src=",
                                             nowTick, destVec, ps2xgfx::g_vif1PacketKind,
                                             (ps2xgfx::g_vif1PacketBase == nullptr || srcVec == nullptr)
                                                 ? 0u
                                                 : (std::strcmp(ps2xgfx::g_vif1PacketKind, "chain") == 0)
                                                       ? ps2xgfx::chainGuestAddress(ps2xgfx::g_vif1PacketBase,
                                                                                    (unsigned)(srcVec - ps2xgfx::g_vif1PacketBase))
                                                       : (ps2xgfx::g_vif1PacketPhys + (unsigned)(srcVec - ps2xgfx::g_vif1PacketBase)),
                                             (unsigned)vn, (unsigned)vl,
                                             (unsigned)(maskEnable ? 1u : 0u), (unsigned)vif1_regs.mode,
                                             cl, wl, bytesPerVector, (unsigned)(zeroExtend ? 1u : 0u),
                                             (unsigned)(decoded ? 1u : 0u));
                                if (srcVec != nullptr)
                                    for (uint32_t bi = 0; bi < bytesPerVector && bi < 16u; ++bi)
                                        std::fprintf(stderr, "%02X", srcVec[bi]);
                                else
                                    std::fprintf(stderr, "<none>");
                                float f[4];
                                std::memcpy(f, lanes, sizeof(f));
                                float sf[4] = {0, 0, 0, 0};
                                if (srcVec != nullptr)
                                    std::memcpy(sf, srcVec, (bytesPerVector < 16u) ? bytesPerVector : 16u);
                                std::fprintf(stderr,
                                             "  srcAsF32=(%g,%g,%g,%g)  out=(%g,%g,%g,%g)\n",
                                             sf[0], sf[1], sf[2], sf[3], f[0], f[1], f[2], f[3]);
                            }
                        }
                    }
                    std::memcpy(m_vu1Data + destOff, lanes, sizeof(lanes));
                }
            }
            if (!verifyImage.empty())
            {
                ++g_vifVerifyChecked;
                if (std::memcmp(verifyImage.data(), m_vu1Data, PS2_VU1_DATA_SIZE) != 0)
                {
                    ++g_vifVerifyMismatched;
                    if (g_vifVerifyMismatched <= 20u)
                    {
                        uint32_t off = 0u;
                        while (off < PS2_VU1_DATA_SIZE && verifyImage[off] == m_vu1Data[off])
                            ++off;
                        std::fprintf(stderr,
                                     "[vif1-verify] MISMATCH vn=%u vl=%u zx=%u cl=%u wl=%u num=%u vuAddr=%u first byte 0x%04X\n",
                                     (unsigned)vn, (unsigned)vl, (unsigned)(zeroExtend ? 1u : 0u), cl, wl,
                                     writeVectorCount, vuAddr, off);
                    }
                }
                if ((g_vifVerifyChecked % 200000ull) == 0ull)
                    std::fprintf(stderr, "[vif1-verify] checked=%llu mismatched=%llu\n",
                                 (unsigned long long)g_vifVerifyChecked, (unsigned long long)g_vifVerifyMismatched);
            }
            pos += totalBytes;

            if (pos > sizeBytes)
                break;
            continue;
        }
        else
        {
            ++ps2xgfx::g_census.vif1Unknown; // TEMP diag
            continue;
        }
    }
}
