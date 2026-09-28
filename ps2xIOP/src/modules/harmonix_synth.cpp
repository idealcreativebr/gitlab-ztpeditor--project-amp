#include "module_factories.h"

#include <array>
#include <cstdlib>
#include <cstdint>
#include <chrono>
#include <mutex>
#include <sstream>
#include <stdexcept>
#include <utility>
#include <vector>

// Harmonix "synth" (SYNTH_S.IRX) and "softFX" (SOFTFX_S.IRX) as shipped with Amplitude.
// Neither module exports a library, so these RPC services are their whole interface.
// Synth protocol, from the module code:
//   'd' init: {u32 sampleStatusAddr, u32 effectStatusAddr, u8 flag}. Init runs SPU2 setup, which
//       applies the effect settings and flags the effect status.
//   'i' sample upload: {u16 bank, u16 pad, u32 offset} + sample data, sent to SPU2 with
//       sceSdVoiceTrans. Its completion callback flags the sample status.
//   'n' MIDI events: u32 words {status, data1, data2, delta}. Control changes 0x4B (effect type),
//       0x4E (delay) and 0x4F (feedback) on channel 1 or 2 wake a helper thread that applies the
//       effect with sceSdSetEffectAttr and flags the effect status.
//   't' SPU2 init: flags the effect status when done.
//   'q' batch: records {u32 command, u32 length, u8 payload[length]}, dispatched recursively.
// The module tick acknowledges a flagged status by DMAing 16 zero bytes to that EE address. The
// game sets the first word to 1 before sending the work and polls until it reads 0 again.
// softFX uses the same batch format under 'l'.
// This service owns the acknowledgement handshake, which is boot-critical (fix #33). The sound
// itself is made on the runtime side, where the mixer lives: every request is also forwarded
// verbatim through IopHost::audioCommand, and ps2_harmonix_synth.cpp does its own parse.
namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint32_t kStatusAckBytes = 16u;
        // SOFTFX_S.IRX's stream ring, as the module builds it (`sub_2BF4`: `sub_3270(ring, 61440)`),
        // and the rate it drains at: 1024 bytes per SPU2 interrupt (`sub_1F4C`), i.e. `.str` is
        // 48 kHz 16-bit STEREO, block-interleaved - 192,000 bytes a second (§4 #146; #119's
        // "22050 mono" was wrong, and pacing the guest at 44,100 B/s starved the narration).
        constexpr uint32_t kSoftFxRingBytes = 61440u;
        constexpr double kStreamBytesPerSecond = 192000.0;
        constexpr uint32_t kSoftFxStream = 'i';
        constexpr uint32_t kMaxBatchDepth = 8u;
        constexpr uint32_t kMaxPayloadBytes = 0x00400000u;

        constexpr uint32_t kCommandInit = 'd';
        constexpr uint32_t kSynthSampleUpload = 'i';
        constexpr uint32_t kSynthMidiEvents = 'n';
        constexpr uint32_t kSynthSpu2Init = 't';
        constexpr uint32_t kSynthBatch = 'q';
        constexpr uint32_t kSoftFxBatch = 'l';

        constexpr uint32_t kFirstCommand = 'd';
        constexpr uint32_t kCommandSlots = 't' - 'd' + 1u;

        class HarmonixSynthService final : public IopService
        {
        public:
            HarmonixSynthService(IopHost &host, HarmonixSynthBindings bindings)
                : m_host(host), m_bindings(std::move(bindings)), m_sids{m_bindings.synthSid, m_bindings.softFxSid}
            {
            }

            [[nodiscard]] std::string_view name() const override
            {
                return m_bindings.serviceName;
            }

            [[nodiscard]] std::span<const uint32_t> sids() const override
            {
                return m_sids;
            }

            void reset() override
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                // The status-block addresses describe the guest's memory, not our state: the game
                // registers them once, in the synth 'd' init, and never sends them again. Clearing
                // them on an internal reset left every later acknowledgement writing to address 0.
                m_acknowledgements = 0u;
                m_sampleBytes = 0u;
                m_synthCommands.fill(0u);
                m_softFxCommands.fill(0u);
            }

            [[nodiscard]] RpcResult handleRpc(const RpcRequest &request) override
            {
                RpcResult result;
                if (request.sid != m_bindings.synthSid && request.sid != m_bindings.softFxSid)
                {
                    return result;
                }
                result.handled = true;
                result.resultAddress = request.receive.address;
                if (request.receive.address != 0u && request.receive.size != 0u)
                {
                    (void)m_host.zeroGuest(request.receive.address, request.receive.size);
                }

                std::vector<uint8_t> payload;
                if (request.send.address != 0u && request.send.size != 0u && request.send.size <= kMaxPayloadBytes)
                {
                    payload.resize(request.send.size);
                    if (!m_host.readGuest(request.send.address, payload.data(), payload.size()))
                    {
                        payload.clear();
                    }
                }

                {
                    std::lock_guard<std::mutex> lock(m_mutex);
                    if (request.sid == m_bindings.synthSid)
                    {
                        handleSynth(request.function, payload.data(), static_cast<uint32_t>(payload.size()), 0u);
                    }
                    else
                    {
                        handleSoftFx(request.function, payload.data(), static_cast<uint32_t>(payload.size()), 0u);
                    }
                    // Stand-in for SOFTFX_S.IRX's periodic tick (`sub_3394`): any RPC to either
                    // service - the synth's come every frame - pays a grant that is owed.
                    softFxTick();
                }
                // The synthesiser reads the same bytes from the guest itself; it is deliberately
                // downstream of the handshake above, so a change there can never stall the boot.
                // PS2X_SYNTH_OFF=1 removes the forward entirely, so a boot can be A/B'd against
                // the pre-synth behaviour on one binary.
                if (!m_synthOff)
                    m_host.audioCommand(request.sid, request.function, request.send, request.receive);
                return result;
            }

            void appendDebugMetrics(std::vector<DebugMetric> &metrics) const override
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                metrics.push_back({"sample_status_address", m_sampleStatusAddress, true});
                metrics.push_back({"effect_status_address", m_effectStatusAddress, true});
                metrics.push_back({"softfx_status_address", m_softFxStatusAddress, true});
                metrics.push_back({"softfx_credits", m_softFxCredits, false});
                metrics.push_back({"softfx_credit_bytes", m_softFxCreditBytes, false});
                metrics.push_back({"acknowledgements", m_acknowledgements, false});
                metrics.push_back({"sample_upload_bytes", m_sampleBytes, false});
                for (uint32_t slot = 0u; slot < kCommandSlots; ++slot)
                {
                    const char command = static_cast<char>(kFirstCommand + slot);
                    if (m_synthCommands[slot] != 0u)
                        metrics.push_back({std::string("synth_") + command, m_synthCommands[slot], false});
                    if (m_softFxCommands[slot] != 0u)
                        metrics.push_back({std::string("softfx_") + command, m_softFxCommands[slot], false});
                }
            }

        private:
            static uint32_t readU32(const uint8_t *data, uint32_t size, uint32_t offset)
            {
                if (!data || offset > size || size - offset < 4u)
                    return 0u;
                return static_cast<uint32_t>(data[offset]) | (static_cast<uint32_t>(data[offset + 1u]) << 8u) |
                       (static_cast<uint32_t>(data[offset + 2u]) << 16u) | (static_cast<uint32_t>(data[offset + 3u]) << 24u);
            }

            void count(std::array<uint64_t, kCommandSlots> &counters, const char *module, uint32_t command, uint32_t size)
            {
                if (command < kFirstCommand || command - kFirstCommand >= kCommandSlots)
                {
                    std::ostringstream message;
                    message << "Harmonix " << module << ": unknown command 0x" << std::hex << command;
                    m_host.log(LogLevel::Warning, message.str());
                    return;
                }
                if (counters[command - kFirstCommand]++ == 0u)
                {
                    std::ostringstream message;
                    message << "Harmonix " << module << ": first '" << static_cast<char>(command) << "' command (" << size << " bytes)";
                    m_host.log(LogLevel::Info, message.str());
                }
            }

            static bool containsEffectChange(const uint8_t *data, uint32_t size)
            {
                for (uint32_t offset = 0u; offset + 4u <= size; offset += 4u)
                {
                    const uint32_t event = readU32(data, size, offset);
                    const uint32_t status = event & 0xFFu;
                    const uint32_t controller = (event >> 8u) & 0xFFu;
                    const uint32_t channel = status & 0x0Fu;
                    const bool effectBus = channel == 1u || channel == 2u;
                    const bool appliesEffect = controller == 0x4Bu || controller == 0x4Eu || controller == 0x4Fu;
                    if ((status & 0xF0u) == 0xB0u && effectBus && appliesEffect)
                        return true;
                }
                return false;
            }

            void acknowledge(uint32_t statusAddress)
            {
                if (statusAddress != 0u && m_host.zeroGuest(statusAddress, kStatusAckBytes))
                    ++m_acknowledgements;
            }

            // SOFTFX_S.IRX does NOT acknowledge by zeroing the way SYNTH_S.IRX does - it DMAs a
            // 16-byte block whose FIRST WORD IS A BYTE CREDIT, and the EE reads that word as
            // "how much stream data may I hand you now" (AMPLITUDE_RECOMP.md 4 #118).
            //
            //   sub_3344(self, eeAddr)  { self[40] = eeAddr; sub_32B0(1, eeAddr); }   // init: grant 1
            //   sub_3394(self)          { if (self[44]) { n = freeSpace(); if (n > 0) sub_32B0(n, self[40]); } }
            //   sub_32B0(value, eeAddr) { u32 buf[16] = {0}; buf[0] = value; sceSifSetDma(buf -> eeAddr, 16); }
            //
            // With no credit the EE's stream pump early-returns before it ever reads, so the
            // narration stream never advances, `Eof()` is never true and Basic Training's
            // `wait_stream` blocks forever (§4 #116, #117).
            //
            // THE CREDIT IS THE RING'S FREE SPACE, GRANTED ONCE PER SUBMIT (session 16, §4 #144).
            // From the module:
            //   sub_3368 (stream write):  sub_30B0(write into ring); self[44] = 1;   // grant owed
            //   sub_3394 (module tick):   if (self[44] && (n = sub_31D0()) > 0) { grant(n); self[44] = 0; }
            //   sub_31D0 = capacity - (used + pending);  capacity = 61440
            // So a grant is ABSOLUTE (how much may be in flight), not an increment, and it is
            // withheld - not written as 0 - while the ring is full. #119's version granted
            // "elapsed time x rate" on every command instead; when commands arrived back to back
            // (end-of-stream + two 16 KB chunks inside one frame, once the EE ran at 40-60 fps)
            // the later grants wrote 0 over the credit, the EE never submitted again, and Basic
            // Training stalled on its second message for good.
            //
            // The ring is modelled by its fill level alone: data adds, the wall clock drains it at
            // playback rate. We have no periodic tick, so every RPC to this service (the synth's
            // arrive every frame) stands in for one.
            // Drains by the GUEST's clock when the host has one (4 #150): at full speed that is real
            // time, and it keeps a run deterministic per guest frame. Draining by the wall clock
            // made the game's stream progress - which it sequences on - depend on host scheduling,
            // and attract mode stopped repeating tick for tick (two identical runs: 1,486 of 1,678
            // ticks differed).
            void drainSoftFxRing()
            {
                const uint64_t guestUs = m_host.guestTimeMicroseconds();
                if (guestUs != 0u || m_softFxGuestClock != 0u)
                {
                    if (m_softFxGuestClockValid && guestUs >= m_softFxGuestClock)
                    {
                        const double seconds = static_cast<double>(guestUs - m_softFxGuestClock) * 1e-6;
                        m_softFxRingUsed = std::max(0.0, m_softFxRingUsed - seconds * kStreamBytesPerSecond);
                    }
                    m_softFxGuestClock = guestUs;
                    m_softFxGuestClockValid = true;
                    return;
                }
                const auto now = std::chrono::steady_clock::now();
                if (m_softFxRingClock.time_since_epoch().count() != 0)
                {
                    const double seconds = std::chrono::duration<double>(now - m_softFxRingClock).count();
                    m_softFxRingUsed -= seconds * kStreamBytesPerSecond;
                    if (m_softFxRingUsed < 0.0)
                        m_softFxRingUsed = 0.0;
                }
                m_softFxRingClock = now;
            }

            void softFxStreamWrite(uint32_t bytes)
            {
                drainSoftFxRing();
                m_softFxRingUsed += static_cast<double>(bytes);
                if (m_softFxRingUsed > static_cast<double>(kSoftFxRingBytes))
                    m_softFxRingUsed = static_cast<double>(kSoftFxRingBytes);
                m_softFxGrantOwed = true;
            }

            void softFxTick()
            {
                if (!m_softFxGrantOwed)
                    return;
                drainSoftFxRing();
                const double free = static_cast<double>(kSoftFxRingBytes) - m_softFxRingUsed;
                if (free < 1.0)
                    return; // full: the grant stays owed until playback frees some space
                grantSoftFxCredit(static_cast<uint32_t>(free));
                m_softFxGrantOwed = false;
            }

            void grantSoftFxCredit(uint32_t bytes)
            {
                if (m_softFxStatusAddress == 0u)
                    return;
                uint8_t block[kStatusAckBytes]{};
                block[0] = static_cast<uint8_t>(bytes & 0xFFu);
                block[1] = static_cast<uint8_t>((bytes >> 8) & 0xFFu);
                block[2] = static_cast<uint8_t>((bytes >> 16) & 0xFFu);
                block[3] = static_cast<uint8_t>((bytes >> 24) & 0xFFu);
                if (m_host.writeGuest(m_softFxStatusAddress, block, sizeof(block)))
                {
                    ++m_softFxCredits;
                    m_softFxCreditBytes = bytes;
                }
            }

            void forEachBatchRecord(const uint8_t *data, uint32_t size, uint32_t depth, bool synth)
            {
                uint32_t offset = 0u;
                while (offset <= size && size - offset >= 8u)
                {
                    const uint32_t command = readU32(data, size, offset);
                    const uint32_t length = readU32(data, size, offset + 4u);
                    const uint32_t payloadOffset = offset + 8u;
                    if (length > size - payloadOffset)
                        break;
                    if (synth)
                        handleSynth(command, data + payloadOffset, length, depth + 1u);
                    else
                        handleSoftFx(command, data + payloadOffset, length, depth + 1u);
                    offset = payloadOffset + length;
                }
            }

            void handleSynth(uint32_t command, const uint8_t *data, uint32_t size, uint32_t depth)
            {
                count(m_synthCommands, "synth", command, size);
                switch (command)
                {
                case kCommandInit:
                    m_sampleStatusAddress = readU32(data, size, 0u);
                    m_effectStatusAddress = readU32(data, size, 4u);
                    acknowledge(m_effectStatusAddress);
                    break;
                case kSynthSampleUpload:
                    m_sampleBytes += (size > 8u) ? size - 8u : 0u;
                    acknowledge(m_sampleStatusAddress);
                    break;
                case kSynthMidiEvents:
                    if (containsEffectChange(data, size))
                        acknowledge(m_effectStatusAddress);
                    break;
                case kSynthSpu2Init:
                    acknowledge(m_effectStatusAddress);
                    break;
                case kSynthBatch:
                    if (depth < kMaxBatchDepth)
                        forEachBatchRecord(data, size, depth, true);
                    break;
                default:
                    break;
                }
            }

            void handleSoftFx(uint32_t command, const uint8_t *data, uint32_t size, uint32_t depth)
            {
                count(m_softFxCommands, "softFX", command, size);
                switch (command)
                {
                case kCommandInit:
                    m_softFxStatusAddress = readU32(data, size, 4u);
                    // The real module grants a credit of 1 the instant it learns the address
                    // (`sub_3344`). Without this the EE never makes its first read.
                    m_softFxRingUsed = 0.0;
                    m_softFxRingClock = {};
                    m_softFxGuestClockValid = false;
                    m_softFxGrantOwed = false;
                    grantSoftFxCredit(1u);
                    break;
                case kSoftFxStream:
                    // Data, or `size == 0` = end of stream (`sub_1E78`); both owe a grant. The EE
                    // zeroes the credit word itself the moment it submits (`sub_24BD90`), so
                    // without this grant it could never submit again.
                    softFxStreamWrite(size);
                    break;
                case kSoftFxBatch:
                    if (depth < kMaxBatchDepth)
                        forEachBatchRecord(data, size, depth, false);
                    break;
                default:
                    break;
                }
                // The grant itself is made once per RPC, after every record in it (softFxTick,
                // from handleRpc) - granting per record is how a burst ended on a 0.
            }

            IopHost &m_host;
            const bool m_synthOff = []()
            {
                const char *value = std::getenv("PS2X_SYNTH_OFF");
                return value != nullptr && *value != 0 && *value != '0';
            }();
            HarmonixSynthBindings m_bindings;
            std::array<uint32_t, 2> m_sids;
            mutable std::mutex m_mutex;
            uint32_t m_sampleStatusAddress = 0u;
            uint32_t m_effectStatusAddress = 0u;
            uint32_t m_softFxStatusAddress = 0u;
            uint64_t m_softFxCredits = 0u;
            uint32_t m_softFxCreditBytes = 0u;
            double m_softFxRingUsed = 0.0;                          // bytes in the modelled ring
            std::chrono::steady_clock::time_point m_softFxRingClock{};
            uint64_t m_softFxGuestClock = 0u;                       // guest us at the last drain
            bool m_softFxGuestClockValid = false;
            bool m_softFxGrantOwed = false;                         // the module's self[44]
            uint64_t m_acknowledgements = 0u;
            uint64_t m_sampleBytes = 0u;
            std::array<uint64_t, kCommandSlots> m_synthCommands{};
            std::array<uint64_t, kCommandSlots> m_softFxCommands{};
        };
    }

    std::unique_ptr<IopService> createHarmonixSynthService(IopHost &host, HarmonixSynthBindings bindings)
    {
        if (bindings.serviceName.empty() || bindings.synthSid == 0u || bindings.softFxSid == 0u ||
            bindings.synthSid == bindings.softFxSid)
        {
            throw std::invalid_argument("invalid Harmonix synth bindings");
        }
        return std::make_unique<HarmonixSynthService>(host, std::move(bindings));
    }
}
