#include "ps2x/iop/host_net.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <icmpapi.h>
#include <mstcpip.h>
#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif
using SocketHandle = SOCKET;
static constexpr SocketHandle kBadSocket = INVALID_SOCKET;
static void closeRaw(SocketHandle s) { closesocket(s); }
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
using SocketHandle = int;
static constexpr SocketHandle kBadSocket = -1;
static void closeRaw(SocketHandle s) { close(s); }
#endif

namespace ps2x::net
{
    namespace
    {
        std::mutex g_mutex;
        std::string g_dnsServer = "67.222.156.250"; // PS Rewired
        std::atomic<bool> g_logged{false};

        // Session 35: answers kept (a name, through a given DNS server) - every connect attempt
        // looked the server up twice (the game's DNS call, then the connect's), each a network round
        // trip with the whole game waiting (52 ms on a laptop; 4.5 s and more when the DNS server does
        // not answer). Found: 30 min; not found: 10 s, so the game's own back-to-back retries (three
        // in a row) do not each wait out the timeouts.
        struct ResolveEntry
        {
            bool ok = false;
            uint32_t address = 0;
            std::chrono::steady_clock::time_point at{};
        };
        std::mutex g_resolveMutex;
        std::map<std::string, ResolveEntry> g_resolveCache;

        bool logEnabled()
        {
            static const bool s_on = []()
            {
                const char *value = std::getenv("PS2X_NET_LOG");
                return value != nullptr && *value != 0 && *value != '0';
            }();
            return s_on;
        }

        // A standard recursive A query (RFC 1035) - the only record the game ever needs.
        std::vector<uint8_t> buildQuery(const std::string &name, uint16_t id)
        {
            std::vector<uint8_t> q = {static_cast<uint8_t>(id >> 8), static_cast<uint8_t>(id & 0xFF),
                                      0x01, 0x00, // RD
                                      0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
            size_t start = 0;
            while (start <= name.size())
            {
                size_t dot = name.find('.', start);
                if (dot == std::string::npos)
                    dot = name.size();
                const size_t length = dot - start;
                if (length == 0 || length > 63)
                {
                    if (dot == name.size() && length == 0)
                        break;
                    return {};
                }
                q.push_back(static_cast<uint8_t>(length));
                q.insert(q.end(), name.begin() + static_cast<std::ptrdiff_t>(start),
                         name.begin() + static_cast<std::ptrdiff_t>(dot));
                start = dot + 1;
            }
            q.push_back(0);
            q.insert(q.end(), {0x00, 0x01, 0x00, 0x01}); // A, IN
            return q;
        }

        bool skipName(const uint8_t *data, size_t size, size_t &offset)
        {
            for (int guard = 0; guard < 128 && offset < size; ++guard)
            {
                const uint8_t length = data[offset];
                if (length == 0)
                {
                    ++offset;
                    return true;
                }
                if ((length & 0xC0) == 0xC0) // compression pointer ends the name
                {
                    offset += 2;
                    return offset <= size;
                }
                offset += 1u + length;
            }
            return false;
        }

        bool parseAnswer(const uint8_t *data, size_t size, uint16_t id, uint32_t &address)
        {
            if (size < 12 || data[0] != (id >> 8) || data[1] != (id & 0xFF) || (data[3] & 0x0F) != 0)
                return false;
            const uint16_t questions = static_cast<uint16_t>((data[4] << 8) | data[5]);
            const uint16_t answers = static_cast<uint16_t>((data[6] << 8) | data[7]);
            size_t offset = 12;
            for (uint16_t i = 0; i < questions; ++i)
            {
                if (!skipName(data, size, offset))
                    return false;
                offset += 4;
            }
            for (uint16_t i = 0; i < answers && offset < size; ++i)
            {
                if (!skipName(data, size, offset) || offset + 10 > size)
                    return false;
                const uint16_t type = static_cast<uint16_t>((data[offset] << 8) | data[offset + 1]);
                const uint16_t klass = static_cast<uint16_t>((data[offset + 2] << 8) | data[offset + 3]);
                const uint16_t length = static_cast<uint16_t>((data[offset + 8] << 8) | data[offset + 9]);
                offset += 10;
                if (offset + length > size)
                    return false;
                if (type == 1 && klass == 1 && length == 4)
                {
                    std::memcpy(&address, data + offset, 4); // already network order
                    return true;
                }
                offset += length; // CNAME etc.: the A record follows
            }
            return false;
        }

        bool queryServer(const std::string &server, const std::string &name, uint32_t &address)
        {
            uint32_t serverAddress = 0;
            if (!parseDotted(server, serverAddress))
                return false;
            static std::mt19937 s_rng{static_cast<uint32_t>(
                std::chrono::steady_clock::now().time_since_epoch().count())};
            for (int attempt = 0; attempt < 3; ++attempt)
            {
                const uint16_t id = static_cast<uint16_t>(s_rng());
                const std::vector<uint8_t> query = buildQuery(name, id);
                if (query.empty())
                    return false;
                SocketHandle s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
                if (s == kBadSocket)
                    return false;
                sockaddr_in to{};
                to.sin_family = AF_INET;
                to.sin_port = htons(53);
                to.sin_addr.s_addr = serverAddress;
                sendto(s, reinterpret_cast<const char *>(query.data()), static_cast<int>(query.size()), 0,
                       reinterpret_cast<const sockaddr *>(&to), sizeof(to));
                fd_set readable;
                FD_ZERO(&readable);
                FD_SET(s, &readable);
                timeval timeout{1, 0}; // PS Rewired answers in ~20-50 ms; three tries
                bool ok = false;
                if (select(static_cast<int>(s) + 1, &readable, nullptr, nullptr, &timeout) > 0)
                {
                    std::array<uint8_t, 1500> reply{};
                    const int got = recv(s, reinterpret_cast<char *>(reply.data()), static_cast<int>(reply.size()), 0);
                    ok = got > 0 && parseAnswer(reply.data(), static_cast<size_t>(got), id, address);
                }
                closeRaw(s);
                if (ok)
                    return true;
            }
            return false;
        }

        bool queryHost(const std::string &name, uint32_t &address)
        {
            addrinfo hints{};
            hints.ai_family = AF_INET;
            addrinfo *result = nullptr;
            if (getaddrinfo(name.c_str(), nullptr, &hints, &result) != 0 || result == nullptr)
                return false;
            address = reinterpret_cast<const sockaddr_in *>(result->ai_addr)->sin_addr.s_addr;
            freeaddrinfo(result);
            return true;
        }
    }

    bool ensureSockets()
    {
#if defined(_WIN32)
        static const bool s_ok = []()
        {
            WSADATA data{};
            return WSAStartup(MAKEWORD(2, 2), &data) == 0;
        }();
        return s_ok;
#else
        return true;
#endif
    }

    void setDnsServer(const std::string &dottedIpv4)
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_dnsServer = dottedIpv4;
    }

    std::string dnsServer()
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        return g_dnsServer;
    }

    bool parseDotted(const std::string &text, uint32_t &addressNetworkOrder)
    {
        in_addr parsed{};
        if (inet_pton(AF_INET, text.c_str(), &parsed) != 1)
            return false;
        addressNetworkOrder = parsed.s_addr;
        return true;
    }

    std::string toDotted(uint32_t addressNetworkOrder)
    {
        in_addr a{};
        a.s_addr = addressNetworkOrder;
        char text[INET_ADDRSTRLEN] = {};
        inet_ntop(AF_INET, &a, text, sizeof(text));
        return text;
    }

    bool resolveIpv4(const std::string &name, uint32_t &addressNetworkOrder)
    {
        if (name.empty() || !ensureSockets())
            return false;
        if (parseDotted(name, addressNetworkOrder))
            return true;
        const std::string server = dnsServer();
        const std::string key = server + "|" + name;
        const auto now = std::chrono::steady_clock::now();
        {
            std::lock_guard<std::mutex> lock(g_resolveMutex);
            auto it = g_resolveCache.find(key);
            if (it != g_resolveCache.end() &&
                now - it->second.at < (it->second.ok ? std::chrono::seconds(1800) : std::chrono::seconds(10)))
            {
                addressNetworkOrder = it->second.address;
                return it->second.ok;
            }
        }
        bool ok = !server.empty() && queryServer(server, name, addressNetworkOrder);
        const char *via = "configured DNS";
        if (!ok)
        {
            ok = queryHost(name, addressNetworkOrder);
            via = "host resolver";
        }
        {
            std::lock_guard<std::mutex> lock(g_resolveMutex);
            g_resolveCache[key] = ResolveEntry{ok, ok ? addressNetworkOrder : 0u, std::chrono::steady_clock::now()};
        }
        if (logEnabled() || !g_logged.exchange(true) || !ok)
            std::fprintf(stderr, "[net] resolve %s -> %s (%s %s, %.0f ms)\n", name.c_str(),
                         ok ? toDotted(addressNetworkOrder).c_str() : "FAILED", via, server.c_str(),
                         std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - now).count());
        return ok;
    }

    std::string resolveToString(const std::string &name)
    {
        uint32_t address = 0;
        return resolveIpv4(name, address) ? toDotted(address) : std::string();
    }

    std::string localIpv4()
    {
        if (!ensureSockets())
            return "0.0.0.0";
        // Connecting a UDP socket sends nothing; it only picks the route, whose source address is
        // the LAN address a peer behind the same router would use.
        uint32_t target = 0;
        if (!parseDotted(dnsServer(), target))
            parseDotted("8.8.8.8", target);
        SocketHandle s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s == kBadSocket)
            return "0.0.0.0";
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_port = htons(53);
        to.sin_addr.s_addr = target;
        std::string result = "0.0.0.0";
        if (connect(s, reinterpret_cast<const sockaddr *>(&to), sizeof(to)) == 0)
        {
            sockaddr_in local{};
#if defined(_WIN32)
            int length = sizeof(local);
#else
            socklen_t length = sizeof(local);
#endif
            if (getsockname(s, reinterpret_cast<sockaddr *>(&local), &length) == 0)
                result = toDotted(local.sin_addr.s_addr);
        }
        closeRaw(s);
        return result;
    }

    // ---- sockets --------------------------------------------------------------------------------
    namespace
    {
        struct SocketEntry
        {
            SocketHandle socket = kBadSocket;
            SocketHandle listener = kBadSocket; // tcpListen until the first peer arrives
        };

        std::mutex g_socketMutex;
        std::map<int32_t, SocketEntry> g_sockets;
        int32_t g_nextSocket = 0;
        std::mutex g_pingMutex;
        std::deque<std::pair<uint32_t, uint16_t>> g_pingReplies;

#if defined(_WIN32)
        int lastError() { return WSAGetLastError(); }
        bool wouldBlock(int e) { return e == WSAEWOULDBLOCK; }
        bool connectionGone(int e) { return e == WSAECONNRESET || e == WSAECONNABORTED || e == WSAENOTCONN || e == WSAESHUTDOWN; }
        void setNonBlocking(SocketHandle s)
        {
            u_long on = 1;
            ioctlsocket(s, FIONBIO, &on);
        }
#else
        int lastError() { return errno; }
        bool wouldBlock(int e) { return e == EWOULDBLOCK || e == EAGAIN; }
        bool connectionGone(int e) { return e == ECONNRESET || e == ENOTCONN || e == EPIPE; }
        void setNonBlocking(SocketHandle s) { fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK); }
#endif

        int32_t addSocket(const SocketEntry &entry)
        {
            std::lock_guard<std::mutex> lock(g_socketMutex);
            const int32_t id = g_nextSocket++;
            g_sockets[id] = entry;
            return id;
        }

        // The stream socket for id, accepting a pending peer on a listen socket first.
        SocketHandle streamFor(int32_t id, bool &pendingListen)
        {
            pendingListen = false;
            std::lock_guard<std::mutex> lock(g_socketMutex);
            auto it = g_sockets.find(id);
            if (it == g_sockets.end())
                return kBadSocket;
            SocketEntry &entry = it->second;
            if (entry.socket == kBadSocket && entry.listener != kBadSocket)
            {
                const SocketHandle accepted = accept(entry.listener, nullptr, nullptr);
                if (accepted == kBadSocket)
                {
                    pendingListen = true;
                    return kBadSocket;
                }
                setNonBlocking(accepted);
                entry.socket = accepted;
                closeRaw(entry.listener);
                entry.listener = kBadSocket;
            }
            return entry.socket;
        }

        SocketHandle datagramFor(int32_t id)
        {
            std::lock_guard<std::mutex> lock(g_socketMutex);
            auto it = g_sockets.find(id);
            return it == g_sockets.end() ? kBadSocket : it->second.socket;
        }

        SocketHandle boundSocket(uint16_t port, bool udp)
        {
            if (!ensureSockets())
                return kBadSocket;
            SocketHandle s = socket(AF_INET, udp ? SOCK_DGRAM : SOCK_STREAM, udp ? IPPROTO_UDP : IPPROTO_TCP);
            if (s == kBadSocket)
                return kBadSocket;
            int reuse = 1;
            setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char *>(&reuse), sizeof(reuse));
#if defined(_WIN32)
            if (udp)
            {
                // Windows reports an ICMP "port unreachable" for an earlier sendto as an error on
                // the next recvfrom; a PS2 stack just drops it.
                BOOL report = FALSE;
                DWORD bytes = 0;
                WSAIoctl(s, SIO_UDP_CONNRESET, &report, sizeof(report), nullptr, 0, &bytes, nullptr, nullptr);
            }
#endif
            sockaddr_in local{};
            local.sin_family = AF_INET;
            local.sin_port = htons(port);
            local.sin_addr.s_addr = htonl(INADDR_ANY);
            if (bind(s, reinterpret_cast<const sockaddr *>(&local), sizeof(local)) != 0 || (!udp && listen(s, 1) != 0))
            {
                closeRaw(s);
                return kBadSocket;
            }
            setNonBlocking(s);
            return s;
        }
    }

    int32_t tcpConnect(uint32_t address, uint16_t port, int timeoutMs)
    {
        if (!ensureSockets())
            return -1;
        SocketHandle s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == kBadSocket)
            return -1;
        setNonBlocking(s);
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_port = htons(port);
        to.sin_addr.s_addr = address;
        bool ok = connect(s, reinterpret_cast<const sockaddr *>(&to), sizeof(to)) == 0;
        if (!ok)
        {
            const int e = lastError();
#if defined(_WIN32)
            const bool inProgress = e == WSAEWOULDBLOCK;
#else
            const bool inProgress = e == EINPROGRESS;
#endif
            if (inProgress)
            {
                fd_set writable, failed;
                FD_ZERO(&writable);
                FD_ZERO(&failed);
                FD_SET(s, &writable);
                FD_SET(s, &failed);
                timeval timeout{timeoutMs / 1000, (timeoutMs % 1000) * 1000};
                if (select(static_cast<int>(s) + 1, nullptr, &writable, &failed, &timeout) > 0 && !FD_ISSET(s, &failed))
                {
                    int soError = 0;
#if defined(_WIN32)
                    int length = sizeof(soError);
#else
                    socklen_t length = sizeof(soError);
#endif
                    getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&soError), &length);
                    ok = soError == 0;
                }
            }
        }
        if (!ok)
        {
            closeRaw(s);
            return -1;
        }
        int noDelay = 1;
        setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&noDelay), sizeof(noDelay));
        return addSocket({s, kBadSocket});
    }

    int32_t tcpListen(uint16_t port)
    {
        const SocketHandle s = boundSocket(port, false);
        return s == kBadSocket ? -1 : addSocket({kBadSocket, s});
    }

    int32_t udpOpen(uint16_t port)
    {
        const SocketHandle s = boundSocket(port, true);
        return s == kBadSocket ? -1 : addSocket({s, kBadSocket});
    }

    void closeSocket(int32_t id)
    {
        std::lock_guard<std::mutex> lock(g_socketMutex);
        auto it = g_sockets.find(id);
        if (it == g_sockets.end())
            return;
        if (it->second.socket != kBadSocket)
            closeRaw(it->second.socket);
        if (it->second.listener != kBadSocket)
            closeRaw(it->second.listener);
        g_sockets.erase(it);
    }

    IoResult streamRecv(int32_t id, void *buffer, size_t length, size_t &count)
    {
        count = 0;
        bool pending = false;
        const SocketHandle s = streamFor(id, pending);
        if (s == kBadSocket)
            return pending ? IoResult::Ok : IoResult::Failed;
        if (length == 0)
            return IoResult::Ok;
        const int got = recv(s, static_cast<char *>(buffer), static_cast<int>(length), 0);
        if (got > 0)
        {
            count = static_cast<size_t>(got);
            return IoResult::Ok;
        }
        if (got == 0)
            return IoResult::Closed;
        const int e = lastError();
        if (wouldBlock(e))
            return IoResult::Ok;
        return connectionGone(e) ? IoResult::Closed : IoResult::Failed;
    }

    IoResult streamSend(int32_t id, const void *buffer, size_t length, size_t &count)
    {
        count = 0;
        bool pending = false;
        const SocketHandle s = streamFor(id, pending);
        if (s == kBadSocket)
            return pending ? IoResult::Ok : IoResult::Failed;
        const int sent = send(s, static_cast<const char *>(buffer), static_cast<int>(length), 0);
        if (sent >= 0)
        {
            count = static_cast<size_t>(sent);
            return IoResult::Ok;
        }
        const int e = lastError();
        if (wouldBlock(e))
            return IoResult::Ok;
        return connectionGone(e) ? IoResult::Closed : IoResult::Failed;
    }

    IoResult datagramSend(int32_t id, uint32_t address, uint16_t port, const void *buffer, size_t length, size_t &count)
    {
        count = 0;
        const SocketHandle s = datagramFor(id);
        if (s == kBadSocket)
            return IoResult::Failed;
        sockaddr_in to{};
        to.sin_family = AF_INET;
        to.sin_port = htons(port);
        to.sin_addr.s_addr = address;
        const int sent = sendto(s, static_cast<const char *>(buffer), static_cast<int>(length), 0,
                                reinterpret_cast<const sockaddr *>(&to), sizeof(to));
        if (sent >= 0)
        {
            count = static_cast<size_t>(sent);
            return IoResult::Ok;
        }
        return wouldBlock(lastError()) ? IoResult::Ok : IoResult::Failed;
    }

    IoResult datagramRecv(int32_t id, void *buffer, size_t length, size_t &count, uint32_t &fromAddress, uint16_t &fromPort)
    {
        count = 0;
        const SocketHandle s = datagramFor(id);
        if (s == kBadSocket)
            return IoResult::Failed;
        sockaddr_in from{};
#if defined(_WIN32)
        int fromLength = sizeof(from);
#else
        socklen_t fromLength = sizeof(from);
#endif
        const int got = recvfrom(s, static_cast<char *>(buffer), static_cast<int>(length), 0,
                                 reinterpret_cast<sockaddr *>(&from), &fromLength);
        if (got >= 0)
        {
            count = static_cast<size_t>(got);
            fromAddress = from.sin_addr.s_addr;
            fromPort = ntohs(from.sin_port);
            return IoResult::Ok;
        }
        const int e = lastError();
        return (wouldBlock(e) || connectionGone(e)) ? IoResult::Ok : IoResult::Failed;
    }

    bool pingAsync(uint32_t address, uint16_t id)
    {
#if defined(_WIN32)
        std::thread([address, id]()
        {
            HANDLE icmp = IcmpCreateFile();
            if (icmp == INVALID_HANDLE_VALUE)
                return;
            char payload[8] = "rtping";
            alignas(8) unsigned char reply[sizeof(ICMP_ECHO_REPLY) + sizeof(payload) + 64];
            const DWORD got = IcmpSendEcho(icmp, address, payload, sizeof(payload), nullptr, reply, sizeof(reply), 2000);
            IcmpCloseHandle(icmp);
            if (got == 0)
                return;
            std::lock_guard<std::mutex> lock(g_pingMutex);
            if (g_pingReplies.size() < 64u)
                g_pingReplies.emplace_back(address, id);
        }).detach();
        return true;
#else
        (void)address;
        (void)id; // raw ICMP needs privileges here: peers simply show no ping time
        return false;
#endif
    }

    bool pollPing(uint32_t &address, uint16_t &id)
    {
        std::lock_guard<std::mutex> lock(g_pingMutex);
        if (g_pingReplies.empty())
            return false;
        address = g_pingReplies.front().first;
        id = g_pingReplies.front().second;
        g_pingReplies.pop_front();
        return true;
    }
}
