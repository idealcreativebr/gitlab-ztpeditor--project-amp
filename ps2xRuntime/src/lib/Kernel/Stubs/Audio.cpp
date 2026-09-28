#include "Common.h"
#include "Audio.h"

#include "SIF.h"
#include <chrono>
#include <cstring>
#include "runtime/ps2_audio_mixer.h"

namespace ps2_stubs
{
    namespace
    {
        constexpr uint32_t kLibSdCmdSetParam = 0x8010u;
        constexpr uint32_t kLibSdCmdVoiceTrans = 0x80D0u;
        constexpr uint32_t kLibSdCmdBlockTrans = 0x80E0u;
        constexpr uint32_t kLibSdCmdVoiceTransStatus = 0x80F0u;
        constexpr uint32_t kLibSdCmdBlockTransStatus = 0x8100u;
        constexpr uint32_t kAudioPositionMask = 0x00FFFFFFu;
        constexpr uint32_t kAudioTransferUnit = 1024u;
        constexpr uint32_t kLibSdCoreCount = 2u;
        constexpr uint32_t kLibSdTransModeIo = 0x08u;
        constexpr uint32_t kLibSdTransDirectionMask = 0x03u;
        constexpr uint32_t kLibSdTransStop = 0x02u;
        constexpr uint32_t kLibSdTransLoop = 0x10u;

        struct VoiceTransferState
        {
            uint32_t sourceAddress = 0u;
            uint32_t destinationAddress = 0u;
            uint32_t size = 0u;
            uint16_t mode = 0u;
            bool completed = true;
        };

        struct BlockTransferState
        {
            uint32_t base = 0u;
            uint32_t size = 0u;
            uint32_t pauseBase = 0u;
            uint32_t offset = 0u;
            uint32_t statusTraceCount = 0u;
            uint16_t mode = 0u;
            bool active = false;
            bool loop = false;
        };

        // Movie audio (4 #154). The intro movie's sound is Sony's ezmpeg "audiodec": the EE DMAs PCM
        // into an IOP ring, starts a looping AutoDMA block transfer on it, and every frame asks
        // rSdBlockTransStatus how far the SPU2 has read so it can refill behind that point. The stub
        // used to advance a counter 1 KB per poll and play nothing. Now the transfer plays the way
        // the SPU2 reads it: the mixer pulls the ring while it renders (setPullSource), ring byte b
        // (counted from the start, across wraps) at output frame startFrame + (b - startOffset)/4,
        // and the status poll reports that same position. The game refills behind it, so whatever
        // it has written by the time the mixer gets there is heard - and if it falls behind, the
        // previous pass replays, as on the hardware. (A first version copied the ring up to 64 ms
        // ahead at each poll; one slow movie frame, 67 ms between polls, then read unwritten bytes
        // and skipped.) The format is the SPU2's: 1 KB units of 256 left samples then 256 right,
        // 48 kHz. The ring is in the IOP heap, where the game's SIF DMA writes it.
        constexpr uint32_t kBlockUnitBytes = 1024u;
        constexpr uint64_t kBlockStartLeadFrames = 2048u;

        struct BlockTransPlayer // written by the EE thread and read by the audio thread, both under g_blockPullMutex
        {
            uint32_t base = 0u;
            uint32_t size = 0u;
            uint64_t startFrame = 0u;  // mixer frame at which ring offset `startOffset` is heard
            uint64_t startOffset = 0u; // where the transfer began (SD_TRANS_MODE_WRITE_FROM)
            const uint8_t *rdram = nullptr; // for a ring outside the IOP heap
            bool playing = false;
        };

        std::mutex g_blockPullMutex;
        std::array<BlockTransPlayer, kLibSdCoreCount> g_blockPlayers{};

        // PS2X_BLOCKAUDIO_STATS=1: every 2 s, the longest gap between the game's position polls
        // and how many ring units the mixer read unchanged from the previous pass (an underrun:
        // the game had not refilled them, so the SPU2 - and we - replay old audio).
        bool blockAudioStats()
        {
            static const bool s_on = []()
            {
                const char *value = std::getenv("PS2X_BLOCKAUDIO_STATS");
                return value != nullptr && *value != 0 && *value != '0';
            }();
            return s_on;
        }
        struct BlockAudioStats
        {
            std::array<uint32_t, 64> unitHash{};
            std::array<uint64_t, 64> unitPass{}; // absolute unit number last hashed in each slot
            uint64_t units = 0, stale = 0, polls = 0, lastPollNs = 0, maxGapNs = 0, lastReportNs = 0;
        };
        BlockAudioStats g_blockStats; // units/stale/unitHash: audio thread; the rest: EE thread

        uint64_t nowNs()
        {
            return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                             std::chrono::steady_clock::now().time_since_epoch())
                                             .count());
        }

        // PS2AudioMixer::PullSource, on the audio thread: the raw ring samples. BVOL and MVOL are
        // the mixer's registers (session 21), as they are the SPU2's.
        void pullBlockTransfers(void *, int32_t *accumulator, uint32_t frames, uint64_t firstFrame)
        {
            std::lock_guard<std::mutex> lock(g_blockPullMutex);
            for (const BlockTransPlayer &player : g_blockPlayers)
            {
                if (!player.playing || player.size < kBlockUnitBytes)
                    continue;
                uint8_t unit[kBlockUnitBytes];
                uint64_t cachedUnit = ~0ull;
                bool unitValid = false;
                for (uint32_t i = 0; i < frames; ++i)
                {
                    const uint64_t frame = firstFrame + i;
                    if (frame < player.startFrame)
                        continue;
                    const uint64_t ringPos = (player.startOffset + (frame - player.startFrame) * 4u) % player.size;
                    const uint64_t unitIndex = ringPos / kBlockUnitBytes;
                    if (unitIndex != cachedUnit)
                    {
                        cachedUnit = unitIndex;
                        const uint32_t address = player.base + static_cast<uint32_t>(unitIndex) * kBlockUnitBytes;
                        if (isSifIopHeapAddress(player.base))
                            unitValid = readSifIopHeap(address, unit, sizeof(unit));
                        else if (const uint8_t *src = getConstMemPtr(player.rdram, address))
                        {
                            std::memcpy(unit, src, sizeof(unit));
                            unitValid = true;
                        }
                        else
                            unitValid = false;
                        const uint64_t absoluteUnit = (player.startOffset + (frame - player.startFrame) * 4u) / kBlockUnitBytes;
                        if (unitValid && blockAudioStats() && unitIndex < g_blockStats.unitHash.size() &&
                            g_blockStats.unitPass[unitIndex] != absoluteUnit + 1u)
                        {
                            g_blockStats.unitPass[unitIndex] = absoluteUnit + 1u;
                            uint32_t hash = 2166136261u;
                            for (uint32_t k = 0; k < kBlockUnitBytes; ++k)
                                hash = (hash ^ unit[k]) * 16777619u;
                            ++g_blockStats.units;
                            if (g_blockStats.unitHash[unitIndex] == hash)
                                ++g_blockStats.stale;
                            g_blockStats.unitHash[unitIndex] = hash;
                        }
                    }
                    if (!unitValid)
                        continue;
                    const uint32_t sample = static_cast<uint32_t>(ringPos % kBlockUnitBytes) / 4u; // 0..255
                    int16_t left;
                    int16_t right;
                    std::memcpy(&left, unit + sample * 2u, sizeof(left));
                    std::memcpy(&right, unit + 512u + sample * 2u, sizeof(right));
                    accumulator[i * 2u] += left;
                    accumulator[i * 2u + 1u] += right;
                }
            }
        }

        struct AudioStubState
        {
            bool initialized = false;
            std::array<VoiceTransferState, kLibSdCoreCount> voiceTransfers{};
            std::array<BlockTransferState, kLibSdCoreCount> blockTransfers{};
        };

        std::mutex g_audio_stub_mutex;
        AudioStubState g_audio_stub_state;

        void stopBlockPlayer(uint32_t core)
        {
            std::lock_guard<std::mutex> lock(g_blockPullMutex);
            g_blockPlayers[core].playing = false;
        }

        void resetAudioStubStateUnlocked()
        {
            for (uint32_t core = 0; core < kLibSdCoreCount; ++core)
                stopBlockPlayer(core);
            g_audio_stub_state = {};
        }

        // The ring position the SPU2 has read up to, across wraps (0 while not playing).
        // Session 21: what the mixer has actually CONSUMED (framesMixed: every frame before it is
        // rendered), not framesNow(), which runs up to one device period ahead of it. The game
        // refills the ring behind the position it is told, so a position ahead of the reads let it
        // overwrite up to 10 ms the mixer had not played yet - a burst of audio from one ring pass
        // later: a pop, whenever the game's poll fell in that window.
        uint64_t blockBytesPlayed(uint32_t core, uint32_t &size)
        {
            std::lock_guard<std::mutex> lock(g_blockPullMutex);
            const BlockTransPlayer &player = g_blockPlayers[core];
            size = player.playing ? player.size : 0u;
            if (!player.playing)
                return 0u;
            static const bool s_ahead = []()
            {
                const char *value = std::getenv("PS2X_BLOCKAUDIO_POS");
                return value != nullptr && std::strcmp(value, "now") == 0; // the old position (A/B)
            }();
            const uint64_t now = s_ahead ? ps2AudioMixer().framesNow() : ps2AudioMixer().framesMixed();
            return player.startOffset + (now > player.startFrame ? (now - player.startFrame) * 4u : 0u);
        }

        uint32_t currentBlockStatus(const BlockTransferState &transfer)
        {
            const uint32_t position = (transfer.base + transfer.offset) & kAudioPositionMask;
            const uint32_t halfSize = transfer.size / 2u;
            const uint32_t bank = (transfer.loop && halfSize != 0u && transfer.offset >= halfSize) ? 1u : 0u;
            return (bank << 24u) | position;
        }
    }

    void resetAudioStubState()
    {
        std::lock_guard<std::mutex> lock(g_audio_stub_mutex);
        resetAudioStubStateUnlocked();
    }

    void sceSdCallBack(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSdCallBack", rdram, ctx, runtime);
    }

    void sceSdRemote(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;

        const uint32_t cmd = getRegU32(ctx, 5);
        const uint32_t cmdArg0 = getRegU32(ctx, 6);
        const uint32_t cmdArg1 = getRegU32(ctx, 7);
        const uint32_t sp = getRegU32(ctx, 29);
        const uint32_t arg4Reg = getRegU32(ctx, 8);
        const uint32_t arg5Reg = getRegU32(ctx, 9);
        const uint32_t arg6Reg = getRegU32(ctx, 10);
        const uint32_t arg4Stk = FAST_READ32(sp + 0x10u);
        const uint32_t arg5Stk = FAST_READ32(sp + 0x14u);
        const uint32_t arg6Stk = FAST_READ32(sp + 0x18u);
        const uint32_t arg4 = (arg4Reg != 0u) ? arg4Reg : arg4Stk;
        const uint32_t arg5 = (arg5Reg != 0u) ? arg5Reg : arg5Stk;
        const uint32_t arg6 = (arg6Reg != 0u) ? arg6Reg : arg6Stk;

        { // PS2X_SDREMOTE_TRACE=1: each distinct (command, a2, a3) once, with 16 bytes at a3 when
          // it points into RDRAM (SetEffectAttr passes its attribute struct that way).
            static const bool s_trace = []()
            {
                const char *value = std::getenv("PS2X_SDREMOTE_TRACE");
                return value != nullptr && *value != 0 && *value != '0';
            }();
            if (s_trace)
            {
                static std::mutex s_traceMutex;
                static std::unordered_set<uint64_t> s_seen;
                std::lock_guard<std::mutex> traceLock(s_traceMutex);
                const uint64_t key = (static_cast<uint64_t>(cmd) << 40) ^ (static_cast<uint64_t>(cmdArg0) << 20) ^ cmdArg1;
                if (s_seen.insert(key).second && s_seen.size() < 400u)
                {
                    std::fprintf(stderr, "[sdremote] cmd=0x%04X a2=0x%X a3=0x%X a4=0x%X a5=0x%X a6=0x%X", cmd, cmdArg0,
                                 cmdArg1, arg4, arg5, arg6);
                    if (cmdArg1 >= 0x1000u && cmdArg1 + 16u <= 0x02000000u)
                    {
                        std::fprintf(stderr, " @a3:");
                        for (uint32_t i = 0; i < 16u; i += 2u)
                            std::fprintf(stderr, " %04X", FAST_READ16(cmdArg1 + i));
                    }
                    std::fprintf(stderr, "\n");
                }
            }
        }
        std::lock_guard<std::mutex> lock(g_audio_stub_mutex);
        g_audio_stub_state.initialized = true;
        const uint32_t core = cmdArg0 & (kLibSdCoreCount - 1u);
        VoiceTransferState &voiceTransfer = g_audio_stub_state.voiceTransfers[core];
        BlockTransferState &blockTransfer = g_audio_stub_state.blockTransfers[core];
        uint32_t returnValue = 0u;

        if (cmd == kLibSdCmdVoiceTrans)
        {
            voiceTransfer.sourceAddress = arg4;
            voiceTransfer.destinationAddress = arg5;
            voiceTransfer.size = arg6;
            voiceTransfer.mode = static_cast<uint16_t>(cmdArg1);
            voiceTransfer.completed = true;

            // sceSdVoiceTrans returns the transferred byte count for DMA
            // mode and zero for its synchronous programmed-I/O mode.
            returnValue = ((voiceTransfer.mode & kLibSdTransModeIo) != 0u)
                              ? 0u
                              : voiceTransfer.size;

            PS2_IF_AGRESSIVE_LOGS({
                std::cerr << "[Audio:VoiceTrans] core=" << core
                          << " src=0x" << std::hex << voiceTransfer.sourceAddress
                          << " dest=0x" << voiceTransfer.destinationAddress
                          << " size=0x" << voiceTransfer.size
                          << " mode=0x" << voiceTransfer.mode
                          << std::dec << std::endl;
            });
        }
        else if (cmd == kLibSdCmdBlockTrans)
        {
            const uint32_t direction = cmdArg1 & kLibSdTransDirectionMask;
            if (direction == kLibSdTransStop)
            {
                returnValue = currentBlockStatus(blockTransfer);
                blockTransfer = {};
                stopBlockPlayer(core);
            }
            else if (arg4 != 0u && arg5 != 0u)
            {
                blockTransfer.base = arg4 & kAudioPositionMask;
                blockTransfer.size = arg5;
                blockTransfer.pauseBase =
                    ((arg6 != 0u) ? arg6 : arg4) & kAudioPositionMask;
                blockTransfer.mode = static_cast<uint16_t>(cmdArg1);
                blockTransfer.loop = (cmdArg1 & kLibSdTransLoop) != 0u;

                const uint32_t pauseOffset =
                    (blockTransfer.pauseBase - blockTransfer.base) & kAudioPositionMask;
                blockTransfer.offset = (pauseOffset < blockTransfer.size) ? pauseOffset : 0u;
                blockTransfer.statusTraceCount = 0u;
                blockTransfer.active = true;
                returnValue = 0u;

                PS2AudioMixer &mixer = ps2AudioMixer();
                bool playing = false;
                if (blockTransfer.loop && blockTransfer.size >= 2u * kBlockUnitBytes && mixer.running() &&
                    mixer.sampleRate() == 48000u)
                {
                    mixer.setPullSource(pullBlockTransfers, nullptr);
                    std::lock_guard<std::mutex> lock(g_blockPullMutex);
                    BlockTransPlayer &player = g_blockPlayers[core];
                    player.base = blockTransfer.base;
                    player.size = blockTransfer.size / kBlockUnitBytes * kBlockUnitBytes;
                    player.startFrame = mixer.framesNow() + kBlockStartLeadFrames;
                    player.startOffset = blockTransfer.offset / kBlockUnitBytes * kBlockUnitBytes;
                    player.rdram = rdram;
                    player.playing = true;
                    playing = true;
                }
                else
                {
                    stopBlockPlayer(core);
                }
                std::fprintf(stderr, "[Audio:BlockTrans] core %u start base=0x%X size=0x%X mode=0x%X%s\n", core,
                             blockTransfer.base, blockTransfer.size, blockTransfer.mode,
                             playing ? " - playing on the mixer" : "");
            }
            else
            {
                returnValue = std::numeric_limits<uint32_t>::max();
            }

            PS2_IF_AGRESSIVE_LOGS({
                std::cerr << "[Audio:BlockTrans] core=" << core
                          << " active=" << blockTransfer.active
                          << " base=0x" << std::hex << blockTransfer.base
                          << " size=0x" << blockTransfer.size
                          << " pause=0x" << blockTransfer.pauseBase
                          << " offset=0x" << blockTransfer.offset
                          << std::dec << std::endl;
            });
        }
        else if (cmd == kLibSdCmdVoiceTransStatus)
        {
            returnValue = voiceTransfer.completed ? 1u : 0u;
        }
        else if (cmd == kLibSdCmdBlockTransStatus)
        {
            uint32_t playerSize = 0u;
            const uint64_t played = blockBytesPlayed(core, playerSize);
            if (blockAudioStats() && playerSize != 0u)
            {
                const uint64_t t = nowNs();
                if (g_blockStats.lastPollNs != 0u)
                    g_blockStats.maxGapNs = std::max(g_blockStats.maxGapNs, t - g_blockStats.lastPollNs);
                g_blockStats.lastPollNs = t;
                ++g_blockStats.polls;
                if (t - g_blockStats.lastReportNs >= 2000000000ull)
                {
                    std::lock_guard<std::mutex> lock(g_blockPullMutex);
                    std::fprintf(stderr, "[blockaudio] polls=%llu maxgap=%llums units=%llu stale=%llu\n",
                                 static_cast<unsigned long long>(g_blockStats.polls),
                                 static_cast<unsigned long long>(g_blockStats.maxGapNs / 1000000u),
                                 static_cast<unsigned long long>(g_blockStats.units),
                                 static_cast<unsigned long long>(g_blockStats.stale));
                    g_blockStats.lastReportNs = t;
                    g_blockStats.maxGapNs = 0u;
                }
            }
            if (blockTransfer.active && playerSize != 0u)
            {
                // Where the SPU2 is reading now, by the mixer's clock.
                blockTransfer.offset = static_cast<uint32_t>(played % playerSize);
            }
            else if (blockTransfer.active && blockTransfer.size != 0u)
            {
                blockTransfer.offset = (blockTransfer.offset + kAudioTransferUnit) % blockTransfer.size;
                if (blockTransfer.statusTraceCount < 32u)
                {
                    PS2_IF_AGRESSIVE_LOGS({
                        std::cerr << "[Audio:BlockStatus] core=" << core
                                  << " status=0x" << std::hex << currentBlockStatus(blockTransfer)
                                  << " offset=0x" << blockTransfer.offset
                                  << " size=0x" << blockTransfer.size
                                  << std::dec << std::endl;
                    });
                    ++blockTransfer.statusTraceCount;
                }
            }
            returnValue = currentBlockStatus(blockTransfer);
        }
        else if (cmd == kLibSdCmdSetParam)
        {
            // sceSdSetParam, core in bit 0 (the movie sets BVOL 0x7FFF and MVOL 0x3FFF on both
            // cores). Session 21: these are the SPU2's registers in the mixer - the same BVOL softFX
            // 'o' writes - so the movie's block transfer, the .str streams and the Freestyle filter
            // share core 0's input level as on the console. (#184: MVOL is volume/sweep format,
            // 0x3FFF = full scale; BVOL/AVOL are plain signed levels.) Left/right are separate
            // params (0x0980/0x0A80 MVOL, 0x0D80/0x0E80 AVOL, 0x0F80/0x1080 BVOL); the other side
            // keeps its value.
            PS2AudioMixer &mixer = ps2AudioMixer();
            const uint32_t param = cmdArg0 & ~1u;
            const uint16_t value = static_cast<uint16_t>(cmdArg1);
            if (param == 0x0980u || param == 0x0A80u)
                mixer.setCoreVolume(core, PS2AudioMixer::CoreVolume::Master, param == 0x0980u ? 1u : 2u, value);
            else if (param == 0x0F80u || param == 0x1080u)
                mixer.setCoreVolume(core, PS2AudioMixer::CoreVolume::Input, param == 0x0F80u ? 1u : 2u, value);
            else if (param == 0x0D80u || param == 0x0E80u)
                mixer.setCoreVolume(core, PS2AudioMixer::CoreVolume::External, param == 0x0D80u ? 1u : 2u, value);
            returnValue = 0u;
        }

        setReturnU32(ctx, returnValue);
    }

    void sceSdRemoteInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;

        std::lock_guard<std::mutex> lock(g_audio_stub_mutex);
        resetAudioStubStateUnlocked();
        g_audio_stub_state.initialized = true;
        setReturnS32(ctx, 0);
    }

    void sceSdTransToIOP(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSdTransToIOP", rdram, ctx, runtime);
    }

    void sceSSyn_BreakAtick(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSSyn_BreakAtick", rdram, ctx, runtime);
    }

    void sceSSyn_ClearBreakAtick(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSSyn_ClearBreakAtick", rdram, ctx, runtime);
    }

    void sceSSyn_SendExcMsg(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSSyn_SendExcMsg", rdram, ctx, runtime);
    }

    void sceSSyn_SendNrpnMsg(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSSyn_SendNrpnMsg", rdram, ctx, runtime);
    }

    void sceSSyn_SendRpnMsg(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSSyn_SendRpnMsg", rdram, ctx, runtime);
    }

    void sceSSyn_SendShortMsg(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSSyn_SendShortMsg", rdram, ctx, runtime);
    }

    void sceSSyn_SetChPriority(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSSyn_SetChPriority", rdram, ctx, runtime);
    }

    void sceSSyn_SetMasterVolume(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSSyn_SetMasterVolume", rdram, ctx, runtime);
    }

    void sceSSyn_SetOutPortVolume(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSSyn_SetOutPortVolume", rdram, ctx, runtime);
    }

    void sceSSyn_SetOutputAssign(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSSyn_SetOutputAssign", rdram, ctx, runtime);
    }

    void sceSSyn_SetOutputMode(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void sceSSyn_SetPortMaxPoly(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSSyn_SetPortMaxPoly", rdram, ctx, runtime);
    }

    void sceSSyn_SetPortVolume(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSSyn_SetPortVolume", rdram, ctx, runtime);
    }

    void sceSSyn_SetTvaEnvMode(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSSyn_SetTvaEnvMode", rdram, ctx, runtime);
    }

    void sceSynthesizerAmpProcI(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerAmpProcI", rdram, ctx, runtime);
    }

    void sceSynthesizerAmpProcNI(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerAmpProcNI", rdram, ctx, runtime);
    }

    void sceSynthesizerAssignAllNoteOff(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerAssignAllNoteOff", rdram, ctx, runtime);
    }

    void sceSynthesizerAssignAllSoundOff(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerAssignAllSoundOff", rdram, ctx, runtime);
    }

    void sceSynthesizerAssignHoldChange(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerAssignHoldChange", rdram, ctx, runtime);
    }

    void sceSynthesizerAssignNoteOff(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerAssignNoteOff", rdram, ctx, runtime);
    }

    void sceSynthesizerAssignNoteOn(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerAssignNoteOn", rdram, ctx, runtime);
    }

    void sceSynthesizerCalcEnv(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerCalcEnv", rdram, ctx, runtime);
    }

    void sceSynthesizerCalcPortamentPitch(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerCalcPortamentPitch", rdram, ctx, runtime);
    }

    void sceSynthesizerCalcTvfCoefAll(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerCalcTvfCoefAll", rdram, ctx, runtime);
    }

    void sceSynthesizerCalcTvfCoefF0(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerCalcTvfCoefF0", rdram, ctx, runtime);
    }

    void sceSynthesizerCent2PhaseInc(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerCent2PhaseInc", rdram, ctx, runtime);
    }

    void sceSynthesizerChangeEffectSend(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerChangeEffectSend", rdram, ctx, runtime);
    }

    void sceSynthesizerChangeHsPanpot(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerChangeHsPanpot", rdram, ctx, runtime);
    }

    void sceSynthesizerChangeNrpnCutOff(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerChangeNrpnCutOff", rdram, ctx, runtime);
    }

    void sceSynthesizerChangeNrpnLfoDepth(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerChangeNrpnLfoDepth", rdram, ctx, runtime);
    }

    void sceSynthesizerChangeNrpnLfoRate(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerChangeNrpnLfoRate", rdram, ctx, runtime);
    }

    void sceSynthesizerChangeOutAttrib(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerChangeOutAttrib", rdram, ctx, runtime);
    }

    void sceSynthesizerChangeOutVol(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerChangeOutVol", rdram, ctx, runtime);
    }

    void sceSynthesizerChangePanpot(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerChangePanpot", rdram, ctx, runtime);
    }

    void sceSynthesizerChangePartBendSens(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerChangePartBendSens", rdram, ctx, runtime);
    }

    void sceSynthesizerChangePartExpression(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerChangePartExpression", rdram, ctx, runtime);
    }

    void sceSynthesizerChangePartHsExpression(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerChangePartHsExpression", rdram, ctx, runtime);
    }

    void sceSynthesizerChangePartHsPitchBend(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerChangePartHsPitchBend", rdram, ctx, runtime);
    }

    void sceSynthesizerChangePartModuration(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerChangePartModuration", rdram, ctx, runtime);
    }

    void sceSynthesizerChangePartPitchBend(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerChangePartPitchBend", rdram, ctx, runtime);
    }

    void sceSynthesizerChangePartVolume(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerChangePartVolume", rdram, ctx, runtime);
    }

    void sceSynthesizerChangePortamento(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerChangePortamento", rdram, ctx, runtime);
    }

    void sceSynthesizerChangePortamentoTime(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerChangePortamentoTime", rdram, ctx, runtime);
    }

    void sceSynthesizerClearKeyMap(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerClearKeyMap", rdram, ctx, runtime);
    }

    void sceSynthesizerClearSpr(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerClearSpr", rdram, ctx, runtime);
    }

    void sceSynthesizerCopyOutput(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerCopyOutput", rdram, ctx, runtime);
    }

    void sceSynthesizerDmaFromSPR(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerDmaFromSPR", rdram, ctx, runtime);
    }

    void sceSynthesizerDmaSpr(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerDmaSpr", rdram, ctx, runtime);
    }

    void sceSynthesizerDmaToSPR(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerDmaToSPR", rdram, ctx, runtime);
    }

    void sceSynthesizerGetPartial(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerGetPartial", rdram, ctx, runtime);
    }

    void sceSynthesizerGetPartOutLevel(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerGetPartOutLevel", rdram, ctx, runtime);
    }

    void sceSynthesizerGetSampleParam(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerGetSampleParam", rdram, ctx, runtime);
    }

    void sceSynthesizerHsMessage(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerHsMessage", rdram, ctx, runtime);
    }

    void sceSynthesizerLfoNone(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerLfoNone", rdram, ctx, runtime);
    }

    void sceSynthesizerLfoProc(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerLfoProc", rdram, ctx, runtime);
    }

    void sceSynthesizerLfoSawDown(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerLfoSawDown", rdram, ctx, runtime);
    }

    void sceSynthesizerLfoSawUp(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerLfoSawUp", rdram, ctx, runtime);
    }

    void sceSynthesizerLfoSquare(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerLfoSquare", rdram, ctx, runtime);
    }

    void sceSynthesizerReadNoise(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerReadNoise", rdram, ctx, runtime);
    }

    void sceSynthesizerReadNoiseAdd(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerReadNoiseAdd", rdram, ctx, runtime);
    }

    void sceSynthesizerReadSample16(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerReadSample16", rdram, ctx, runtime);
    }

    void sceSynthesizerReadSample16Add(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerReadSample16Add", rdram, ctx, runtime);
    }

    void sceSynthesizerReadSample8(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerReadSample8", rdram, ctx, runtime);
    }

    void sceSynthesizerReadSample8Add(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerReadSample8Add", rdram, ctx, runtime);
    }

    void sceSynthesizerResetPart(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerResetPart", rdram, ctx, runtime);
    }

    void sceSynthesizerRestorDma(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerRestorDma", rdram, ctx, runtime);
    }

    void sceSynthesizerSelectPatch(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerSelectPatch", rdram, ctx, runtime);
    }

    void sceSynthesizerSendShortMessage(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerSendShortMessage", rdram, ctx, runtime);
    }

    void sceSynthesizerSetMasterVolume(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerSetMasterVolume", rdram, ctx, runtime);
    }

    void sceSynthesizerSetRVoice(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerSetRVoice", rdram, ctx, runtime);
    }

    void sceSynthesizerSetupDma(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerSetupDma", rdram, ctx, runtime);
    }

    void sceSynthesizerSetupLfo(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerSetupLfo", rdram, ctx, runtime);
    }

    void sceSynthesizerSetupMidiModuration(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerSetupMidiModuration", rdram, ctx, runtime);
    }

    void sceSynthesizerSetupMidiPanpot(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerSetupMidiPanpot", rdram, ctx, runtime);
    }

    void sceSynthesizerSetupNewNoise(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerSetupNewNoise", rdram, ctx, runtime);
    }

    void sceSynthesizerSetupReleaseEnv(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerSetupReleaseEnv", rdram, ctx, runtime);
    }

    void sceSynthesizerSetuptEnv(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerSetuptEnv", rdram, ctx, runtime);
    }

    void sceSynthesizerSetupTruncateTvaEnv(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerSetupTruncateTvaEnv", rdram, ctx, runtime);
    }

    void sceSynthesizerSetupTruncateTvfPitchEnv(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerSetupTruncateTvfPitchEnv", rdram, ctx, runtime);
    }

    void sceSynthesizerTonegenerator(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerTonegenerator", rdram, ctx, runtime);
    }

    void sceSynthesizerTransposeMatrix(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerTransposeMatrix", rdram, ctx, runtime);
    }

    void sceSynthesizerTvfProcI(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerTvfProcI", rdram, ctx, runtime);
    }

    void sceSynthesizerTvfProcNI(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerTvfProcNI", rdram, ctx, runtime);
    }

    void sceSynthesizerWaitDmaFromSPR(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerWaitDmaFromSPR", rdram, ctx, runtime);
    }

    void sceSynthesizerWaitDmaToSPR(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthesizerWaitDmaToSPR", rdram, ctx, runtime);
    }

    void sceSynthsizerGetDrumPatch(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthsizerGetDrumPatch", rdram, ctx, runtime);
    }

    void sceSynthsizerGetMeloPatch(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthsizerGetMeloPatch", rdram, ctx, runtime);
    }

    void sceSynthsizerLfoNoise(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthsizerLfoNoise", rdram, ctx, runtime);
    }

    void sceSynthSizerLfoTriangle(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        TODO_NAMED("sceSynthSizerLfoTriangle", rdram, ctx, runtime);
    }
}
