#include "../iop_service.h"
#include "ps2x/iop/host_mtap.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <span>

// Sony's multitap manager, MTAPMAN.IRX, as a service (session 28) - see ps2x/iop/host_mtap.h.
//
// libmtap 3.0 binds five SIF RPC servers and calls function 1 on each with one 128-byte buffer
// (send = receive): word 0 = the port in, word 1 = the result out.
//   0x80000901 PortOpen       1 = opened
//   0x80000902 PortClose      1 = closed
//   0x80000903 GetConnection  1 = a multitap is in that port
//   0x80000904 (unused by Amplitude)
//   0x80000905 GetModVersion  major << 8 | minor; libmtap wants major 3
// Without the service every call came back 0: no multitap, two players at most.
namespace ps2x::mtap
{
    namespace
    {
        std::atomic<bool> g_present[2] = {false, false};
        std::atomic<bool> g_gameSees[2] = {false, false};
    }

    void setPresent(int port, bool on)
    {
        if (port >= 0 && port < 2)
            g_present[port].store(on, std::memory_order_relaxed);
    }

    bool present(int port)
    {
        return port >= 0 && port < 2 && g_present[port].load(std::memory_order_relaxed);
    }

    bool gameSees(int port)
    {
        return port >= 0 && port < 2 && g_gameSees[port].load(std::memory_order_relaxed);
    }
}

namespace ps2x::iop::detail
{
    namespace
    {
        bool mtapLog()
        {
            static const bool s_on = []()
            {
                const char *value = std::getenv("PS2X_MTAP_LOG");
                return value != nullptr && *value != 0 && *value != '0';
            }();
            return s_on;
        }

        class MtapService final : public IopService
        {
        public:
            explicit MtapService(IopHost &host) : m_host(host) {}

            [[nodiscard]] std::string_view name() const override { return "MTAPMAN"; }
            [[nodiscard]] std::span<const uint32_t> sids() const override { return m_sids; }
            void reset() override
            {
                ps2x::mtap::g_gameSees[0].store(false, std::memory_order_relaxed);
                ps2x::mtap::g_gameSees[1].store(false, std::memory_order_relaxed);
            }

            [[nodiscard]] RpcResult handleRpc(const RpcRequest &request) override
            {
                RpcResult response{};
                response.handled = true;
                response.resultAddress = request.receive.address;

                std::array<uint8_t, 128> buf{};
                if (request.send.address != 0u)
                    (void)m_host.readGuest(request.send.address, buf.data(), std::min<size_t>(buf.size(), request.send.size));
                int32_t port = 0;
                std::memcpy(&port, buf.data(), 4);
                int32_t result = 0;
                switch (request.sid)
                {
                case 0x80000901u: // PortOpen
                case 0x80000902u: // PortClose
                    result = port >= 0 && port < 4 ? 1 : 0;
                    break;
                case 0x80000903u: // GetConnection
                {
                    const bool on = ps2x::mtap::present(port);
                    if (port >= 0 && port < 2)
                    {
                        const bool before = ps2x::mtap::g_gameSees[port].exchange(on, std::memory_order_relaxed);
                        if (before != on)
                            std::fprintf(stderr, "[mtap] the game sees %s multitap in port %d\n", on ? "a" : "no",
                                         port + 1);
                    }
                    result = on ? 1 : 0;
                    break;
                }
                case 0x80000905u: // GetModVersion
                    result = 0x0302;
                    break;
                default:
                    result = 0;
                    break;
                }
                if (mtapLog())
                    std::fprintf(stderr, "[mtap] sid 0x%08X port %d -> %d\n", request.sid, port, result);
                std::memcpy(buf.data() + 4, &result, 4);
                if (request.receive.address != 0u && request.receive.size != 0u)
                    (void)m_host.writeGuest(request.receive.address, buf.data(), std::min<size_t>(buf.size(), request.receive.size));
                return response;
            }

        private:
            IopHost &m_host;
            const std::array<uint32_t, 5> m_sids = {0x80000901u, 0x80000902u, 0x80000903u, 0x80000904u, 0x80000905u};
        };
    }

    std::unique_ptr<IopService> createMtapService(IopHost &host)
    {
        return std::make_unique<MtapService>(host);
    }
}
