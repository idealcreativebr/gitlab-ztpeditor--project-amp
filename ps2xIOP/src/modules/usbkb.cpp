#include "../iop_service.h"
#include "ps2x/iop/host_usbkb.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <span>

// Sony's USB keyboard driver, USBKB.IRX 1.03 ("PsIIusbkb 2600"), as a service (session 19,
// AMPLITUDE_RECOMP.md 4 #169). Amplitude links libusbkb (0x310618..) and reads keyboard 0 every
// frame once GetInfo reports one connected; its on-screen keyboard (KeyboardPanel) then takes
// characters, Backspace/Delete, the arrows and Enter straight from it, as on a PS2 with a USB
// keyboard plugged in. Without this service the RPC went unanswered and the game saw none.
//
// SIF RPC server 0x80000211; every function works in place on the request buffer (the IRX's
// handlers edit what the EE sent and return it), byte 0 = keyboard number:
//   1 GetInfo    [0] max keyboards, [1] connected count, [2 + n] keyboard n connected (144 bytes)
//   2 Read       [0] LED state, [1] report length (0 = nothing new), [2..] the report (80 bytes)
//   3 Location   7 bytes of USB port path
//   4 SetLEDs    [1] LED state in, echoed back
//   5 LEDMode    [1] 0 manual, 1 auto (Caps toggles), 2 auto (Caps with Shift); echoed back
//   6 ClearRbuf  drops queued reports
// The IRX keeps 3 reports per keyboard and drops the oldest; this keeps more (the host samples
// once per host frame, the game reads once per game frame). LEDs in auto mode follow the PC's own
// lock keys instead of toggling on key presses, so the two cannot disagree.
namespace ps2x::usbkb
{
    namespace
    {
        std::mutex g_mutex;
        std::deque<std::array<uint8_t, 8>> g_reports;
        uint8_t g_hostLocks = 0u;
    }

    void pushReport(const uint8_t report[8])
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        std::array<uint8_t, 8> r{};
        std::memcpy(r.data(), report, 8);
        g_reports.push_back(r);
        while (g_reports.size() > 32u)
            g_reports.pop_front();
    }

    void setHostLocks(uint8_t locks)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_hostLocks = locks;
    }

    bool enabled()
    {
        static const bool s_on = []()
        {
            const char *value = std::getenv("PS2X_USBKB");
            return !(value != nullptr && value[0] == '0' && value[1] == 0);
        }();
        return s_on;
    }

    // Used by the service below.
    bool popReport(std::array<uint8_t, 8> &out, uint8_t &locks)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        locks = g_hostLocks;
        if (g_reports.empty())
            return false;
        out = g_reports.front();
        g_reports.pop_front();
        return true;
    }

    void clearReports()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_reports.clear();
    }
}

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint32_t kUsbKbSid = 0x80000211u;
        constexpr uint8_t kMaxKeyboards = 2u; // the IRX's default ("keybd=" argument)

        bool usbkbLog()
        {
            static const bool s_on = []()
            {
                const char *value = std::getenv("PS2X_USBKB_LOG");
                return value != nullptr && *value != 0 && *value != '0';
            }();
            return s_on;
        }

        class UsbKbService final : public IopService
        {
        public:
            explicit UsbKbService(IopHost &host) : m_host(host) {}

            [[nodiscard]] std::string_view name() const override { return "USBKB"; }
            [[nodiscard]] std::span<const uint32_t> sids() const override { return m_sids; }
            void reset() override
            {
                m_manualLeds = 0u;
                m_ledMode = 0u;
                ps2x::usbkb::clearReports();
            }

            [[nodiscard]] RpcResult handleRpc(const RpcRequest &request) override
            {
                RpcResult response{};
                response.handled = true;
                response.resultAddress = request.receive.address;

                // The IRX edits the request in place: start from what the EE sent.
                std::array<uint8_t, 256> buf{};
                if (request.send.address != 0u)
                    (void)m_host.readGuest(request.send.address, buf.data(),
                                           std::min<size_t>(buf.size(), request.send.size));
                const bool connected = ps2x::usbkb::enabled();
                const uint8_t number = buf[0];
                const bool valid = connected && number == 0u; // one keyboard, number 0

                switch (request.function)
                {
                case 1u: // GetInfo
                    buf[0] = kMaxKeyboards;
                    buf[1] = connected ? 1u : 0u;
                    for (uint8_t n = 0; n < kMaxKeyboards; ++n)
                        buf[2u + n] = (connected && n == 0u) ? 1u : 0u;
                    break;
                case 2u: // Read
                {
                    if (!valid)
                    {
                        buf[1] = 0xFFu; // "not connected" / illegal number
                        break;
                    }
                    std::array<uint8_t, 8> report{};
                    uint8_t locks = 0u;
                    const bool fresh = ps2x::usbkb::popReport(report, locks);
                    buf[0] = leds(locks);
                    buf[1] = fresh ? 8u : 0u;
                    for (size_t i = 0; i < 8u; ++i)
                        buf[2u + i] = fresh ? report[i] : 0u;
                    if (fresh && usbkbLog())
                        std::fprintf(stderr, "[usbkb] read led=%02X report=%02X %02X %02X %02X %02X %02X %02X %02X\n",
                                     buf[0], report[0], report[1], report[2], report[3], report[4], report[5],
                                     report[6], report[7]);
                    break;
                }
                case 3u: // GetLocation: port 1
                    std::memset(buf.data(), 0, 8u);
                    if (valid)
                        buf[0] = 1u;
                    break;
                case 4u: // SetLEDStatus
                    if (valid)
                        m_manualLeds = buf[1];
                    else
                        buf[1] = static_cast<uint8_t>(~buf[1]);
                    break;
                case 5u: // SetLEDMode
                    if (valid)
                        m_ledMode = buf[1];
                    else
                        buf[1] = static_cast<uint8_t>(~buf[1]);
                    break;
                case 6u: // ClearRbuf
                    if (valid)
                        ps2x::usbkb::clearReports();
                    break;
                default:
                    std::fprintf(stderr, "[usbkb] illegal function %u from EE\n", request.function);
                    break;
                }
                if (usbkbLog() && request.function != 2u)
                    std::fprintf(stderr, "[usbkb] fn %u kb %u -> %02X %02X %02X %02X\n", request.function, number,
                                 buf[0], buf[1], buf[2], buf[3]);
                if (request.receive.address != 0u && request.receive.size != 0u)
                    (void)m_host.writeGuest(request.receive.address, buf.data(),
                                            std::min<size_t>(buf.size(), request.receive.size));
                return response;
            }

        private:
            uint8_t leds(uint8_t hostLocks) const
            {
                // Auto modes: the PC's lock keys (bit 0 Num, 1 Caps, 2 Scroll - the HID LED order).
                return m_ledMode != 0u ? static_cast<uint8_t>(hostLocks & 7u) : m_manualLeds;
            }

            IopHost &m_host;
            uint8_t m_manualLeds = 0u;
            uint8_t m_ledMode = 0u;
            const std::array<uint32_t, 1> m_sids = {kUsbKbSid};
        };
    }

    std::unique_ptr<IopService> createUsbKbService(IopHost &host)
    {
        return std::make_unique<UsbKbService>(host);
    }
}
