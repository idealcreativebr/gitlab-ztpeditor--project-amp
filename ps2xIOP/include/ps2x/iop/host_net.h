#pragma once

// Host networking shared by the IOP network services (ezNetCnf / ezNetCtl) and the runtime's
// socket stubs: Winsock/BSD socket setup, name resolution through a chosen DNS server, and the
// host's own IPv4 address.
//
// Why a DNS server of our own: a PS2 online revival (PS Rewired, for Amplitude) works by answering
// the game's original server names from its own DNS - on a console the player types that DNS
// address into the network configuration. The recompiled game has no configuration file, so the
// runtime sends every lookup to the configured server (setDnsServer, default PS Rewired's) and only
// falls back to the host's resolver when that server has no answer.

#include <cstdint>
#include <string>

namespace ps2x::net
{
    // True once the socket layer is usable (WSAStartup on Windows); safe to call repeatedly.
    bool ensureSockets();

    // The DNS server lookups go to first (dotted IPv4). Empty = only the host's resolver.
    void setDnsServer(const std::string &dottedIpv4);
    std::string dnsServer();

    // Resolves a host name or a dotted address to an IPv4 address in network byte order.
    // Returns false when neither the configured server nor the host resolver has an answer.
    bool resolveIpv4(const std::string &name, uint32_t &addressNetworkOrder);

    // The same, as a dotted string ("" on failure).
    std::string resolveToString(const std::string &name);

    // The host's LAN IPv4 address as seen by the route to the internet (dotted), "0.0.0.0" if none.
    std::string localIpv4();

    std::string toDotted(uint32_t addressNetworkOrder);
    bool parseDotted(const std::string &text, uint32_t &addressNetworkOrder);

    // Non-blocking sockets behind small integer ids (>= 0; -1 = failed), so that callers need no
    // platform socket headers - the runtime's translation units also include raylib, whose names
    // collide with <windows.h>. Addresses in network byte order, ports in host order.
    enum class IoResult
    {
        Ok,         // `count` bytes moved (0 = nothing to do right now)
        Closed,     // the peer closed or reset the connection
        Failed,
    };

    int32_t tcpConnect(uint32_t address, uint16_t port, int timeoutMs); // blocks up to timeoutMs
    int32_t tcpListen(uint16_t port);  // becomes its first accepted connection (see streamRecv)
    int32_t udpOpen(uint16_t port);    // bound to 0.0.0.0:port
    void closeSocket(int32_t id);
    IoResult streamRecv(int32_t id, void *buffer, size_t length, size_t &count);
    IoResult streamSend(int32_t id, const void *buffer, size_t length, size_t &count);
    IoResult datagramSend(int32_t id, uint32_t address, uint16_t port, const void *buffer, size_t length, size_t &count);
    IoResult datagramRecv(int32_t id, void *buffer, size_t length, size_t &count, uint32_t &fromAddress, uint16_t &fromPort);

    // ICMP echo on a worker thread; replies are collected for pollPing. False if unsupported.
    bool pingAsync(uint32_t address, uint16_t id);
    bool pollPing(uint32_t &address, uint16_t &id);
}
