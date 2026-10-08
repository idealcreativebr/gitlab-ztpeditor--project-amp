// SCE-RT's platform network layer (the "rt_comm" socket shim under the Medius client library) on
// host sockets - online play (session 18, AMPLITUDE_RECOMP.md 4 #167).
//
// On a PS2 these functions sit on Sony's libnetb (EE) -> LIBNETB.IRX -> INET.IRX over a
// DEV9/SMAP network adaptor. The recompiled game has none of that, so the layer is replaced one
// level above libnetb, where the contract is small and plain: sockets are handles, addresses
// dotted strings, ports u16, and every call returns an RT status code:
//     0 ok, 1 failed, 2 bad argument, 3 unknown type, 4 already initialised, 5 not initialised,
//     13 connection closed (recv).
// Each stub keeps the argument checks and outputs of the function it replaces (Amplitude:
// init 0x2F8560 ... local address 0x2F8EA0) and never blocks except connect (the original waits
// up to 10 s): SCE-RT polls. Session 35: connect blocks only its guest thread (a host thread
// connects), as on a PS2 - it used to freeze the whole game.
//
// Socket types - the descriptor's first word, as SCE-RT's connection code (0x2C1450) opens them:
//     0 TCP client to host:port (the lobby / Medius servers)
//     1 UDP on a local port, descriptor[1] > 0 (peer-to-peer game traffic; a host must be reachable)
//     2 TCP passive open on a local port (becomes the connection when a peer arrives)
//     3 ICMP echo (the lobby's ping of other players: send with an id, poll for replies)
//
// The sockets themselves live in ps2x::net (ps2xIOP): this file includes raylib through
// Common.h, whose names collide with the Windows socket headers.

#include "Common.h"
#include "ps2x/iop/host_net.h"
#include "runtime/ps2_host_settings.h"
#include "runtime/ee_scheduler.h"

#include <atomic>
#include <chrono>
#include <thread>

#include <map>

namespace ps2_stubs
{
    namespace
    {
        constexpr int32_t kOk = 0, kFailed = 1, kBadArgument = 2, kBadType = 3, kAlreadyInit = 4,
                          kNotInit = 5, kClosed = 13;

        struct RtSocketEntry
        {
            int32_t type = 0;
            int32_t net = -1; // ps2x::net socket id; -1 for ICMP
        };

        std::mutex g_rtMutex;
        bool g_rtInitialised = false;
        std::string g_rtLocalAddress = "0.0.0.0";
        std::map<int32_t, RtSocketEntry> g_rtSockets;
        int32_t g_rtNextHandle = 1;

        // Session 35: TCP connects in flight on host threads (rtPlatNetOpen), by wait token.
        constexpr uint32_t kConnectWaitType = 0x4E544350u; // 'NTCP'
        struct PendingConnect
        {
            bool done = false;
            int32_t net = -1;
        };
        std::mutex g_connectMutex;
        std::map<uint64_t, PendingConnect> g_connects;
        std::atomic<uint64_t> g_nextConnectToken{1};

        bool rtLog()
        {
            static const bool s_on = []()
            {
                const char *value = std::getenv("PS2X_NET_LOG");
                return value != nullptr && *value != 0 && *value != '0';
            }();
            return s_on;
        }

        uint32_t arg(R5900Context *ctx, int reg) { return getRegU32(ctx, reg); }

        std::string guestString(uint8_t *rdram, uint32_t address, size_t maxLength)
        {
            std::string text;
            for (size_t i = 0; i < maxLength; ++i)
            {
                const uint8_t *p = getMemPtr(rdram, address + static_cast<uint32_t>(i));
                if (p == nullptr || *p == 0)
                    break;
                text.push_back(static_cast<char>(*p));
            }
            return text;
        }

        void putGuestString(uint8_t *rdram, uint32_t address, const std::string &text, size_t capacity)
        {
            for (size_t i = 0; i < capacity; ++i)
            {
                uint8_t *p = getMemPtr(rdram, address + static_cast<uint32_t>(i));
                if (p == nullptr)
                    return;
                *p = i < text.size() ? static_cast<uint8_t>(text[i]) : 0u;
                if (i >= text.size())
                    return;
            }
        }

        void putU8(uint8_t *rdram, uint32_t address, uint8_t value)
        {
            if (uint8_t *p = getMemPtr(rdram, address))
                *p = value;
        }

        void putU16(uint8_t *rdram, uint32_t address, uint16_t value)
        {
            if (uint8_t *p = getMemPtr(rdram, address))
                std::memcpy(p, &value, sizeof(value));
        }

        void putU32(uint8_t *rdram, uint32_t address, uint32_t value)
        {
            if (uint8_t *p = getMemPtr(rdram, address))
                std::memcpy(p, &value, sizeof(value));
        }

        // PS2X_NET_LOG=1: every transfer, with its first bytes (what a failed login looked like).
        void logIo(const char *what, int32_t handle, const uint8_t *data, size_t count, const char *outcome,
                   const std::string &peer = std::string())
        {
            if (!rtLog())
                return;
            char hex[3 * 16 + 1] = {};
            for (size_t i = 0; i < count && i < 16u; ++i)
                std::snprintf(hex + i * 3, 4, "%02X ", data[i]);
            static const auto s_start = std::chrono::steady_clock::now();
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - s_start).count();
            std::fprintf(stderr, "[rtnet] %.1fms %s h%d %zu bytes %s%s%s | %s\n", ms, what, handle, count, outcome,
                         peer.empty() ? "" : " ", peer.c_str(), hex);
        }

        RtSocketEntry *findSocket(int32_t handle)
        {
            auto it = g_rtSockets.find(handle);
            return it == g_rtSockets.end() ? nullptr : &it->second;
        }

        // A guest buffer of `length` bytes, or null if any of it is unmapped.
        uint8_t *guestBuffer(uint8_t *rdram, uint32_t address, uint32_t length)
        {
            if (address == 0u)
                return nullptr;
            uint8_t *first = getMemPtr(rdram, address);
            if (first == nullptr || length == 0u)
                return first;
            uint8_t *last = getMemPtr(rdram, address + length - 1u);
            return last == first + (length - 1u) ? first : nullptr;
        }
    }

    // init() -> 0 ok, 4 already initialised
    void rtPlatNetInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        std::lock_guard<std::mutex> lock(g_rtMutex);
        if (g_rtInitialised)
        {
            setReturnS32(ctx, kAlreadyInit);
            return;
        }
        if (!ps2x::net::ensureSockets())
        {
            setReturnS32(ctx, kFailed);
            return;
        }
        g_rtLocalAddress = ps2x::net::localIpv4();
        g_rtInitialised = true;
        std::fprintf(stderr, "[rtnet] init: local address %s, DNS %s\n", g_rtLocalAddress.c_str(),
                     ps2x::net::dnsServer().c_str());
        setReturnS32(ctx, kOk);
    }

    void rtPlatNetTerm(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        std::lock_guard<std::mutex> lock(g_rtMutex);
        if (!g_rtInitialised)
        {
            setReturnS32(ctx, kNotInit);
            return;
        }
        for (auto &[handle, entry] : g_rtSockets)
            if (entry.net >= 0)
                ps2x::net::closeSocket(entry.net);
        g_rtSockets.clear();
        {
            // A connect that finished after its caller was gone (the thread deleted meanwhile).
            std::lock_guard<std::mutex> connectLock(g_connectMutex);
            for (auto it = g_connects.begin(); it != g_connects.end();)
            {
                if (!it->second.done)
                {
                    ++it;
                    continue;
                }
                if (it->second.net >= 0)
                    ps2x::net::closeSocket(it->second.net);
                it = g_connects.erase(it);
            }
        }
        g_rtInitialised = false;
        std::fprintf(stderr, "[rtnet] terminated\n");
        setReturnS32(ctx, kOk);
    }

    // open(u32 *handle, const char *host, u16 port, const s32 descriptor[2])
    void rtPlatNetOpen(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        const uint32_t handleOut = arg(ctx, 4), hostText = arg(ctx, 5), descAddr = arg(ctx, 7);
        const uint16_t port = static_cast<uint16_t>(arg(ctx, 6));
        if (handleOut == 0u)
        {
            setReturnS32(ctx, kBadArgument);
            return;
        }
        putU32(rdram, handleOut, 0u);
        std::lock_guard<std::mutex> lock(g_rtMutex);
        if (!g_rtInitialised)
        {
            setReturnS32(ctx, kNotInit);
            return;
        }
        int32_t desc[2] = {0, 0};
        if (const uint8_t *p = guestBuffer(rdram, descAddr, sizeof(desc)))
            std::memcpy(desc, p, sizeof(desc));
        if (descAddr == 0u || (desc[0] == 0 && hostText == 0u) || (desc[0] != 3 && port == 0u))
        {
            setReturnS32(ctx, kBadArgument);
            return;
        }

        RtSocketEntry entry;
        entry.type = desc[0];
        switch (desc[0])
        {
        case 0: // TCP client
        {
            const std::string host = guestString(rdram, hostText, 64);
            uint32_t address = 0;
            if (!ps2x::net::resolveIpv4(host, address))
            {
                std::fprintf(stderr, "[rtnet] connect %s:%u: cannot resolve\n", host.c_str(), port);
                setReturnS32(ctx, kFailed);
                return;
            }
            // PS2X_TEST_NET_FAIL_CONNECTS=<n> (tests, session 35): the first n TCP connects fail at
            // once, as a refused connection does (a server that is down).
            static int s_failConnects = []()
            {
                const char *value = std::getenv("PS2X_TEST_NET_FAIL_CONNECTS");
                return value != nullptr ? std::atoi(value) : 0;
            }();
            if (s_failConnects > 0)
            {
                --s_failConnects;
                std::fprintf(stderr, "[rtnet] connect tcp %s:%u -> FAILED (test)\n", host.c_str(), port);
                setReturnS32(ctx, kFailed);
                return;
            }
            // Session 35: the connect (up to 10 s when the server does not answer) froze the whole
            // game - every guest thread runs on the one host thread. On a PS2 only the calling thread
            // waits for the IOP. So it does here: the connect runs on a host thread and the caller
            // blocks (waitExternal) while the others - the screen, the music - go on. Not from an
            // interrupt or callback (nothing may block there), nor with PS2X_NET_ASYNC_CONNECT=0.
            static const bool s_async = []()
            {
                const char *value = std::getenv("PS2X_NET_ASYNC_CONNECT");
                return !(value != nullptr && *value == '0');
            }();
            const GuestThread *caller = runtime != nullptr ? runtime->eeScheduler().currentThread() : nullptr;
            if (s_async && caller != nullptr && caller->invocations.empty())
            {
                const uint64_t token = g_nextConnectToken.fetch_add(1u, std::memory_order_relaxed);
                {
                    std::lock_guard<std::mutex> connectLock(g_connectMutex);
                    g_connects[token] = PendingConnect{};
                }
                std::thread([runtime, token, address, port]()
                            {
                    static const int s_delayMs = []()
                    {
                        // PS2X_TEST_NET_CONNECT_DELAY_MS=<ms> (tests): a server slow to answer.
                        const char *value = std::getenv("PS2X_TEST_NET_CONNECT_DELAY_MS");
                        return value != nullptr ? std::max(0, std::atoi(value)) : 0;
                    }();
                    if (s_delayMs > 0)
                        std::this_thread::sleep_for(std::chrono::milliseconds(s_delayMs));
                    const int32_t net = ps2x::net::tcpConnect(address, port, 10000);
                    {
                        std::lock_guard<std::mutex> connectLock(g_connectMutex);
                        g_connects[token] = PendingConnect{true, net};
                    }
                    runtime->eeScheduler().postEvent(EeEvent{EeEventType::ExternalWake, kConnectWaitType, token}); })
                    .detach();
                // Runs when the caller resumes, with its context: register the socket and return.
                auto finish = [rdram, handleOut, host, address, port, token](R5900Context &resume)
                {
                    int32_t net = -1;
                    {
                        std::lock_guard<std::mutex> connectLock(g_connectMutex);
                        if (auto it = g_connects.find(token); it != g_connects.end())
                        {
                            net = it->second.net;
                            g_connects.erase(it);
                        }
                    }
                    std::fprintf(stderr, "[rtnet] connect tcp %s (%s):%u -> %s\n", host.c_str(),
                                 ps2x::net::toDotted(address).c_str(), port, net >= 0 ? "ok" : "FAILED");
                    std::lock_guard<std::mutex> rtLock(g_rtMutex);
                    if (net < 0)
                    {
                        setReturnS32(&resume, kFailed);
                        return;
                    }
                    if (!g_rtInitialised) // shut down meanwhile
                    {
                        ps2x::net::closeSocket(net);
                        setReturnS32(&resume, kNotInit);
                        return;
                    }
                    const int32_t handle = g_rtNextHandle++;
                    g_rtSockets[handle] = RtSocketEntry{0, net};
                    putU32(rdram, handleOut, static_cast<uint32_t>(handle));
                    setReturnS32(&resume, kOk);
                };
                // Never returns: unwinds this frame (releasing g_rtMutex) back to the scheduler.
                runtime->eeScheduler().waitExternal(EeWaitReason::External, kConnectWaitType, token, std::move(finish));
            }
            entry.net = ps2x::net::tcpConnect(address, port, 10000);
            std::fprintf(stderr, "[rtnet] connect tcp %s (%s):%u -> %s\n", host.c_str(),
                         ps2x::net::toDotted(address).c_str(), port, entry.net >= 0 ? "ok" : "FAILED");
            if (entry.net < 0)
            {
                setReturnS32(ctx, kFailed);
                return;
            }
            break;
        }
        case 1: // UDP on a local port
        case 2: // TCP passive open on a local port
        {
            if (hostText != 0u || (desc[0] == 1 && desc[1] <= 0))
            {
                setReturnS32(ctx, kBadArgument);
                return;
            }
            entry.net = desc[0] == 1 ? ps2x::net::udpOpen(port) : ps2x::net::tcpListen(port);
            std::fprintf(stderr, "[rtnet] open %s port %u -> %s\n", desc[0] == 1 ? "udp" : "tcp listen", port,
                         entry.net >= 0 ? "ok" : "FAILED (port already in use?)");
            if (entry.net < 0)
            {
                setReturnS32(ctx, kFailed);
                return;
            }
            break;
        }
        case 3: // ICMP echo
            if (hostText != 0u)
            {
                setReturnS32(ctx, kBadArgument);
                return;
            }
            break;
        default:
            setReturnS32(ctx, kBadType);
            return;
        }
        const int32_t handle = g_rtNextHandle++;
        g_rtSockets[handle] = entry;
        putU32(rdram, handleOut, static_cast<uint32_t>(handle));
        setReturnS32(ctx, kOk);
    }

    void rtPlatNetClose(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)rdram;
        (void)runtime;
        const int32_t handle = static_cast<int32_t>(arg(ctx, 4));
        std::lock_guard<std::mutex> lock(g_rtMutex);
        if (!g_rtInitialised)
        {
            setReturnS32(ctx, kNotInit);
            return;
        }
        if (handle < 0)
        {
            setReturnS32(ctx, kBadArgument);
            return;
        }
        RtSocketEntry *entry = findSocket(handle);
        if (entry == nullptr)
        {
            setReturnS32(ctx, kFailed);
            return;
        }
        if (entry->net >= 0)
            ps2x::net::closeSocket(entry->net);
        g_rtSockets.erase(handle);
        if (rtLog())
            std::fprintf(stderr, "[rtnet] close %d\n", handle);
        setReturnS32(ctx, kOk);
    }

    // recv(handle, buffer, u16 length <= 4096, u16 *received) - Amplitude 0x2F8BF8
    void rtPlatNetRecv(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (runtime != nullptr) // SCE-RT polls this every frame while online: the game's clock sync
            ps2GameHooksOnlineTiming(rdram, runtime->eeScheduler().currentVSyncTick());
        const int32_t handle = static_cast<int32_t>(arg(ctx, 4));
        uint16_t length = static_cast<uint16_t>(arg(ctx, 6));
        if (length > 4096u)
            length = 4096u;
        const uint32_t receivedOut = arg(ctx, 7);
        uint8_t *dst = guestBuffer(rdram, arg(ctx, 5), length);
        std::lock_guard<std::mutex> lock(g_rtMutex);
        if (!g_rtInitialised)
        {
            setReturnS32(ctx, kNotInit);
            return;
        }
        if (handle < 0 || dst == nullptr || receivedOut == 0u)
        {
            setReturnS32(ctx, kBadArgument);
            return;
        }
        const RtSocketEntry *entry = findSocket(handle);
        size_t got = 0;
        const ps2x::net::IoResult io = entry == nullptr || entry->net < 0
                                           ? ps2x::net::IoResult::Failed
                                           : ps2x::net::streamRecv(entry->net, dst, length, got);
        if (io != ps2x::net::IoResult::Ok)
        {
            // 13 = the peer closed (INET's "end of stream" flag in the original); SCE-RT treats it
            // as a normal end, anything else as an error.
            logIo("recv", handle, dst, 0, io == ps2x::net::IoResult::Closed ? "PEER CLOSED" : "FAILED");
            setReturnS32(ctx, io == ps2x::net::IoResult::Closed ? kClosed : kFailed);
            return;
        }
        if (got > 0)
            logIo("recv", handle, dst, got, "ok");
        putU16(rdram, receivedOut, static_cast<uint16_t>(got));
        setReturnS32(ctx, kOk);
    }

    // send(handle, buffer, u16 length, u16 *sent) - Amplitude 0x2F89B0
    void rtPlatNetSend(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        const int32_t handle = static_cast<int32_t>(arg(ctx, 4));
        const uint16_t length = static_cast<uint16_t>(arg(ctx, 6));
        const uint32_t sentOut = arg(ctx, 7);
        const uint8_t *src = guestBuffer(rdram, arg(ctx, 5), length);
        std::lock_guard<std::mutex> lock(g_rtMutex);
        if (!g_rtInitialised)
        {
            setReturnS32(ctx, kNotInit);
            return;
        }
        if (handle < 0 || src == nullptr || sentOut == 0u)
        {
            setReturnS32(ctx, kBadArgument);
            return;
        }
        const RtSocketEntry *entry = findSocket(handle);
        if (entry == nullptr || entry->net < 0)
        {
            setReturnS32(ctx, kFailed);
            return;
        }
        size_t sent = 0;
        const ps2x::net::IoResult result = ps2x::net::streamSend(entry->net, src, length, sent);
        logIo("send", handle, src, result == ps2x::net::IoResult::Ok ? sent : length,
              result == ps2x::net::IoResult::Ok ? (sent == length ? "ok" : "PARTIAL")
                                                : (result == ps2x::net::IoResult::Closed ? "CLOSED" : "FAILED"));
        if (result != ps2x::net::IoResult::Ok)
        {
            setReturnS32(ctx, kFailed); // the original send has no "closed" code
            return;
        }
        putU16(rdram, sentOut, static_cast<uint16_t>(sent));
        setReturnS32(ctx, kOk);
    }

    // sendto(handle, const char *address, u16 port, buffer, u16 length, u16 *sent)
    void rtPlatNetSendTo(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        const int32_t handle = static_cast<int32_t>(arg(ctx, 4));
        const uint32_t addressText = arg(ctx, 5), sentOut = arg(ctx, 9);
        const uint16_t port = static_cast<uint16_t>(arg(ctx, 6));
        uint16_t length = static_cast<uint16_t>(arg(ctx, 8));
        if (length > 4096u)
            length = 4096u;
        const uint8_t *src = guestBuffer(rdram, arg(ctx, 7), length);
        std::lock_guard<std::mutex> lock(g_rtMutex);
        if (!g_rtInitialised)
        {
            setReturnS32(ctx, kNotInit);
            return;
        }
        if (handle < 0 || addressText == 0u || port == 0u || src == nullptr || sentOut == 0u)
        {
            setReturnS32(ctx, kBadArgument);
            return;
        }
        putU16(rdram, sentOut, 0u);
        const RtSocketEntry *entry = findSocket(handle);
        uint32_t address = 0;
        size_t sent = 0;
        const std::string peer = guestString(rdram, addressText, 16);
        if (entry == nullptr || entry->net < 0 || !ps2x::net::parseDotted(peer, address) ||
            ps2x::net::datagramSend(entry->net, address, port, src, length, sent) != ps2x::net::IoResult::Ok)
        {
            logIo("sendto", handle, src, length, "FAILED", peer + ":" + std::to_string(port));
            setReturnS32(ctx, kFailed);
            return;
        }
        logIo("sendto", handle, src, sent, "ok", peer + ":" + std::to_string(port));
        putU16(rdram, sentOut, static_cast<uint16_t>(sent));
        setReturnS32(ctx, kOk);
    }

    // recvfrom(handle, char address[16], u16 *port, buffer, u16 length, u16 *received)
    void rtPlatNetRecvFrom(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (runtime != nullptr)
            ps2GameHooksOnlineTiming(rdram, runtime->eeScheduler().currentVSyncTick());
        const int32_t handle = static_cast<int32_t>(arg(ctx, 4));
        const uint32_t addressOut = arg(ctx, 5), portOut = arg(ctx, 6), receivedOut = arg(ctx, 9);
        uint16_t length = static_cast<uint16_t>(arg(ctx, 8));
        if (length > 4096u)
            length = 4096u;
        uint8_t *dst = guestBuffer(rdram, arg(ctx, 7), length);
        std::lock_guard<std::mutex> lock(g_rtMutex);
        if (!g_rtInitialised)
        {
            setReturnS32(ctx, kNotInit);
            return;
        }
        if (handle < 0 || addressOut == 0u || portOut == 0u || dst == nullptr || receivedOut == 0u)
        {
            setReturnS32(ctx, kBadArgument);
            return;
        }
        putU16(rdram, receivedOut, 0u);
        const RtSocketEntry *entry = findSocket(handle);
        size_t got = 0;
        uint32_t from = 0;
        uint16_t fromPort = 0;
        if (entry == nullptr || entry->net < 0 ||
            ps2x::net::datagramRecv(entry->net, dst, length, got, from, fromPort) != ps2x::net::IoResult::Ok)
        {
            setReturnS32(ctx, kFailed);
            return;
        }
        if (got > 0)
        {
            logIo("recvfrom", handle, dst, got, "ok", ps2x::net::toDotted(from) + ":" + std::to_string(fromPort));
            putU16(rdram, portOut, fromPort);
            putGuestString(rdram, addressOut, ps2x::net::toDotted(from), 16);
        }
        putU16(rdram, receivedOut, static_cast<uint16_t>(got));
        setReturnS32(ctx, kOk);
    }

    // ping(handle, u8 *sent, const char *address, u16 id)
    void rtPlatNetPing(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        const int32_t handle = static_cast<int32_t>(arg(ctx, 4));
        const uint32_t sentOut = arg(ctx, 5), addressText = arg(ctx, 6);
        const uint16_t id = static_cast<uint16_t>(arg(ctx, 7));
        if (sentOut == 0u)
        {
            setReturnS32(ctx, kBadArgument);
            return;
        }
        putU8(rdram, sentOut, 0u);
        std::lock_guard<std::mutex> lock(g_rtMutex);
        if (!g_rtInitialised)
        {
            setReturnS32(ctx, kNotInit);
            return;
        }
        if (handle < 0 || addressText == 0u)
        {
            setReturnS32(ctx, kBadArgument);
            return;
        }
        uint32_t address = 0;
        if (!ps2x::net::parseDotted(guestString(rdram, addressText, 16), address))
        {
            setReturnS32(ctx, kFailed);
            return;
        }
        if (ps2x::net::pingAsync(address, id))
            putU8(rdram, sentOut, 1u);
        setReturnS32(ctx, kOk);
    }

    // pingPoll(handle, u8 *replied, char address[16], u16 *id)
    void rtPlatNetPingPoll(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        const int32_t handle = static_cast<int32_t>(arg(ctx, 4));
        const uint32_t repliedOut = arg(ctx, 5), addressOut = arg(ctx, 6), idOut = arg(ctx, 7);
        if (repliedOut == 0u)
        {
            setReturnS32(ctx, kBadArgument);
            return;
        }
        putU8(rdram, repliedOut, 0u);
        std::lock_guard<std::mutex> lock(g_rtMutex);
        if (!g_rtInitialised)
        {
            setReturnS32(ctx, kNotInit);
            return;
        }
        if (handle < 0 || addressOut == 0u)
        {
            setReturnS32(ctx, kBadArgument);
            return;
        }
        uint32_t address = 0;
        uint16_t id = 0;
        if (ps2x::net::pollPing(address, id))
        {
            putU8(rdram, repliedOut, 1u);
            if (idOut != 0u)
                putU16(rdram, idOut, id);
            putGuestString(rdram, addressOut, ps2x::net::toDotted(address), 16);
        }
        setReturnS32(ctx, kOk);
    }

    // localAddress(char address[16])
    void rtPlatNetLocalAddress(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        (void)runtime;
        const uint32_t addressOut = arg(ctx, 4);
        std::lock_guard<std::mutex> lock(g_rtMutex);
        if (!g_rtInitialised)
        {
            setReturnS32(ctx, kNotInit);
            return;
        }
        if (addressOut == 0u)
        {
            setReturnS32(ctx, kBadArgument);
            return;
        }
        putGuestString(rdram, addressOut, g_rtLocalAddress, 16);
        setReturnS32(ctx, kOk);
    }
}
