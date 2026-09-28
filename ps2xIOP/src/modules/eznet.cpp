#include "../iop_service.h"
#include "ps2x/iop/host_net.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <span>
#include <string>
#include <vector>

// Sony's "ezNetCnf" / "ezNetCtl" sample network libraries (EZNCNF_S.IRX, EZNCTL_S.IRX), as
// Amplitude's online mode uses them (session 18, AMPLITUDE_RECOMP.md 4 #167):
//
//   ezNetCnf lists the network configurations on the memory card ("Your Network Configuration"
//   file) and loads one; ezNetCtl takes that configuration, brings the adaptor up, reports its
//   status and resolves host names. A recompiled game has no adaptor and needs no file: the host
//   PC is already online. So the list holds one built-in configuration, loading it produces the
//   few fields the game inspects (an SCE Ethernet adaptor), the link is up and connected at once,
//   and DNS goes through ps2x::net - by default PS Rewired's server, which answers the game's
//   original server names.
//
// Buffers, from the EE side (libeznetcnf / libezctl in the game, 0x26C648-0x26CD60):
//   ezNetCnf fn 1: send/receive 304 bytes {u32 listAddress, u32 flags, 8 pad, char path[256]};
//                  the list goes straight to EE memory; receive word 0 = entry count.
//                  List: {i32 count, i32 defaultNumber, 40 bytes} then 104-byte entries
//                  {i32 status, i32 reserved, char combination[32], char name1[32], char name2[32]}.
//   ezNetCnf fn 2: {u32 destAddress, ..., char path[256] at 0x10, char combination[] at 0x110};
//                  writes the 4928-byte configuration to destAddress; receive word 0 = result.
//   ezNetCtl fn 0: receive word 0 = where the EE should DMA the configuration (then fn 1).
//            fn 3: 272-byte status {i32 result, i32 error, i32 link, i32 state, char text[...]}.
//            fn 5: up, fn 6: down (one word each).
//            fn 7: 256 bytes, a host name in, its dotted address out (empty = failed).
namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint32_t kEzNetCnfSid = 0x75499128u;
        constexpr uint32_t kEzNetCtlSid = 0x75488909u;

        constexpr uint32_t kConfigBytes = 4928u;
        constexpr uint32_t kVendorOffset = 0xE00u;   // "SCE": the official Network Adaptor -> dev9 + smap
        constexpr uint32_t kTypeOffset = 0x1300u;    // 2 = PPP
        constexpr uint32_t kIfTypeOffset = 0x130Cu;  // 2 = modem
        constexpr uint32_t kPppoeOffset = 0x1325u;

        constexpr int32_t kStateConnected = 3;
        constexpr int32_t kLinkValid = 1;

        bool netLog()
        {
            static const bool s_on = []()
            {
                const char *value = std::getenv("PS2X_NET_LOG");
                return value != nullptr && *value != 0 && *value != '0';
            }();
            return s_on;
        }

        void copyString(char *dst, size_t size, const std::string &src)
        {
            std::memset(dst, 0, size);
            std::memcpy(dst, src.data(), std::min(size - 1u, src.size()));
        }

        class EzNetService final : public IopService
        {
        public:
            explicit EzNetService(IopHost &host) : m_host(host) {}

            [[nodiscard]] std::string_view name() const override { return "EZNET"; }
            [[nodiscard]] std::span<const uint32_t> sids() const override { return m_sids; }
            void reset() override { m_configAddress = 0u; }

            [[nodiscard]] RpcResult handleRpc(const RpcRequest &request) override
            {
                RpcResult response{};
                response.handled = true;
                response.resultAddress = request.receive.address;
                if (request.sid == kEzNetCnfSid)
                    handleCnf(request);
                else
                    handleCtl(request);
                return response;
            }

        private:
            void writeWord(const GuestBuffer &receive, int32_t value)
            {
                if (receive.address != 0u && receive.size >= sizeof(value))
                    (void)m_host.writeGuest(receive.address, &value, sizeof(value));
            }

            void handleCnf(const RpcRequest &request)
            {
                std::array<uint8_t, 304> send{};
                if (request.send.address != 0u)
                    (void)m_host.readGuest(request.send.address, send.data(),
                                           std::min<size_t>(send.size(), request.send.size));
                uint32_t target = 0;
                std::memcpy(&target, send.data(), sizeof(target));

                if (request.function == 1u) // the configuration list
                {
                    std::array<uint8_t, 48 + 104> list{};
                    const int32_t count = 1, defaultNumber = 1;
                    std::memcpy(list.data() + 0, &count, 4);
                    std::memcpy(list.data() + 4, &defaultNumber, 4);
                    uint8_t *entry = list.data() + 48;
                    const int32_t status = 0;
                    std::memcpy(entry, &status, 4);
                    copyString(reinterpret_cast<char *>(entry + 8), 32, "Combination1");
                    copyString(reinterpret_cast<char *>(entry + 40), 32, "PS Rewired");
                    copyString(reinterpret_cast<char *>(entry + 72), 32, "PC network adapter");
                    if (target != 0u)
                        (void)m_host.writeGuest(target, list.data(), list.size());
                    writeWord(request.receive, count);
                    if (netLog())
                        std::fprintf(stderr, "[eznetcnf] list -> 1 built-in configuration at 0x%08X\n", target);
                    return;
                }
                if (request.function == 2u) // load a configuration
                {
                    std::vector<uint8_t> config(kConfigBytes, 0u);
                    std::memcpy(config.data() + kVendorOffset, "SCE", 3);
                    copyString(reinterpret_cast<char *>(config.data() + kVendorOffset + 4), 60, "Ethernet (Network Adaptor)");
                    const int32_t ethernet = 1;
                    std::memcpy(config.data() + kTypeOffset, &ethernet, 4);
                    std::memcpy(config.data() + kIfTypeOffset, &ethernet, 4);
                    config[kPppoeOffset] = 0u;
                    if (target != 0u)
                        (void)m_host.writeGuest(target, config.data(), config.size());
                    writeWord(request.receive, 0);
                    if (netLog())
                        std::fprintf(stderr, "[eznetcnf] load \"%s\" -> built-in Ethernet configuration\n",
                                     reinterpret_cast<const char *>(send.data() + 0x110));
                    return;
                }
                writeWord(request.receive, 0);
            }

            void handleCtl(const RpcRequest &request)
            {
                switch (request.function)
                {
                case 0u: // where the EE DMAs the configuration
                    if (m_configAddress == 0u)
                        m_configAddress = m_host.allocateGuest(kConfigBytes + 64u, 64u);
                    writeWord(request.receive, static_cast<int32_t>(m_configAddress));
                    return;
                case 3u: // status
                {
                    std::array<uint8_t, 272> status{};
                    const int32_t words[4] = {0, 0, kLinkValid, kStateConnected};
                    std::memcpy(status.data(), words, sizeof(words));
                    copyString(reinterpret_cast<char *>(status.data() + 16), 256, ps2x::net::localIpv4());
                    if (request.receive.address != 0u)
                        (void)m_host.writeGuest(request.receive.address, status.data(),
                                                std::min<size_t>(status.size(), request.receive.size));
                    return;
                }
                case 7u: // DNS
                {
                    std::array<char, 256> name{};
                    if (request.send.address != 0u)
                        (void)m_host.readGuest(request.send.address, name.data(), name.size() - 1u);
                    const std::string address = ps2x::net::resolveToString(name.data());
                    std::array<char, 256> reply{};
                    copyString(reply.data(), reply.size(), address);
                    if (request.receive.address != 0u)
                        (void)m_host.writeGuest(request.receive.address, reply.data(),
                                                std::min<size_t>(reply.size(), request.receive.size));
                    std::fprintf(stderr, "[eznetctl] DNS %s -> %s\n", name.data(),
                                 address.empty() ? "(failed)" : address.c_str());
                    return;
                }
                default: // 1 set configuration, 5 up, 6 down, ...
                    if (netLog())
                        std::fprintf(stderr, "[eznetctl] fn %u\n", request.function);
                    writeWord(request.receive, 0);
                    return;
                }
            }

            IopHost &m_host;
            uint32_t m_configAddress = 0u;
            const std::array<uint32_t, 2> m_sids = {kEzNetCnfSid, kEzNetCtlSid};
        };
    }

    std::unique_ptr<IopService> createEzNetService(IopHost &host)
    {
        return std::make_unique<EzNetService>(host);
    }
}
