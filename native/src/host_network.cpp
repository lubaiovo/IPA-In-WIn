#include "host_network.h"
#include "network_interfaces.h"
#include "socket_info.h"
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#include <mswsock.h>
#include <iphlpapi.h>
#include <icmpapi.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <cstdio>
#include <deque>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>

namespace ipa {
namespace {
// xnu-10002.81.5 bsd/sys/errno.h. Never expose Winsock's numeric ABI.
int darwin_error(int e) {
    switch (e) {
    case 0: return 0;
    case WSAEINTR: return 4; case WSAEBADF: return 9; case WSAEACCES: return 13;
    case WSAEFAULT: return 14; case WSAEINVAL: return 22; case WSAEMFILE: return 24;
    case WSAEWOULDBLOCK: return 35; case WSAEINPROGRESS: return 36; case WSAEALREADY: return 37;
    case WSAENOTSOCK: return 38; case WSAEDESTADDRREQ: return 39; case WSAEMSGSIZE: return 40;
    case WSAEPROTOTYPE: return 41; case WSAENOPROTOOPT: return 42; case WSAEPROTONOSUPPORT: return 43;
    case WSAESOCKTNOSUPPORT: return 44; case WSAEOPNOTSUPP: return 102; case WSAEPFNOSUPPORT: return 46;
    case WSAEAFNOSUPPORT: return 47; case WSAEADDRINUSE: return 48; case WSAEADDRNOTAVAIL: return 49;
    case WSAENETDOWN: return 50; case WSAENETUNREACH: return 51; case WSAENETRESET: return 52;
    case WSAECONNABORTED: return 53; case WSAECONNRESET: return 54; case WSAENOBUFS: return 55;
    case WSAEISCONN: return 56; case WSAENOTCONN: return 57; case WSAESHUTDOWN: return 58;
    case WSAETOOMANYREFS: return 59; case WSAETIMEDOUT: return 60; case WSAECONNREFUSED: return 61;
    case WSAELOOP: return 62; case WSAENAMETOOLONG: return 63;
    case WSAEHOSTDOWN: return 64; case WSAEHOSTUNREACH: return 65; case WSAENOTEMPTY: return 66;
    case WSAEPROCLIM: return 67; case WSAEUSERS: return 68; case WSAEDQUOT: return 69;
    case WSAESTALE: return 70; case WSAEREMOTE: return 71;
    case WSASYSNOTREADY: return 50; case WSA_OPERATION_ABORTED: return 89;
    case WSA_INVALID_PARAMETER: return 22; case WSA_NOT_ENOUGH_MEMORY: return 12;
    default: throw std::runtime_error("unimplemented Winsock error " + std::to_string(e));
    }
}
int last_error() { return darwin_error(WSAGetLastError()); }
// udp_usrreq.c udp_ctlinput finds the PCB of an ICMP error by both addresses:
// only a connected socket hears that a port is closed. Windows also tells an
// unconnected one, which then looks broken after a probe of a dead server.
void report_unreachable(SOCKET socket, bool connected) {
    BOOL report = connected;
    DWORD bytes = 0;
    WSAIoctl(socket, SIO_UDP_CONNRESET, &report, sizeof report, nullptr, 0, &bytes, nullptr, nullptr);
}
// Bits of Impl::receive_control; the IPv6 options use the same bits shifted by two.
constexpr unsigned kReceiveHops = 1, kReceiveClass = 2;
// IP_RECVPKTINFO (INP_PKTINFO): IPv4 only, after the IPv6 bits (<< 2).
constexpr unsigned kReceivePacketInfo = 16;
constexpr unsigned kReceivePacketInfo6 = 32; // IPV6_RECVPKTINFO (IN6P_PKTINFO)
constexpr unsigned kReceiveDestination = 64, kReceiveInterface = 128; // IP_RECVDSTADDR, IP_RECVIF
// xnu bsd/sys/socket.h cmsghdr {u32 len; s32 level; s32 type}; sbcreatecontrol
// makes a CMSG_SPACE record: cmsg_len excludes the 32-bit alignment padding.
void darwin_control(std::vector<uint8_t>& out, int level, int type, const void* data, uint32_t size) {
    const size_t at = out.size();
    out.resize(at + ((12 + size + 3) & ~size_t(3)));
    const uint32_t head[3] = {12 + size, uint32_t(level), uint32_t(type)};
    std::memcpy(out.data() + at, head, 12);
    std::memcpy(out.data() + at + 12, data, size);
}
// xnu bsd/netinet/in.h sockaddr_in and netinet6/in6.h sockaddr_in6:
// sin_len replaces the first byte of Windows' 16-bit family, IPv6 family is 30.
int host_address(std::span<const uint8_t> input, sockaddr_storage& out, int& size) {
    if (input.size() > 255) return 63;
    if (input.size() < 2) return 22;
    const int family = input[1] ? input[1] : input.size() == 16 ? 2 : 0;
    if (family != 2 && family != 30) return 47;
    size = family == 2 ? 16 : 28;
    if (input.size() < size_t(size)) return 22;
    std::memcpy(&out, input.data(), size);
    out.ss_family = family == 2 ? AF_INET : AF_INET6;
    return 0;
}
std::vector<uint8_t> guest_address(const sockaddr_storage& address, int size) {
    std::vector<uint8_t> out(size);
    std::memcpy(out.data(), &address, size);
    out[0] = uint8_t(size); out[1] = address.ss_family == AF_INET6 ? 30 : 2;
    return out;
}
std::vector<uint8_t> guest_ipv4(uint32_t address) { // network-order address, port 0
    std::vector<uint8_t> out(16);
    out[0] = 16; out[1] = 2;
    std::memcpy(out.data() + 4, &address, 4);
    return out;
}
// lo0 of a device without a network. The guest's unspecified local address is
// kept on the Windows loopback address, so nothing is offered to other hosts.
bool loopback_ipv4(uint32_t address) { return (ntohl(address) >> 24) == 127; }
void set_loopback(sockaddr_storage& a) {
    if (a.ss_family == AF_INET) reinterpret_cast<sockaddr_in&>(a).sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    else reinterpret_cast<sockaddr_in6&>(a).sin6_addr = in6addr_loopback;
}
bool unspecified(const sockaddr_storage& a) {
    return a.ss_family == AF_INET ? !reinterpret_cast<const sockaddr_in&>(a).sin_addr.s_addr
                                  : IN6_IS_ADDR_UNSPECIFIED(&reinterpret_cast<const sockaddr_in6&>(a).sin6_addr) != 0;
}
uint32_t mapped_ipv4(const sockaddr_storage& a) { // of an IPv4-mapped IPv6 address
    uint32_t v4;
    std::memcpy(&v4, reinterpret_cast<const uint8_t*>(&reinterpret_cast<const sockaddr_in6&>(a).sin6_addr) + 12, 4);
    return v4;
}
// in_pcbbind / in6_pcbbind: ifa_ifwithaddr finds 127.0.0.1 and ::1 only.
// tcp_usr_bind rejects multicast and broadcast before.
int offline_bind(const sockaddr_storage& a) {
    if (unspecified(a)) return 0;
    if (a.ss_family == AF_INET) {
        const uint32_t v4 = ntohl(reinterpret_cast<const sockaddr_in&>(a).sin_addr.s_addr);
        return v4 == INADDR_LOOPBACK ? 0 : v4 >> 28 == 14 || v4 == INADDR_BROADCAST ? 47 : 49;
    }
    const auto& v6 = reinterpret_cast<const sockaddr_in6&>(a).sin6_addr;
    if (IN6_IS_ADDR_LOOPBACK(&v6) || (IN6_IS_ADDR_V4MAPPED(&v6) && ntohl(mapped_ipv4(a)) == INADDR_LOOPBACK)) return 0;
    return IN6_IS_ADDR_MULTICAST(&v6) ? 47 : 49;
}
// in_pcbladdr / in6_pcbladdr: the unspecified destination is this device; no
// route is ENETUNREACH for IPv4, EHOSTUNREACH for IPv6 (in6_src.c selectroute).
int offline_destination(sockaddr_storage& a, bool datagram) {
    if (unspecified(a)) { set_loopback(a); return 0; }
    auto v4 = [&](uint32_t address) {
        const uint32_t host = ntohl(address);
        return loopback_ipv4(address) ? 0 : !datagram && (host >> 28 == 14 || host == INADDR_BROADCAST) ? 47 : 51;
    };
    if (a.ss_family == AF_INET) return v4(reinterpret_cast<sockaddr_in&>(a).sin_addr.s_addr);
    const auto& v6 = reinterpret_cast<sockaddr_in6&>(a).sin6_addr;
    if (IN6_IS_ADDR_LOOPBACK(&v6)) return 0;
    if (IN6_IS_ADDR_V4MAPPED(&v6)) return v4(mapped_ipv4(a));
    return !datagram && IN6_IS_ADDR_MULTICAST(&v6) ? 47 : 65;
}
uint16_t internet_checksum(const uint8_t* data, size_t size) { // RFC 1071, network order result
    uint32_t sum = 0;
    for (size_t i = 0; i + 1 < size; i += 2) sum += uint32_t(data[i]) << 8 | data[i + 1];
    if (size & 1) sum += uint32_t(data[size - 1]) << 8;
    while (sum >> 16) sum = (sum & 0xffff) + (sum >> 16);
    return htons(uint16_t(~sum));
}
// xnu-10002.81.5 netinet/ip_icmp.c icmp_dgram_usrreqs: an unprivileged
// SOCK_DGRAM / IPPROTO_ICMP socket. Unprivileged Windows code can send an
// echo request only through IcmpSendEcho, which builds the ICMP header itself;
// the guest's identifier and sequence are kept and each reply is rebuilt as
// rip_input delivers it.
struct IcmpChannel {
    std::mutex mutex;
    struct Datagram { std::vector<uint8_t> bytes, source; }; // source: a guest address
    std::deque<Datagram> received;
    uint64_t arrivals = 0;
    size_t capacity = 8192; // raw_ip.c RIPRCVQ, or SO_RCVBUF
    HANDLE handle = INVALID_HANDLE_VALUE;
    WSAEVENT event = WSA_INVALID_EVENT;
    std::array<uint32_t, 8> filter{~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u}; // ICMP6_FILTER_SETPASSALL
    // sbappendaddr: a full receive buffer drops the packet.
    void deliver(std::vector<uint8_t> packet, std::vector<uint8_t> source) {
        {
            std::lock_guard lock(mutex);
            size_t queued = 0;
            for (const auto& d : received) queued += d.bytes.size();
            if (queued + packet.size() > capacity) return;
            received.push_back({std::move(packet), std::move(source)});
            ++arrivals;
        }
        WSASetEvent(event);
    }
    ~IcmpChannel() { if (handle != INVALID_HANDLE_VALUE) IcmpCloseHandle(handle); }
};
// The source address the host would use toward `to` (network order).
uint32_t local_ipv4_toward(uint32_t to) {
    SOCKET probe = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (probe == INVALID_SOCKET) return 0;
    sockaddr_in target{}; target.sin_family = AF_INET; target.sin_port = htons(9); target.sin_addr.s_addr = to;
    sockaddr_in local{}; int size = sizeof local;
    uint32_t result = 0;
    if (!::connect(probe, reinterpret_cast<sockaddr*>(&target), sizeof target) &&
        !getsockname(probe, reinterpret_cast<sockaddr*>(&local), &size)) result = local.sin_addr.s_addr;
    closesocket(probe);
    return result;
}
// One echo exchange. ip_input converts ip_len and ip_off to host order and
// removes the header length from ip_len before rip_input queues the packet
// with its IP header (xnu-10002.81.5 netinet/ip_input.c). A timeout delivers
// nothing; an unreachable or time-exceeded report becomes that ICMP error,
// quoting the request's IP header and first eight ICMP bytes (icmp_error).
void icmp_exchange(std::shared_ptr<IcmpChannel> channel, uint32_t to, std::vector<uint8_t> request, uint8_t ttl, uint8_t tos) {
    const size_t payload = request.size() - 8;
    IP_OPTION_INFORMATION options{};
    options.Ttl = ttl; options.Tos = tos;
    // IcmpSendEcho: reply, data, 8 bytes for an ICMP error and an IO_STATUS_BLOCK (16 bytes on x64).
    std::vector<uint8_t> buffer(sizeof(ICMP_ECHO_REPLY) + payload + 8 + 16 + 64);
    if (!IcmpSendEcho(channel->handle, to, request.data() + 8, WORD(payload), &options,
                      buffer.data(), DWORD(buffer.size()), 4000)) return;
    const auto& reply = *reinterpret_cast<const ICMP_ECHO_REPLY*>(buffer.data());
    const uint32_t local = local_ipv4_toward(to);
    auto ip_header = [](uint8_t* out, uint16_t total, uint8_t hops, uint8_t service, uint32_t source, uint32_t destination) {
        out[0] = 0x45; out[1] = service;
        const uint16_t length = htons(total);
        std::memcpy(out + 2, &length, 2);
        out[8] = hops; out[9] = 1; // IPPROTO_ICMP
        std::memcpy(out + 12, &source, 4); std::memcpy(out + 16, &destination, 4);
        const uint16_t sum = internet_checksum(out, 20);
        std::memcpy(out + 10, &sum, 2);
    };
    std::vector<uint8_t> icmp;
    if (reply.Status == IP_SUCCESS) {
        icmp.assign(8, 0);
        std::memcpy(icmp.data() + 4, request.data() + 4, 4); // identifier, sequence
        const auto* data = static_cast<const uint8_t*>(reply.Data);
        if (data && reply.DataSize) icmp.insert(icmp.end(), data, data + reply.DataSize);
    } else {
        uint8_t type = 3, code;
        switch (reply.Status) {
        case IP_DEST_NET_UNREACHABLE: code = 0; break;
        case IP_DEST_HOST_UNREACHABLE: code = 1; break;
        case IP_DEST_PROT_UNREACHABLE: code = 2; break;
        case IP_DEST_PORT_UNREACHABLE: code = 3; break;
        case IP_TTL_EXPIRED_TRANSIT: type = 11; code = 0; break;
        case IP_TTL_EXPIRED_REASSEM: type = 11; code = 1; break;
        default: return; // no ICMP message reached this host
        }
        icmp.assign(8 + 20 + 8, 0);
        icmp[0] = type; icmp[1] = code;
        ip_header(icmp.data() + 8, uint16_t(20 + request.size()), ttl, tos, local, to);
        std::memcpy(icmp.data() + 28, request.data(), 8);
    }
    const uint16_t sum = internet_checksum(icmp.data(), icmp.size());
    std::memcpy(icmp.data() + 2, &sum, 2);
    if (icmp.size() > 0xffff - 20) return;
    std::vector<uint8_t> packet(20 + icmp.size());
    ip_header(packet.data(), uint16_t(packet.size()), reply.Options.Ttl, reply.Options.Tos, reply.Address, local);
    const uint16_t host_length = uint16_t(icmp.size()), host_offset = 0; // ip_input: host order, without the header
    std::memcpy(packet.data() + 2, &host_length, 2);
    std::memcpy(packet.data() + 6, &host_offset, 2);
    std::copy(icmp.begin(), icmp.end(), packet.begin() + 20);
    channel->deliver(std::move(packet), guest_ipv4(reply.Address));
}
// The same for ICMPv6. icmp6_rip6_input passes the message without the IPv6
// header, if ICMP6_FILTER lets its type through.
void icmp6_exchange(std::shared_ptr<IcmpChannel> channel, sockaddr_in6 from, sockaddr_in6 to, std::vector<uint8_t> request, uint8_t hops) {
    const size_t payload = request.size() - 8;
    IP_OPTION_INFORMATION options{};
    options.Ttl = hops;
    std::vector<uint8_t> buffer(sizeof(ICMPV6_ECHO_REPLY) + payload + 8 + 16 + 64);
    if (!Icmp6SendEcho2(channel->handle, nullptr, nullptr, nullptr, &from, &to, request.data() + 8, WORD(payload), &options,
                        buffer.data(), DWORD(buffer.size()), 4000)) return;
    const auto& reply = *reinterpret_cast<const ICMPV6_ECHO_REPLY*>(buffer.data());
    uint8_t source[16];
    std::memcpy(source, reply.Address.sin6_addr, 16);
    std::vector<uint8_t> message(8);
    if (reply.Status == IP_SUCCESS) {
        message[0] = 129; // ICMP6_ECHO_REPLY
        std::memcpy(message.data() + 4, request.data() + 4, 4); // identifier, sequence
        const auto* data = buffer.data() + sizeof(ICMPV6_ECHO_REPLY);
        message.insert(message.end(), data, data + payload);
    } else {
        switch (reply.Status) { // netinet/icmp6.h
        case IP_DEST_NO_ROUTE: message[0] = 1; message[1] = 0; break;
        case IP_DEST_PROHIBITED: message[0] = 1; message[1] = 1; break;
        case IP_DEST_SCOPE_MISMATCH: message[0] = 1; message[1] = 2; break;
        case IP_DEST_ADDR_UNREACHABLE: message[0] = 1; message[1] = 3; break;
        case IP_DEST_PORT_UNREACHABLE: message[0] = 1; message[1] = 4; break;
        case IP_TTL_EXPIRED_TRANSIT: message[0] = 3; message[1] = 0; break;
        case IP_TTL_EXPIRED_REASSEM: message[0] = 3; message[1] = 1; break;
        default: return; // no ICMPv6 message reached this host
        }
        // The error quotes the packet from its IPv6 header on, up to the minimum MTU.
        std::array<uint8_t, 40> header{0x60};
        header[4] = uint8_t(request.size() >> 8); header[5] = uint8_t(request.size());
        header[6] = IPPROTO_ICMPV6; header[7] = hops;
        std::memcpy(&header[8], &from.sin6_addr, 16);
        std::memcpy(&header[24], &to.sin6_addr, 16);
        message.insert(message.end(), header.begin(), header.end());
        message.insert(message.end(), request.begin(), request.begin() + std::min<size_t>(request.size(), 1280 - 40 - 48));
    }
    { // RFC 4443: the checksum covers a pseudo-header
        std::vector<uint8_t> summed(40 + message.size());
        std::memcpy(summed.data(), source, 16);
        std::memcpy(summed.data() + 16, &from.sin6_addr, 16);
        summed[34] = uint8_t(message.size() >> 8); summed[35] = uint8_t(message.size());
        summed[39] = IPPROTO_ICMPV6;
        std::copy(message.begin(), message.end(), summed.begin() + 40);
        const uint16_t sum = internet_checksum(summed.data(), summed.size());
        std::memcpy(message.data() + 2, &sum, 2);
    }
    {
        std::lock_guard lock(channel->mutex);
        if (!(channel->filter[message[0] >> 5] & (1u << (message[0] & 31)))) return;
    }
    std::vector<uint8_t> address(28);
    address[0] = 28; address[1] = 30;
    std::memcpy(&address[8], source, 16);
    if (IN6_IS_ADDR_LINKLOCAL(reinterpret_cast<const IN6_ADDR*>(source))) std::memcpy(&address[24], &reply.Address.sin6_scope_id, 4);
    channel->deliver(std::move(message), std::move(address));
}

// The online device without local-network permission. Keep the guest PCB names
// separate from the loopback transports. Compare IPv4 and mapped IPv4 together.
using Address = sockaddr_storage;
uint16_t& port_of(Address& a) { return reinterpret_cast<sockaddr_in&>(a).sin_port; }
uint16_t port_of(const Address& a) { return reinterpret_cast<const sockaddr_in&>(a).sin_port; }
int address_size(const Address& a) { return a.ss_family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6); }
Address unmap(const Address& a) {
    if (a.ss_family != AF_INET6 || !IN6_IS_ADDR_V4MAPPED(&reinterpret_cast<const sockaddr_in6&>(a).sin6_addr)) return a;
    Address v4{};
    v4.ss_family = AF_INET;
    port_of(v4) = port_of(a);
    reinterpret_cast<sockaddr_in&>(v4).sin_addr.s_addr = mapped_ipv4(a);
    return v4;
}
bool same_ip(const Address& a, const Address& b) {
    if (a.ss_family != b.ss_family) return false;
    if (a.ss_family == AF_INET)
        return reinterpret_cast<const sockaddr_in&>(a).sin_addr.s_addr == reinterpret_cast<const sockaddr_in&>(b).sin_addr.s_addr;
    const auto &x = reinterpret_cast<const sockaddr_in6&>(a), &y = reinterpret_cast<const sockaddr_in6&>(b);
    return IN6_ADDR_EQUAL(&x.sin6_addr, &y.sin6_addr) && (!x.sin6_scope_id || !y.sin6_scope_id || x.sin6_scope_id == y.sin6_scope_id);
}
bool on_loopback(const Address& a) {
    return a.ss_family == AF_INET ? loopback_ipv4(reinterpret_cast<const sockaddr_in&>(a).sin_addr.s_addr)
                                 : IN6_IS_ADDR_LOOPBACK(&reinterpret_cast<const sockaddr_in6&>(a).sin6_addr) != 0;
}
void project_loopback(Address& a) {
    if (on_loopback(unmap(a))) return;
    if (a.ss_family == AF_INET6) {
        auto& six = reinterpret_cast<sockaddr_in6&>(a);
        six.sin6_scope_id = 0;
        if (IN6_IS_ADDR_V4MAPPED(&six.sin6_addr)) {
            const uint32_t lo = htonl(INADDR_LOOPBACK);
            std::memcpy(reinterpret_cast<uint8_t*>(&six.sin6_addr) + 12, &lo, 4);
            return;
        }
    }
    set_loopback(a);
}
bool multicast(const Address& a) {
    return a.ss_family == AF_INET ? ntohl(reinterpret_cast<const sockaddr_in&>(a).sin_addr.s_addr) >> 28 == 14
                                 : IN6_IS_ADDR_MULTICAST(&reinterpret_cast<const sockaddr_in6&>(a).sin6_addr) != 0;
}
// The very same addresses (and scope ids) as getifaddrs, never a subnet
// test: a remote server can have the same port as a listener.
uint32_t device_index(const NetworkAddresses& device, const Address& a) {
    for (const auto& ip : device.list) {
        Address local{}; int length = 0;
        if (!host_address(ip.bytes, local, length) && same_ip(a, local)) return ip.index;
    }
    return 0;
}
uint32_t device_index(const Address& a) { return device_index(*network_addresses(true), a); }
// Wakes the worker of one HostNetwork for groups of UDP flows. The worker
// alone resets them, so they are never shared between processes.
struct FlowSignals {
    // Bound the worker wait set independently of the number of guest
    // sockets. Only split large flow sets. A group wakeup is a hint for
    // all sockets sharing that group, never a reference to an individual fd.
    static constexpr unsigned groups = 16;
    std::array<WSAEVENT, groups> signals{};
    std::array<std::atomic<uint64_t>, groups> epochs{};
    std::once_flag init;
    std::atomic<bool> enabled{false};

    void start_groups(WSAEVENT wake) {
        std::call_once(init, [&] {
            for (auto& signal : signals) {
                signal = CreateEventW(nullptr, TRUE, FALSE, nullptr);
                if (!signal) return; // keep the single-event poll path
            }
            enabled.store(true, std::memory_order_release);
            WSASetEvent(wake); // rebuild the worker wait set
        });
    }
    ~FlowSignals() {
        for (auto signal : signals) if (signal) CloseHandle(signal);
    }
    void reset(unsigned i) {
        // An odd epoch covers the interval during which the manual-reset
        // event can disappear from a concurrent zero-time wait.
        epochs[i].fetch_add(1);
        WSAResetEvent(signals[i]);
        epochs[i].fetch_add(1);
    }
};
}

// The TCP and UDP ports of a device (tcbinfo, udbinfo). Every process of the
// device has a HostNetwork of its own, and all of them share this table. A
// binding belongs to its HostSocket and leaves the table with it.
struct LocalPorts {
    struct Pair { Address local, peer; };
    struct Packet {
        Pair names;
        uint32_t index;
        int ttl, tos;
        std::vector<uint8_t> bytes;
    };
    struct Binding {
        Address address{};
        uint16_t transport = 0;
        bool udp = false, dual = false, listening = false, reuse = false, reuse_address = false;
        uint32_t uid = 0; // the socket credential at creation
        bool anonymous = false; // INP_ANONPORT
        Address remote{};
        std::shared_ptr<void> wake; // the event of the HostNetwork that serves this socket
        // Copy names into the listener before accept, even if the client
        // closes before the network worker drains the completed connections.
        std::map<std::pair<int, uint16_t>, Pair> clients;
        std::deque<Packet> packets;
        size_t queued = 0, staged = 0, capacity = kUdpReceiveSpace;
        // Writers append under the table lock. The sole consumer (under
        // the socket lock) needn't take that lock for an empty local queue.
        std::atomic<uint64_t> arrivals{0};
    };
    // Only ever taken AFTER a socket lock. No peer socket locks or callbacks
    // under this lock. Removal and close serialize with lookup and bind.
    // The callers take the addresses of the device before the lock.
    std::mutex mutex;
    std::vector<Binding*> bindings;
    // Preserve insertion order among shared PCBs without searching unrelated
    // ports on every outbound datagram.
    std::unordered_map<uint16_t, std::vector<Binding*>> by_port;

    // xnu-10002.81.5 in_pcb.c:1022-1052 and in6_pcb.c:398-438:
    // before considering reuse, compare credentials with the best wildcard
    // match. in{,6}_pcblookup_local prefers fewer wildcards, newest on a tie.
    static bool other_user(const std::vector<Binding*>& peers, const Binding& b, int family) {
        const Binding* best = nullptr;
        int score = 3; // in_pcblookup_local: matchwild
        const bool any = unspecified(b.address);
        for (const auto* p : peers) {
            if (p->udp != b.udp || (p->address.ss_family != family && !(family == AF_INET && p->dual))) continue;
            const bool wild = unspecified(p->address);
            if (!any && !wild && !same_ip(b.address, p->address)) continue;
            const int rank = int(p->remote.ss_family != 0) + int(wild != any);
            if (rank <= score) best = p, score = rank;
        }
        if (!best || best->uid == b.uid) return false;
        if (family == AF_INET6) return !any || !unspecified(best->address) || !best->reuse;
        if (b.dual) return !best->reuse && (!unspecified(best->address) || best->dual);
        return !any || !unspecified(best->address);
    }
    // xnu-10002.81.5 bsd/netinet/in_pcb.c in_pcbbind and netinet6/in6_pcb.c
    // in6_pcbbind: either reuse bit disables the wildcard lookup. Exact
    // unicast duplicates still need SO_REUSEPORT on both PCBs. For multicast
    // SO_REUSEADDR also counts. Keep the existing stream-sharing boundary.
    int check(const Binding& b) const {
        if (!port_of(b.address)) return 0;
        const auto it = by_port.find(port_of(b.address));
        if (it == by_port.end()) return 0;
        if (!b.anonymous && b.uid && !multicast(b.address) &&
            (other_user(it->second, b, b.address.ss_family) || (b.dual && other_user(it->second, b, AF_INET))))
            return 48; // EADDRINUSE
        for (const auto* p : it->second) {
            if (p->udp != b.udp) continue;
            const bool cross = p->address.ss_family != b.address.ss_family;
            if (cross && !p->dual && !b.dual) continue;
            // in6_pcbbind also looks up IPv4 for ::, except that an
            // existing AF_INET wildcard of another domain may coexist.
            const bool both_any = unspecified(p->address) && unspecified(b.address);
            if (cross && b.dual && both_any) continue;
            if (!both_any && !same_ip(p->address, b.address)) {
                if (!unspecified(p->address) && !unspecified(b.address)) continue;
                if (b.reuse_address || b.reuse) continue;
            }
            if ((b.reuse_address || b.reuse) && p->remote.ss_family) continue;
            if (multicast(b.address) && b.reuse_address && (p->reuse_address || p->reuse)) continue;
            if (!p->reuse || !b.reuse) return 48;
            if (!b.udp) return -1;
        }
        return 0;
    }
    Binding* find(const NetworkAddresses& device, const Address& dest, bool udp, uint32_t& index, const Address* source = nullptr) const {
        Binding* best = nullptr;
        const auto it = by_port.find(port_of(dest));
        if (it == by_port.end()) return nullptr;
        for (auto* p : it->second) {
            if (p->udp != udp || (!udp && !p->listening)) continue;
            if (p->address.ss_family != dest.ss_family && !p->dual) continue;
            if (!same_ip(p->address, dest) && !unspecified(p->address)) continue;
            // udp_input: a connected PCB matching both endpoints takes
            // priority over an unconnected one on the same port.
            if (source && p->remote.ss_family) {
                if (!same_ip(p->remote, *source) || port_of(p->remote) != port_of(*source)) continue;
                best = p;
                break;
            }
            if (!best || (unspecified(best->address) && (!unspecified(p->address) || best->dual))) best = p;
        }
        if (!best || on_loopback(dest)) return best;
        if (multicast(dest) || !(index = device_index(device, dest))) return nullptr;
        return best;
    }
};
std::shared_ptr<LocalPorts> make_local_ports() { return std::make_shared<LocalPorts>(); }

struct HostSocket::Impl {
    SOCKET socket = INVALID_SOCKET;
    std::mutex mutex;
    State status;
    bool datagram = false, connected = false, bound = false, listener = false, shut_read = false, shut_write = false;
    bool dropped = false; // a stream that failed: soisdisconnected
    WSAEVENT event = WSA_INVALID_EVENT;
    std::shared_ptr<void> wake; // keeps the event for the other processes that send to this socket
    std::function<void(const std::shared_ptr<HostSocket>&)> register_socket;
    // in_pcbbind: a port that another socket of the device holds without SO_REUSEPORT.
    std::function<bool(const sockaddr_storage&, const HostSocket*)> port_refused;
    bool shares_port() { std::lock_guard lock(mutex); return datagram && !icmp && reuse_port; }
    bool trace = false;
    // Report the actual Winsock binding, before projecting it to guest names.
    void trace_endpoint(const char* action, SOCKET fd, const Address* destination = nullptr) const {
        if (!trace || fd == INVALID_SOCKET) return;
        auto format = [](const Address& a) {
            if (!a.ss_family) return std::string("-");
            char ip[INET6_ADDRSTRLEN]{};
            const auto* bytes = a.ss_family == AF_INET
                ? static_cast<const void*>(&reinterpret_cast<const sockaddr_in&>(a).sin_addr)
                : static_cast<const void*>(&reinterpret_cast<const sockaddr_in6&>(a).sin6_addr);
            inet_ntop(a.ss_family, bytes, ip, sizeof ip);
            return "[" + std::string(ip) + "]:" + std::to_string(ntohs(port_of(a)));
        };
        Address local{}, remote{};
        int n = sizeof local;
        if (getsockname(fd, reinterpret_cast<sockaddr*>(&local), &n)) local = {};
        n = sizeof remote;
        if (destination) remote = *destination;
        else if (getpeername(fd, reinterpret_cast<sockaddr*>(&remote), &n)) remote = {};
        std::fprintf(stderr, "[winsock] %s socket=%llu %s local=%s peer=%s multicast=%d\n",
                     action, static_cast<unsigned long long>(fd), datagram ? "UDP" : "TCP",
                     format(local).c_str(), format(remote).c_str(), remote.ss_family && multicast(unmap(remote)));
    }
    bool loopback_groups = false; // IP_MULTICAST_IF is lo0
    bool loopback_v4 = false;
    ADDRESS_FAMILY connected_group = AF_UNSPEC;
    // A guest may use its own UDP discovery instead of DNSServiceBrowse.
    // With no grant there is no multicast egress except explicit lo0.
    // xnu-10002.81.5 ip_output.c and ip6_output.c: ENETUNREACH when
    // the outgoing interface cannot carry multicast.
    bool local_group(const Address& dest) const {
        if (dest.ss_family == AF_INET || IN6_IS_ADDR_V4MAPPED(&reinterpret_cast<const sockaddr_in6&>(dest).sin6_addr))
            return loopback_v4;
        if (!loopback_groups) return false;
        const auto scope = reinterpret_cast<const sockaddr_in6&>(dest).sin6_scope_id;
        DWORD lo = 0;
        return !scope || (!GetBestInterface(htonl(INADDR_LOOPBACK), &lo) && lo == scope);
    }
    int domain = 2;
    int32_t requested_mss = 0;
    uint32_t uid = 0;
    bool loopback_only = false; // HostNetwork's
    bool any_local = false;     // the guest's local address is unspecified
    std::shared_ptr<LocalPorts> ports;
    std::shared_ptr<FlowSignals> signals; // with ports
    std::unique_ptr<LocalPorts::Binding> binding;
    LocalPorts::Pair names{}; // projected endpoints of a connected socket
    uint64_t local_reads = 0;
    bool outbound_stream = false;
    uint16_t client_port = 0; // of the Windows socket, while a listener of the device has its names
    SOCKET active = INVALID_SOCKET; // connected UDP transport, if different
    // A UDP flow is a connected transport, never a wildcard receiver. Keep
    // this state off ordinary TCP and connected, implicitly bound UDP sockets.
    struct Peer {
        uint16_t family, port;
        uint32_t scope = 0;
        std::array<uint32_t, 4> ip{};
        explicit Peer(const Address& a) : family(a.ss_family), port(port_of(a)) {
            if (family == AF_INET) ip[0] = reinterpret_cast<const sockaddr_in&>(a).sin_addr.s_addr;
            else {
                const auto& six = reinterpret_cast<const sockaddr_in6&>(a);
                std::memcpy(ip.data(), &six.sin6_addr, sizeof six.sin6_addr);
                scope = six.sin6_scope_id; // an unspecified scope is not a hash wildcard
            }
        }
        bool operator==(const Peer&) const = default;
        struct Hash {
            size_t operator()(const Peer& p) const {
                size_t h = (size_t(p.family) << 16) | p.port;
                for (auto word : p.ip) h = h * 16777619u ^ word;
                return h * 16777619u ^ p.scope;
            }
        };
    };
    struct Flows {
        // Per guest socket resource budget, independent of FD_SETSIZE.
        // Group only when a single poll needs at least two fds per group.
        static constexpr size_t limit = 256;
        struct Entry { Peer peer; uint64_t used, changes; unsigned group_bit = 0; };
        std::unordered_map<Peer, SOCKET, Peer::Hash> by_peer;
        std::unordered_map<SOCKET, Entry> by_fd;
        uint64_t serial = 0;
        std::vector<WSAPOLLFD> poll;
        static constexpr unsigned groups = FlowSignals::groups;
        std::array<uint64_t, groups> seen{};
        std::array<std::vector<WSAPOLLFD>, groups> members;
        std::vector<WSAPOLLFD> candidates;
        unsigned dirty = 0;
        bool grouped = false;

        void group(FlowSignals& signals, WSAEVENT wake) {
            signals.start_groups(wake);
            if (!signals.enabled.load(std::memory_order_acquire)) return;
            for (const auto& [id, entry] : by_fd) {
                if (!assign(id, signals)) return;
            }
            grouped = true;
        }
        bool assign(SOCKET id, FlowSignals& signals) {
            const auto it = std::min_element(members.begin(), members.end(), [](const auto& a, const auto& b) {
                return a.size() < b.size();
            });
            const unsigned i = unsigned(it - members.begin());
            if (WSAEventSelect(id, signals.signals[i], FD_READ | FD_WRITE | FD_CLOSE)) return false;
            by_fd.at(id).group_bit = 1u << i;
            it->push_back({id, POLLRDNORM, 0});
            dirty |= 1u << i;
            return true;
        }
        std::span<WSAPOLLFD> inputs(FlowSignals& signals, SOCKET main, SOCKET companion) {
            if (!grouped) return poll;
            // Inspect signals not yet handled by the worker, then account
            // for any it already reset. Always include the loopback pair.
            constexpr unsigned all = (1u << groups) - 1;
            unsigned mask = std::exchange(dirty, 0u);
            // When several signals are pending one dense poll is cheaper
            // than enumerating the rest. Never skip the other groups.
            for (unsigned first = 0, hits = 0; first < groups && mask != all;) {
                const DWORD result = WaitForMultipleObjects(groups - first, signals.signals.data() + first, FALSE, 0);
                if (result == WAIT_TIMEOUT) break;
                if (result == WAIT_FAILED) return poll;
                if (++hits == 3) { mask = all; break; }
                first += result - WAIT_OBJECT_0;
                mask |= 1u << first;
                ++first;
            }
            for (unsigned i = 0; i < groups; ++i) {
                const auto epoch = signals.epochs[i].load();
                if ((epoch & 1) || epoch != seen[i]) mask |= 1u << i;
                seen[i] = epoch;
            }
            if (mask == all) return poll;
            candidates.clear();
            candidates.push_back({main, POLLRDNORM, 0});
            if (companion != INVALID_SOCKET) candidates.push_back({companion, POLLRDNORM, 0});
            for (unsigned i = 0; i < groups; ++i) {
                if (!(mask & (1u << i))) continue;
                const auto& batch = members[i];
                candidates.insert(candidates.end(), batch.begin(), batch.end());
            }
            return candidates;
        }
        ~Flows() {
            for (const auto& [fd, entry] : by_fd) closesocket(fd);
        }
        void touch(SOCKET fd, bool read = false) {
            if (auto it = by_fd.find(fd); it != by_fd.end()) {
                it->second.used = ++serial;
                // Keep backlogged groups for the next round, even before
                // the provider reasserts FD_READ for the remaining data.
                if (read) dirty |= it->second.group_bit;
            }
        }
        void insert(const Peer& peer, SOCKET fd, uint64_t changes) {
            by_peer.emplace(peer, fd);
            by_fd.emplace(fd, Entry{peer, ++serial, changes});
            poll.push_back({fd, POLLRDNORM, 0});
        }
        // The next datagram to this peer opens another transport. This one
        // still receives, like the wildcard PCB, until it is the oldest.
        void replace(SOCKET fd) {
            const auto it = by_peer.find(by_fd.at(fd).peer);
            if (it != by_peer.end() && it->second == fd) by_peer.erase(it);
        }
        int close(SOCKET fd) {
            if (closesocket(fd)) return last_error();
            replace(fd);
            by_fd.erase(fd);
            auto retired = [fd](const auto& p) { return p.fd == fd; };
            std::erase_if(poll, retired);
            if (grouped)
                for (auto& batch : members) if (std::erase_if(batch, retired)) break;
            return 0;
        }
    };
    std::unique_ptr<Flows> flows;
    SOCKET blocked = INVALID_SOCKET; // retry a would-block send on its own transport
    // One round of ready sources in reverse service order. INVALID_SOCKET
    // represents the local PCB queue. Only the socket mutex advances it.
    std::vector<SOCKET> ready_udp;
    // Closes the flow that the guest has not used for longest. Not an idle one
    // first: that may be a new peer whose answer is still on its way.
    int make_room() {
        SOCKET oldest = INVALID_SOCKET;
        uint64_t used = UINT64_MAX;
        for (const auto& [fd, entry] : flows->by_fd) {
            // A guest that has peeked keeps the same head.
            if (fd == active || fd == blocked || (!ready_udp.empty() && fd == ready_udp.back())) continue;
            if (entry.used < used) oldest = fd, used = entry.used;
        }
        if (oldest == INVALID_SOCKET) return 55;
        // A connected PCB takes none from another peer.
        if (binding && !connected) take_unread(oldest);
        std::erase(ready_udp, oldest);
        return flows->close(oldest);
    }
    // xnu-10002.81.5 udp_usrreq.c udp_input: one receive buffer for all peers.
    // Unread datagrams of a closed flow go to the queue of the PCB, up to its
    // receive space. Winsock has no TTL or TOS for a plain recv; the defaults
    // stand in for them.
    void take_unread(SOCKET fd) {
        std::array<char, 65536> bytes;
        LocalPorts::Pair names{};
        uint32_t index = 0;
        for (;;) {
            const int n = recv(fd, bytes.data(), int(bytes.size()), 0);
            if (n == SOCKET_ERROR) return;
            if (!names.peer.ss_family) {
                int size = sizeof names.local, peer_size = sizeof names.peer;
                if (getsockname(fd, reinterpret_cast<sockaddr*>(&names.local), &size) ||
                    getpeername(fd, reinterpret_cast<sockaddr*>(&names.peer), &peer_size)) return;
                names = {unmap(names.local), unmap(names.peer)};
                index = device_index(*network_addresses(), names.local);
            }
            const size_t charge = sizeof(LocalPorts::Packet) + size_t(n);
            std::lock_guard table(ports->mutex);
            if (binding->queued + binding->staged + charge > binding->capacity) return;
            binding->packets.push_back({names, index, 64, 0, {bytes.begin(), bytes.begin() + n}});
            binding->queued += charge;
            binding->arrivals.fetch_add(1, std::memory_order_release);
        }
    }
    SOCKET transport() const { return active == INVALID_SOCKET ? socket : active; }
    // A socket already bound to lo0 cannot send off-device. Remember the
    // successful Winsock options for its outbound transports. Never bind
    // an unconnected UDP receiver on a physical interface.
    std::map<std::pair<int, int>, DWORD> options;
    int set_option(int level, int option, const char* data, int size) {
        if (setsockopt(socket, level, option, data, size)) return SOCKET_ERROR;
        if (!ports || size != sizeof(DWORD) || (level == SOL_SOCKET && option == SO_REUSEADDR)) return 0;
        std::memcpy(&options[{level, option}], data, sizeof(DWORD));
        if (flows)
            for (const auto& [fd, entry] : flows->by_fd) setsockopt(fd, level, option, data, size);
        if (datagram && companion != INVALID_SOCKET && level == SOL_SOCKET)
            setsockopt(companion, level, option, data, size);
        return 0;
    }
    int outgoing(const Address& to, SOCKET& fd, bool permanent) {
        const Peer peer(to);
        // A connected transport keeps its source address. After a change of
        // the adapters or routes ask Windows once more which one it takes:
        // in_pcbladdr / in6_pcbladdr do that for each datagram of a PCB
        // that is not connected.
        const uint64_t changes = datagram ? network_changes() : 0;
        SOCKET old = INVALID_SOCKET;
        if (flows) {
            if (auto it = flows->by_peer.find(peer); it != flows->by_peer.end()) {
                if (flows->by_fd.at(it->second).changes == changes) {
                    fd = it->second;
                    flows->touch(fd);
                    return 0;
                }
                old = it->second;
            }
        }
        fd = ::socket(to.ss_family, datagram ? SOCK_DGRAM : SOCK_STREAM, 0);
        if (fd == INVALID_SOCKET) return last_error();
        auto failed = [&] {
            const int error = last_error();
            closesocket(fd);
            return error;
        };
        DWORD only = 0;
        if (domain == 30) {
            int length = sizeof only;
            if (getsockopt(socket, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<char*>(&only), &length) ||
                setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&only), sizeof only)) return failed();
        }
        const DWORD hops = 64;
        if (setsockopt(fd, domain == 30 ? IPPROTO_IPV6 : IPPROTO_IP, domain == 30 ? IPV6_UNICAST_HOPS : IP_TTL,
                       reinterpret_cast<const char*>(&hops), sizeof hops)) return failed();
        const int space = datagram ? kUdpReceiveSpace : send_capacity;
        if (setsockopt(fd, SOL_SOCKET, datagram ? SO_RCVBUF : SO_SNDBUF, reinterpret_cast<const char*>(&space), sizeof space)) return failed();
        for (const auto& [key, value] : options) {
            if (key.first == IPPROTO_IPV6 && key.second == IPV6_V6ONLY) continue;
            // Set while the socket was still dual. Windows refuses them on an
            // IPv6-only socket, which has no IPv4 datagrams to use them for.
            if (key.first == IPPROTO_IP && only) continue;
            if (setsockopt(fd, key.first, key.second, reinterpret_cast<const char*>(&value), sizeof value)) return failed();
        }
        if (WSAEventSelect(fd, event, FD_READ | FD_WRITE | FD_CLOSE | (datagram ? 0 : FD_CONNECT))) return failed();
        if (datagram) {
#ifdef IPA_TEST_LOOPBACK_FLOWS
            // udp_flows.c exercises connected transports on lo0 only.
            if (to.ss_family != AF_INET || !on_loopback(to)) { closesocket(fd); return 51; }
            sockaddr_in lo{};
            lo.sin_family = AF_INET;
            lo.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            if (::bind(fd, reinterpret_cast<sockaddr*>(&lo), sizeof lo)) return failed();
#else
            if (binding && !unspecified(binding->address) && !multicast(binding->address)) {
                const DWORD index = device_index(binding->address);
                if (index) {
                    const bool v4 = unmap(to).ss_family == AF_INET;
                    const DWORD value = v4 ? htonl(index) : index;
                    if (setsockopt(fd, v4 ? IPPROTO_IP : IPPROTO_IPV6, v4 ? IP_UNICAST_IF : IPV6_UNICAST_IF,
                                   reinterpret_cast<const char*>(&value), sizeof value)) return failed();
                }
            }
#endif
            report_unreachable(fd, permanent);
            if (::connect(fd, reinterpret_cast<const sockaddr*>(&to), address_size(to))) return failed();
            if (old != INVALID_SOCKET) {
                Address before{}, now{};
                int length = sizeof before, now_length = sizeof now;
                if (!getsockname(old, reinterpret_cast<sockaddr*>(&before), &length) &&
                    !getsockname(fd, reinterpret_cast<sockaddr*>(&now), &now_length) && same_ip(before, now)) {
                    closesocket(std::exchange(fd, old)); // the peer keeps seeing the same port
                    flows->by_fd.at(old).changes = changes;
                    flows->touch(old);
                    return 0;
                }
                flows->replace(old);
            }
            if (!flows) {
                flows = std::make_unique<Flows>();
                flows->poll.push_back({socket, POLLRDNORM, 0});
                if (companion != INVALID_SOCKET) flows->poll.push_back({companion, POLLRDNORM, 0});
            }
            if (const int error = flows->by_fd.size() >= Flows::limit ? make_room() : 0) {
                closesocket(fd);
                return error;
            }
            flows->insert(peer, fd, changes);
            if (flows->grouped) {
                if (!flows->assign(fd, *signals)) flows->grouped = false;
            } else if (flows->by_fd.size() == 2 * FlowSignals::groups) flows->group(*signals, event);
        } else {
            // Preserve the requested source port on an outbound TCP socket.
            // This descriptor must never reach listen(), even after failure.
            Address source = binding->address;
            if (unspecified(source)) {
                const auto dest = unmap(to);
                // INP_BOUND_IF: the source belongs to that interface.
                const bool v4 = dest.ss_family == AF_INET;
                const auto bound_if = options.find({v4 ? IPPROTO_IP : IPPROTO_IPV6, v4 ? IP_UNICAST_IF : IPV6_UNICAST_IF});
                const uint32_t scope = bound_if == options.end() ? 0 : v4 ? ntohl(bound_if->second) : bound_if->second;
                auto route = network_route(guest_address(dest, address_size(dest)), scope);
                int length = 0;
                if (!route || host_address(route->source, source, length)) { closesocket(fd); return 51; }
                port_of(source) = port_of(binding->address);
            }
            const auto bytes = guest_name(source, address_size(source));
            int length = 0;
            host_address(bytes, source, length);
            if (::bind(fd, reinterpret_cast<const sockaddr*>(&source), length)) {
                // The port came from lo0, and another program may have it on
                // this adapter. The guest did not ask for it.
                const int error = WSAGetLastError();
                port_of(source) = 0;
                if (!binding->anonymous || (error != WSAEADDRINUSE && error != WSAEACCES) ||
                    ::bind(fd, reinterpret_cast<const sockaddr*>(&source), length)) return failed();
            }
        }
        return 0;
    }
    std::vector<uint8_t> endpoint(bool peer, const Address& actual, int size) const {
        const auto& a = peer ? names.peer : names.local;
        if (a.ss_family) return guest_name(a, address_size(a));
        if (!peer && binding) return guest_name(binding->address, address_size(binding->address));
        return guest_name(actual, size);
    }
    // An IPv6 socket on :: without IPV6_V6ONLY also takes IPv4 connections:
    // loopback_only binds ::1, and this IPv4 listener on the same port beside it.
    SOCKET companion = INVALID_SOCKET;
    bool hidden_reuse = false; // SO_REUSEADDR of the guest, taken off Winsock for bind
    bool added_reuse = false;  // of Winsock only, for SO_REUSEPORT of the guest
    std::vector<uint8_t> guest_name(const sockaddr_storage& address, int size) const {
        if (domain != 30 || address.ss_family != AF_INET) return guest_address(address, size);
        const auto& v4 = reinterpret_cast<const sockaddr_in&>(address); // of the companion: ::ffff:a.b.c.d
        std::vector<uint8_t> out(28);
        out[0] = 28; out[1] = 30; out[18] = out[19] = 0xff;
        std::memcpy(&out[2], &v4.sin_port, 2);
        std::memcpy(&out[20], &v4.sin_addr, 4);
        return out;
    }
    // Gives an unbound socket the loopback address Windows would otherwise
    // choose from every interface (listen, sendto).
    int bind_loopback_if_needed() {
        if (bound || (!loopback_only && !ports)) return 0;
        sockaddr_storage address{};
        address.ss_family = domain == 30 ? AF_INET6 : AF_INET;
        return ports ? bind_local(address) : bind_any(address);
    }
    int bind_local(const Address& requested) {
        if (bound) return 22;
        auto pcb = std::make_unique<LocalPorts::Binding>();
        pcb->address = unmap(requested);
        pcb->udp = datagram;
        pcb->uid = uid;
        pcb->reuse = reuse_port;
        pcb->anonymous = !port_of(requested);
        pcb->wake = wake;
        if (datagram) {
            DWORD space = 0;
            int length = sizeof space;
            if (!getsockopt(socket, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<char*>(&space), &length)) pcb->capacity = space;
        }
        const auto& a = pcb->address;
        const bool group = multicast(a);
        const bool broadcast = a.ss_family == AF_INET && reinterpret_cast<const sockaddr_in&>(a).sin_addr.s_addr == INADDR_BROADCAST;
        if (!datagram && (group || broadcast)) return 47; // tcp_usr_bind
        if (!unspecified(a) && !on_loopback(a) && !group && !broadcast && !device_index(a)) return 49;
        DWORD only = 1, reuse = 0; int length = sizeof only;
        if (domain == 30 && getsockopt(socket, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<char*>(&only), &length)) return last_error();
        if (domain == 30 && only && a.ss_family == AF_INET) return 22;
        pcb->dual = domain == 30 && !only && unspecified(requested);
        if (getsockopt(socket, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<char*>(&reuse), &length)) return last_error();
        pcb->reuse_address = reuse != 0;

        std::lock_guard lock(ports->mutex);
        if (int e = ports->check(*pcb)) return e;
        Address local = requested;
        // A particular adapter has no claim on the same port of lo0. Give
        // it a private transport port, as for distinct overlapping PCBs.
        if (!unspecified(a) && !on_loopback(a)) port_of(local) = 0;
        else if (const auto it = ports->by_port.find(port_of(a)); datagram && reuse_port && port_of(a) && it != ports->by_port.end())
            for (const auto* p : it->second)
                if (p->udp && p->reuse && !p->remote.ss_family && same_ip(p->address, a)) port_of(local) = p->transport;
        // If distinct guest PCBs would land on the same physical tuple,
        // let Windows pick another loopback port. Actual shared UDP sockets
        // stay together for local multicast fan-out.
        for (const auto* p : ports->bindings)
            if (p->udp == datagram && port_of(local) == p->transport &&
                (p->dual || pcb->dual || p->address.ss_family == a.ss_family) &&
                (p->remote.ss_family || port_of(a) != port_of(p->address) || !same_ip(p->address, a))) port_of(local) = 0;
        const DWORD share = datagram && reuse_port;
        if (share != reuse && setsockopt(socket, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&share), sizeof share)) return last_error();
        int error = bind_any(local, pcb->dual);
        // No socket of this device has the port (check). Another Windows
        // program has it on lo0, or Windows reserves it: the guest port keeps
        // its number, and the table leads to the transport that is free.
        if ((error == 48 || error == 13) && port_of(local)) {
            port_of(local) = 0;
            error = bind_any(local, pcb->dual);
        }
        if (error) {
            if (share != reuse) setsockopt(socket, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse), sizeof reuse);
            return error == 13 && share ? 48 : error;
        }
        hidden_reuse = reuse && !share;
        added_reuse = share && !reuse;
        any_local = unspecified(requested);
        int size = sizeof local;
        if (getsockname(socket, reinterpret_cast<sockaddr*>(&local), &size)) {
            bound = false;
            return last_error();
        }
        pcb->transport = port_of(local);
        if (!port_of(a)) {
            port_of(pcb->address) = pcb->transport;
            // For a first sendto off-device, report the actual ephemeral
            // port of the outbound flow, not its loopback reservation.
            if (datagram && flows) {
                size = sizeof local;
                if (!getsockname(flows->by_fd.begin()->first, reinterpret_cast<sockaddr*>(&local), &size))
                    port_of(pcb->address) = port_of(local);
            }
            // The OS can hand out a physical port already in use as a
            // projected guest port. Implicit binds always use wild lookup
            // (in_pcbbind); keep that guest port exclusive.
            const bool save_reuse = pcb->reuse, save_address = pcb->reuse_address;
            pcb->reuse = pcb->reuse_address = false;
            for (size_t i = 0; i <= ports->bindings.size() && ports->check(*pcb); ++i) {
                const auto p = ntohs(port_of(a));
                port_of(pcb->address) = htons(p == 65535 ? 49152 : p + 1); // IANA dynamic range
            }
            pcb->reuse = save_reuse;
            pcb->reuse_address = save_address;
        }
        // A first external sendto creates its flow before the implicit
        // bind creates the IPv4 companion.
        if (flows && companion != INVALID_SOCKET) flows->poll.push_back({companion, POLLRDNORM, 0});
        ports->bindings.push_back(pcb.get());
        ports->by_port[port_of(a)].push_back(pcb.get());
        binding = std::move(pcb);
        return 0;
    }
    int bind_any(sockaddr_storage address, bool dual = false) {
        const int size = domain == 30 ? sizeof(sockaddr_in6) : sizeof(sockaddr_in);
        auto& port = reinterpret_cast<sockaddr_in&>(address).sin_port; // the same place in sockaddr_in6
        const bool chosen = port != 0;
        if (ports) project_loopback(address);
        else set_loopback(address);
        DWORD only = 1; int length = sizeof only;
        if (domain == 30 && getsockopt(socket, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<char*>(&only), &length)) return last_error();
        for (int attempt = 0;; ++attempt) {
            if (ports ? dual : domain == 30 && !datagram && !only) {
                sockaddr_in v4{}; v4.sin_family = AF_INET; v4.sin_port = chosen ? port : 0;
                v4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
                companion = ::socket(AF_INET, datagram ? SOCK_DGRAM : SOCK_STREAM, 0);
                if (companion == INVALID_SOCKET) return last_error();
                if (datagram) {
                    report_unreachable(companion, false);
                    const DWORD on = 1;
                    if (WSAEventSelect(companion, event, FD_READ | FD_WRITE | FD_CLOSE) ||
                        (reuse_port && setsockopt(companion, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&on), sizeof on)) ||
                        setsockopt(companion, IPPROTO_IP, IP_PKTINFO, reinterpret_cast<const char*>(&on), sizeof on)) {
                        const int error = last_error();
                        closesocket(std::exchange(companion, INVALID_SOCKET));
                        return error;
                    }
                }
                int name = sizeof v4;
                if (::bind(companion, reinterpret_cast<sockaddr*>(&v4), name)) {
                    const int error = last_error();
                    closesocket(std::exchange(companion, INVALID_SOCKET));
                    int reuse = 0, size_of = sizeof reuse;
                    getsockopt(socket, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<char*>(&reuse), &size_of);
                    // in6_pcbbind: the IPv4 listener of the same port is a conflict without SO_REUSEADDR.
                    if (ports || (!reuse && !hidden_reuse)) return error;
                } else {
                    getsockname(companion, reinterpret_cast<sockaddr*>(&v4), &name);
                    port = v4.sin_port;
                }
            }
            if (!::bind(socket, reinterpret_cast<sockaddr*>(&address), size)) break;
            const int error = last_error();
            if (companion != INVALID_SOCKET) closesocket(std::exchange(companion, INVALID_SOCKET));
            if (chosen || error != 48 || attempt == 16) return error;
            port = 0; // another program has the chosen port on ::1
        }
        trace_endpoint("bind", socket);
        trace_endpoint("bind", companion);
        any_local = bound = true;
        return 0;
    }
    // Guest TCP receive storage. Drain actual transport bytes up to this
    // high water, so a raised SO_RCVLOWAT waits without spinning on FD_READ.
    // Unread bytes survive a reduction of the configured high water.
    int32_t send_capacity = 1448 * 256, receive_capacity = 1448 * 384;
    int32_t note_low = 1, note_high = receive_capacity;
    bool usual_send_low = true;
    std::vector<uint8_t> incoming;
    size_t incoming_head = 0;
    // Windows FIONREAD returns one both for a lone empty UDP datagram
    // and for one byte. Peek at most once per head: MSG_PEEK can rearm
    // FD_READ even without consuming the record.
    int udp_head = -1;
    struct Datagram {
        std::vector<uint8_t> bytes, address, control;
        size_t charge() const { return sizeof(LocalPorts::Packet) + bytes.size(); }
    };
    std::deque<Datagram> collected;
    size_t collected_space = 0;
    // Take a finite snapshot, then serve one record per source before
    // polling again. A busy source cannot extend the current round. Even
    // recv(MSG_PEEK) without an earlier readiness check pins the same head.
    int choose_udp() {
        if (!binding || !ready_udp.empty()) return 0;
        const bool local = binding->arrivals.load(std::memory_order_acquire) != local_reads;
        const bool single = connected || (!flows && companion == INVALID_SOCKET);
        if (single && !local) {
            // Try the nonblocking recv itself, as on an unsplit socket.
            ready_udp.push_back(transport());
            return 0;
        }
        WSAPOLLFD pair[] = {{transport(), POLLRDNORM, 0}, {companion, POLLRDNORM, 0}};
        auto fds = !single && flows ? flows->inputs(*signals, socket, companion) : std::span(pair, single ? 1u : 2u);
        int n = WSAPoll(fds.data(), ULONG(fds.size()), 0);
        if (n == SOCKET_ERROR) {
            if (flows) flows->grouped = false;
            return last_error();
        }
        if (local) ready_udp.push_back(INVALID_SOCKET);
        for (const auto& p : fds) {
            if (!n) break;
            if (p.revents) {
                ready_udp.push_back(p.fd);
                --n;
            }
        }
        return ready_udp.empty() ? 35 : 0;
    }
    SOCKET udp_input() const { return ready_udp.empty() ? transport() : ready_udp.back(); }
    void advance_udp() {
        udp_head = -1;
        if (!ready_udp.empty()) ready_udp.pop_back();
    }
    // WSAPoll can report a source that then has nothing (a discarded
    // checksum). The datagrams of the others in this round still count.
    bool next_udp(int error) {
        advance_udp();
        return error == 35 && !ready_udp.empty();
    }
    // xnu-10002.81.5 ip_output.c:862-872 sets rcvif to the device
    // owning the destination. if_loop.c preserves it for ip_savecontrol.
    // A self-addressed packet has two guest addresses that collapse to
    // the same Windows loopback tuple. Queue the record, not a last-peer
    // mapping: MSG_PEEK, multiple interfaces and sender close must work.
    int send_local(const Address& dest, std::span<const uint8_t> data, bool& delivered) {
        uint32_t index = 0;
        const auto device = network_addresses();
        std::lock_guard table(ports->mutex);
        Address from = any_local ? dest : binding->address;
        port_of(from) = port_of(binding->address);
        auto* to = ports->find(*device, dest, true, index, &from);
        if (!to) return 0;
        if (on_loopback(dest) && port_of(dest) == to->transport && port_of(binding->address) == binding->transport &&
            (any_local || on_loopback(binding->address))) return 0;
        if (data.size() > (dest.ss_family == AF_INET ? 65507u : 65527u)) return 40;
        if (!index) index = device_index(*device, dest);
        delivered = true;
        const size_t charge = sizeof(LocalPorts::Packet) + data.size();
        if (to->queued + to->staged + charge > to->capacity) return 0; // udp_input: full receive buffer
        int ttl = 64, tos = 0, size = sizeof ttl;
        const bool six = dest.ss_family == AF_INET6;
        getsockopt(socket, six ? IPPROTO_IPV6 : IPPROTO_IP, six ? IPV6_UNICAST_HOPS : IP_TTL, reinterpret_cast<char*>(&ttl), &size);
        if (!six) getsockopt(socket, IPPROTO_IP, IP_TOS, reinterpret_cast<char*>(&tos), &size);
        to->packets.push_back({{dest, from}, index, ttl, tos, {data.begin(), data.end()}});
        to->queued += charge;
        to->arrivals.fetch_add(1, std::memory_order_release);
        WSASetEvent(to->wake.get()); // the receiver may be another process of the device
        return 0;
    }
    void receive_local(std::span<uint8_t> data, int flags, std::vector<uint8_t>& address, size_t& received,
                       bool* truncated, std::vector<uint8_t>* control, bool staging) {
        std::unique_lock table(ports->mutex);
        const auto& packet = binding->packets.front();
        const auto& dest = packet.names.local;
        address = guest_name(packet.names.peer, address_size(packet.names.peer));
        received = std::min(packet.bytes.size(), data.size());
        std::copy_n(packet.bytes.begin(), received, data.begin());
        if (truncated && received < packet.bytes.size()) *truncated = true;
        // ip_input.c ip_savecontrol / ip6_input.c ip6_savecontrol_v4, as
        // for the corresponding WSARecvMsg records below.
        if (control && receive_control && domain == 2) {
            const auto ip = reinterpret_cast<const sockaddr_in&>(dest).sin_addr.s_addr;
            const uint32_t info[] = {packet.index, 0, ip};
            if (receive_control & kReceiveDestination) darwin_control(*control, 0, 7, &ip, 4);
            if (receive_control & kReceiveInterface) {
                // IP_RECVIF can refresh the adapters. Do not hold the
                // device port table over that call. The socket lock keeps
                // this head in place and appends preserve deque references.
                const auto index = packet.index;
                table.unlock();
                const auto link = interface_link_address(index, true);
                table.lock();
                darwin_control(*control, 0, 20, link.data(), uint32_t(link.size()));
            }
            if (receive_control & kReceiveHops) darwin_control(*control, 0, 24, &packet.ttl, 1);
            if (receive_control & kReceivePacketInfo) darwin_control(*control, 0, 26, info, sizeof info);
            if (receive_control & kReceiveClass) darwin_control(*control, 0, 27, &packet.tos, 1);
        } else if (control && receive_control) {
            if (receive_control & kReceivePacketInfo6) {
                auto bytes = guest_name(dest, address_size(dest));
                std::memcpy(bytes.data() + 24, &packet.index, 4);
                darwin_control(*control, 41, 46, bytes.data() + 8, 20);
            }
            if (dest.ss_family == AF_INET6 && (receive_control & (kReceiveHops << 2))) darwin_control(*control, 41, 47, &packet.ttl, 4);
            if (receive_control & (kReceiveClass << 2)) darwin_control(*control, 41, 36, &packet.tos, 4);
        }
        if (!(flags & MSG_PEEK)) {
            // Moving a local record to the edge queue does not free space.
            if (staging) binding->staged += sizeof packet + packet.bytes.size();
            binding->queued -= sizeof packet + packet.bytes.size();
            binding->packets.pop_front();
            ++local_reads;
            advance_udp();
        }
    }
    // ip_input.c inetctlerrmap: PRC_UNREACH_PORT is ECONNREFUSED, which Windows
    // reports as WSAECONNRESET on a datagram socket.
    int transfer_error() const {
        const int error = last_error();
        return datagram && error == 54 ? 61 : error;
    }
    void take_event(SOCKET fd) {
        WSANETWORKEVENTS events{};
        if (!WSAEnumNetworkEvents(fd, nullptr, &events) && (events.lNetworkEvents & FD_WRITE)) ++status.write_sequence;
    }
    int peek_udp() {
        if (udp_head >= 0) return 0;
        if (const int e = choose_udp()) return e;
        std::array<char, 65536> packet;
        for (;;) {
            const SOCKET fd = udp_input();
            if (fd == INVALID_SOCKET) {
                std::lock_guard table(ports->mutex);
                udp_head = int(binding->packets.front().bytes.size());
                return 0;
            }
            take_event(fd);
            const int n = recv(fd, packet.data(), int(packet.size()), MSG_PEEK);
            if (n == SOCKET_ERROR) {
                const int error = transfer_error();
                if (next_udp(error)) continue;
                return error;
            }
            udp_head = n;
            return 0;
        }
    }
    void udp_events(Interest interest) {
        // uipc_socket.c soreceive / SO_NREAD (PR_ATOMIC). Report the
        // selected record, not Winsock's aggregate FIONREAD. A peek also
        // rearms FD_READ, so do not count its notification as a new head.
        const bool cached = udp_head >= 0;
        // An edge scan already sampled the sources. A second peek here
        // could report a racing arrival once now and once when collected.
        if (interest != Interest::ReadEdge && !shut_read && collected.empty()) {
            const int error = peek_udp();
            if (error && error != 35) {
                status.error = error;
                ++status.read_sequence;
            }
            if (!cached && udp_head >= 0) ++status.read_sequence;
        }
        status.bytes = collected.empty() ? std::max(0, udp_head) : int(collected.front().bytes.size());
        status.readable = shut_read || status.eof || status.error || !collected.empty() || udp_head >= 0;
        if (interest != Interest::Both) return;
        const SOCKET fd = blocked == INVALID_SOCKET ? transport() : blocked;
        WSANETWORKEVENTS events{};
        if (WSAEnumNetworkEvents(fd, nullptr, &events)) status.error = last_error();
        if (events.lNetworkEvents & FD_WRITE) ++status.write_sequence;
        if (events.lNetworkEvents & FD_CLOSE) {
            if (events.iErrorCode[FD_CLOSE_BIT]) status.error = darwin_error(events.iErrorCode[FD_CLOSE_BIT]);
            status.readable = status.eof = true;
            ++status.read_sequence;
            ++status.write_sequence;
        }
        fd_set writes{};
        FD_SET(fd, &writes);
        timeval now{};
        const int n = ::select(0, nullptr, &writes, nullptr, &now);
        if (n == SOCKET_ERROR) status.error = last_error();
        status.writable = shut_write || status.error || n > 0;
        if (status.error) status.readable = true;
        if (status.writable) blocked = INVALID_SOCKET;
    }
    uint64_t written = 0; // stream bytes accepted by send
    // connectx before the first write or read (SOF1_PRECONNECT_DATA), and what was
    // written before the connection stands.
    bool preconnect = false, limited = false;
    std::vector<uint8_t> early;
    size_t early_sent = 0;
    int flush_early() {
        while (early_sent < early.size()) {
            const int n = ::send(socket, reinterpret_cast<const char*>(early.data() + early_sent), int(early.size() - early_sent), 0);
            if (n == SOCKET_ERROR) return last_error();
            early_sent += size_t(n);
        }
        early.clear();
        early_sent = 0;
        return 0;
    }
    bool reuse_port = false;
    bool dont_fragment = false; // ip6_pcbopt IPV6_DONTFRAG (IP6PO_DONTFRAG)
    // ip_savecontrol options: kReceiveHops (IP_RECVTTL / IPV6_RECVHOPLIMIT), kReceiveClass (IP_RECVTOS / IPV6_RECVTCLASS).
    unsigned receive_control = 0;
    size_t backlog = 0;
    struct Pending {
        std::unique_ptr<Impl> child;
        std::vector<uint8_t> peer;
    };
    std::deque<Pending> pending;
    // SOCK_DGRAM / IPPROTO_ICMP: no Winsock socket. rip_attach reserves
    // RIPSNDQ / RIPRCVQ; in_pcballoc starts with ip_defttl (64).
    std::shared_ptr<IcmpChannel> icmp;
    uint64_t icmp_seen = 0;
    std::vector<uint8_t> icmp_peer; // a guest address
    int32_t icmp_ttl = 64, icmp_tos = 0, icmp_send_space = 8192;
    int32_t icmp_linger[2] = {0, 0};
    int32_t icmp6_options[5]{};
    ~Impl() {
        flows.reset();
        std::unique_lock<std::mutex> lock;
        if (binding) {
            lock = std::unique_lock(ports->mutex);
            std::erase(ports->bindings, binding.get());
            auto it = ports->by_port.find(port_of(binding->address));
            std::erase(it->second, binding.get());
            if (it->second.empty()) ports->by_port.erase(it);
        }
        if (socket != INVALID_SOCKET) closesocket(socket);
        if (companion != INVALID_SOCKET) closesocket(companion);
    }
    // The connection failed, so the listener never accepts it. Another
    // program can get the same port from Windows later.
    void forget_client() {
        if (!client_port) return;
        std::lock_guard table(ports->mutex);
        if (const auto it = ports->by_port.find(port_of(names.peer)); it != ports->by_port.end())
            for (auto* p : it->second)
                std::erase_if(p->clients, [&](const auto& client) {
                    return client.first.second == client_port && same_ip(client.second.peer, names.local) &&
                           port_of(client.second.peer) == port_of(names.local);
                });
        client_port = 0;
    }
    void refresh(Interest interest = Interest::Both, bool notification = false) {
        read_events(interest, notification);
        // A refused, reset or timed out stream is closed for good (tcp_drop,
        // soisdisconnected: SS_CANTRCVMORE and SS_CANTSENDMORE stay after so_error
        // is taken); a datagram error is temporary.
        if (!datagram && !icmp && !listener && status.error) dropped = true;
        if (dropped) status.eof = status.readable = status.writable = true;
        if (shut_read) status.bytes = 0; // sorflush discards queued datagrams too
        status.read_closed = shut_read || status.eof;
        status.write_closed = shut_write || dropped;
        status.disconnected = dropped || (connected && !datagram && status.read_closed && shut_write);
        status.connected = connected && !status.disconnected;
    }
    void read_events(Interest interest, bool notification) {
        if (icmp) {
            std::lock_guard lock(icmp->mutex);
            status.read_sequence += icmp->arrivals - icmp_seen;
            icmp_seen = icmp->arrivals;
            status.bytes = icmp->received.empty() ? 0 : icmp->received.front().bytes.size();
            status.readable = shut_read || !icmp->received.empty();
            status.writable = true;
            return;
        }
        if (datagram && ports && bound) {
            // The worker wakes waiters through changed() even when this
            // event belonged to a different socket. Only poll the sources
            // on guest demand, including the scan of a knote.
            if (!notification) udp_events(interest);
            return;
        }
        WSANETWORKEVENTS events{};
        if (WSAEnumNetworkEvents(socket, nullptr, &events)) {
            status.error = last_error(); return;
        }
        // The worker shares one event across all sockets. An idle stream
        // already drained to WSAEWOULDBLOCK will signal FD_READ/FD_CLOSE.
        // Explicit probes still refresh unconditionally. Keep probing the
        // companion listener, early writes and resized nonempty queues.
        if (notification && !events.lNetworkEvents && !datagram && !listener &&
            incoming.empty() && early.empty()) return;
        if (events.lNetworkEvents & FD_CONNECT) {
            status.connecting = false;
            status.error = darwin_error(events.iErrorCode[FD_CONNECT_BIT]);
            // A Windows filter (firewall, VPN) rejects the connection. An iOS app sees
            // a rejecting firewall as a refused connection: EACCES is only the missing
            // broadcast permission there. Network.framework depends on it to keep the
            // connection that it has made to another address of the host.
            if (status.error == 13) status.error = 61;
            connected = !status.error;
            if (!connected) forget_client();
            preconnect = false;
            if (std::exchange(limited, false)) { // TCP_CONNECTIONTIMEOUT ends with the connection
                const DWORD none = 0;
                setsockopt(socket, IPPROTO_TCP, TCP_MAXRT, reinterpret_cast<const char*>(&none), sizeof none);
            }
            ++status.write_sequence;
        }
        if (connected && !early.empty())
            if (const int error = flush_early(); error && error != 35) status.error = error;
        if (events.lNetworkEvents & FD_READ) ++status.read_sequence;
        if (events.lNetworkEvents & FD_WRITE) ++status.write_sequence;
        if (events.lNetworkEvents & FD_CLOSE) {
            if (datagram) status.eof = true;
            if (events.iErrorCode[FD_CLOSE_BIT]) status.error = darwin_error(events.iErrorCode[FD_CLOSE_BIT]);
            ++status.read_sequence; ++status.write_sequence;
        }
        if (listener) {
            // XNU filt_soread_common reports the number of queued connections.
            // Winsock exposes readiness but no queue length. Keep the completed
            // connections until the guest consumes them, bounded by its backlog.
            while (pending.size() < backlog) {
                sockaddr_storage peer{};
                int length = sizeof peer;
                auto child = std::make_unique<Impl>();
                child->socket = ::accept(socket, reinterpret_cast<sockaddr*>(&peer), &length);
                if (child->socket == INVALID_SOCKET && companion != INVALID_SOCKET && WSAGetLastError() == WSAEWOULDBLOCK) {
                    length = sizeof peer;
                    child->socket = ::accept(companion, reinterpret_cast<sockaddr*>(&peer), &length);
                }
                if (child->socket == INVALID_SOCKET) {
                    int error = last_error();
                    if (error != 35) status.error = error;
                    break;
                }
                child->event = event;
                child->wake = wake;
                child->domain = domain;
                child->loopback_only = loopback_only;
                child->reuse_port = reuse_port;
                child->dont_fragment = dont_fragment; // tcp_input: ip6_copypktopts of the listener
                child->connected = child->bound = true;
                child->send_capacity = send_capacity;
                child->receive_capacity = receive_capacity;
                if (WSAEventSelect(child->socket, event, FD_READ | FD_WRITE | FD_CLOSE)) {
                    status.error = last_error();
                    break;
                }
                if (binding) {
                    std::lock_guard table(ports->mutex);
                    auto& clients = binding->clients;
                    if (auto it = clients.find({peer.ss_family, port_of(peer)}); it != clients.end()) {
                        child->names = it->second;
                        clients.erase(it);
                    } else if (!any_local) {
                        child->names.local = binding->address;
                    }
                }
                auto name = child->endpoint(true, peer, length);
                pending.push_back({std::move(child), std::move(name)});
                ++status.read_sequence;
            }
            status.queued_connections = int(pending.size());
            status.readable = status.error || !pending.empty();
            status.writable = false;
            return;
        }
        if (!connected && !(datagram && bound)) {
            status.bytes = 0;
            status.readable = status.error != 0;
            status.writable = datagram || status.error != 0 || preconnect; // sowriteable
            return;
        }
        if (!datagram) {
            // Each read rearms FD_READ. Exhaust it into bounded guest storage
            // to EWOULDBLOCK, then the next arrival wakes HostNetwork again.
            while (!shut_read && !status.eof &&
                   incoming.size() - incoming_head < size_t(receive_capacity)) {
                std::array<uint8_t, 16384> bytes;
                const auto room = std::min(bytes.size(), size_t(receive_capacity) - (incoming.size()-incoming_head));
                const int n = recv(socket, reinterpret_cast<char*>(bytes.data()), int(room), 0);
                if (n == SOCKET_ERROR) {
                    const int error = last_error();
                    if (error != 35) status.error = error;
                    break;
                }
                if (!n) { status.eof = true; break; }
                if (incoming_head) {
                    incoming.erase(incoming.begin(), incoming.begin() + incoming_head);
                    incoming_head = 0;
                }
                incoming.insert(incoming.end(), bytes.begin(), bytes.begin()+n);
                ++status.read_sequence;
            }
        }
        // XNU 10002.81.5 bsd/kern/uipc_socket.c filt_soread_common:
        // stream data comes from the bounded receive queue, independent
        // of send space. Still consume network events and drain recv above
        // on every check, including FIN and errors. The next write poll
        // runs select even if FD_WRITE was consumed here.
        if (!datagram && interest == Interest::Read) {
            status.bytes = incoming.size() - incoming_head;
            status.readable = shut_read || status.eof || status.error || status.bytes != 0;
            return;
        }
        fd_set reads{}, writes{};
        FD_ZERO(&reads); FD_ZERO(&writes);
        FD_SET(socket, &reads); FD_SET(socket, &writes);
        timeval immediate{};
        if (::select(0, &reads, &writes, nullptr, &immediate) == SOCKET_ERROR) {
            status.error = last_error(); return;
        }
        u_long count = 0;
        if (datagram && ioctlsocket(socket, FIONREAD, &count)) status.error = last_error();
        status.bytes = datagram ? size_t(count) : incoming.size() - incoming_head;
        status.readable = shut_read || status.eof || status.error || (datagram ? FD_ISSET(socket, &reads) : status.bytes != 0);
        status.writable = shut_write || status.error || (early.empty() && (connected || datagram) && FD_ISSET(socket, &writes));
    }
};

struct HostNetwork::Impl {
    WSAEVENT event = WSA_INVALID_EVENT;
    std::atomic<bool> stopping{false};
    std::mutex mutex;
    std::vector<std::weak_ptr<HostSocket>> sockets;
    std::function<void(const std::string&)> changed;
    const bool loopback_only, trace;
    std::shared_ptr<LocalPorts> ports;
    std::shared_ptr<FlowSignals> signals;
    std::shared_ptr<void> wake; // the event
    std::thread worker;
    Impl(std::function<void(const std::string&)> callback, bool local, bool allow, std::shared_ptr<LocalPorts> device, bool log)
        : changed(std::move(callback)), loopback_only(local), trace(log) {
        if (!local && !allow) {
            ports = device ? std::move(device) : make_local_ports();
            signals = std::make_shared<FlowSignals>();
        }
        WSADATA data{};
        int error = WSAStartup(MAKEWORD(2, 2), &data);
        if (error) throw std::runtime_error("WSAStartup " + std::to_string(error));
        event = WSACreateEvent();
        if (event == WSA_INVALID_EVENT) { WSACleanup(); throw std::runtime_error("WSACreateEvent failed"); }
        wake.reset(event, [](HANDLE handle) { CloseHandle(handle); });
        worker = std::thread([this] {
            WSAEVENT handles[1 + FlowSignals::groups]{event};
            DWORD count = 1;
            // Read before the first call that needs it, where possible. That
            // call reports a failure.
            if (ports) try { network_addresses(); } catch (const std::exception&) {}
            try { while (!stopping) {
                if (count == 1 && signals && signals->enabled.load(std::memory_order_acquire)) {
                    std::copy(signals->signals.begin(), signals->signals.end(), handles + 1);
                    count += FlowSignals::groups;
                }
                const DWORD index = WSAWaitForMultipleEvents(count, handles, FALSE, WSA_INFINITE, FALSE);
                if (index == WSA_WAIT_FAILED)
                    throw std::runtime_error("WSAWaitForMultipleEvents " + std::to_string(WSAGetLastError()));
                if (stopping) break;
                if (index != WSA_WAIT_EVENT_0) {
                    // Only UDP flows use these signals. No stream refresh
                    // needed. Coalesce the remaining signaled groups.
                    unsigned i = index - WSA_WAIT_EVENT_0 - 1;
                    for (;;) {
                        signals->reset(i);
                        if (++i == FlowSignals::groups) break;
                        const auto next = WaitForMultipleObjects(FlowSignals::groups - i, handles + 1 + i, FALSE, 0);
                        if (next == WAIT_TIMEOUT || next == WAIT_FAILED) break;
                        i += next - WAIT_OBJECT_0;
                    }
                    changed({});
                    continue;
                }
                // Shared manual-reset event for other sockets. Reset BEFORE reading
                // each socket's recorded events; a concurrent arrival stays signaled.
                // Microsoft WSAEventSelect / WSAEnumNetworkEvents documentation.
                WSAResetEvent(event);
                std::vector<std::shared_ptr<HostSocket>> live;
                {
                    std::lock_guard lock(mutex);
                    std::erase_if(sockets, [&](auto& weak) {
                        auto socket = weak.lock();
                        if (socket) live.push_back(std::move(socket));
                        return weak.expired();
                    });
                }
                for (const auto& socket : live) {
                    // The callback never uses write readiness. A writer
                    // queries Both under the same lock before sleeping.
                    auto& transport = *socket->impl_;
                    std::lock_guard lock(transport.mutex);
                    transport.refresh(HostSocket::Interest::Read, true);
                }
                changed({});
            } } catch (const std::exception& e) { changed(e.what()); }
        });
    }
    ~Impl() {
        stop();
        WSACleanup();
    }
    void stop() {
        stopping = true; WSASetEvent(event);
        if (worker.joinable()) worker.join();
    }
};
HostNetwork::HostNetwork(std::function<void(const std::string&)> changed, bool loopback_only, bool local_network,
                         std::shared_ptr<LocalPorts> ports, bool trace)
    : impl_(std::make_unique<Impl>(std::move(changed), loopback_only, local_network, std::move(ports), trace)) {}
HostNetwork::~HostNetwork() = default;
void HostNetwork::stop() { impl_->stop(); }
void HostNetwork::wake() { WSASetEvent(impl_->event); }
std::shared_ptr<HostSocket> HostNetwork::open(int domain, int type, int& error, uint32_t uid) {
    auto socket = std::make_unique<HostSocket::Impl>();
    socket->datagram = type == 2;
    socket->uid = uid;
    socket->domain = domain;
    socket->trace = impl_->trace;
    socket->loopback_only = impl_->loopback_only;
    socket->ports = impl_->ports;
    socket->signals = impl_->signals;
    socket->wake = impl_->wake;
    socket->socket = ::socket(domain == 30 ? AF_INET6 : AF_INET, type == 2 ? SOCK_DGRAM : SOCK_STREAM, 0);
    if (socket->socket == INVALID_SOCKET) { error = last_error(); return {}; }
    if (domain == 30) {
        // in6_proto.c ip6_v6only = 0 (net.inet6.ip6.v6only): an IPv6 socket
        // also carries IPv4 through v4-mapped addresses until IPV6_V6ONLY.
        // Windows starts IPv6 sockets IPv6-only.
        const DWORD dual = 0;
        if (setsockopt(socket->socket, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&dual), sizeof dual)) {
            error = last_error(); return {};
        }
    }
    // in_pcballoc ip_defttl, in6_pcballoc ip6_defhlim: 64. Windows starts with 128.
    const DWORD hops = 64;
    if (setsockopt(socket->socket, domain == 30 ? int(IPPROTO_IPV6) : int(IPPROTO_IP), domain == 30 ? IPV6_UNICAST_HOPS : IP_TTL,
                   reinterpret_cast<const char*>(&hops), sizeof hops)) {
        error = last_error(); return {};
    }
    // Explicitly configure transport storage too: the guest queues and reported
    // capacities do not inherit provider-specific defaults. TCP leaves SO_RCVBUF
    // alone: setting it ends the window scaling of Windows, which stands for
    // tcp_input.c tcp_sbrcv_grow (up to 4 MiB), and holds a connection to
    // 556 KiB per round trip.
    const int32_t space = socket->datagram ? kUdpReceiveSpace : socket->send_capacity;
    if (setsockopt(socket->socket, SOL_SOCKET, socket->datagram ? SO_RCVBUF : SO_SNDBUF, reinterpret_cast<const char*>(&space),
                   sizeof space)) {
        error = last_error(); return {};
    }
    socket->trace_endpoint("open", socket->socket);
    if (socket->datagram) report_unreachable(socket->socket, false);
    socket->event = impl_->event;
    socket->register_socket = [owner=impl_.get()](const std::shared_ptr<HostSocket>& accepted) {
        std::lock_guard lock(owner->mutex); owner->sockets.push_back(accepted);
    };
    socket->port_refused = [owner=impl_.get()](const sockaddr_storage& wanted, const HostSocket* self) {
        std::vector<std::shared_ptr<HostSocket>> others;
        { std::lock_guard lock(owner->mutex); for (auto& s : owner->sockets) if (auto other = s.lock()) others.push_back(std::move(other)); }
        for (const auto& other : others) {
            if (other.get() == self) continue;
            auto& o = *other->impl_;
            std::lock_guard lock(o.mutex);
            if (!o.datagram || o.icmp || !o.bound || o.reuse_port) continue;
            sockaddr_storage name{};
            int size = sizeof name;
            if (getsockname(o.socket, reinterpret_cast<sockaddr*>(&name), &size) || name.ss_family != wanted.ss_family) continue;
            const auto &a = reinterpret_cast<const sockaddr_in&>(name), &b = reinterpret_cast<const sockaddr_in&>(wanted);
            const auto &a6 = reinterpret_cast<const sockaddr_in6&>(name), &b6 = reinterpret_cast<const sockaddr_in6&>(wanted);
            // The lookup without INPLOOKUP_WILDCARD: the same address and port. Offline, "any" is kept as loopback.
            if (!b.sin_port || a.sin_port != b.sin_port) continue;
            if (o.any_local ? unspecified(wanted) : name.ss_family == AF_INET ? a.sin_addr.s_addr == b.sin_addr.s_addr
                                                  : IN6_ADDR_EQUAL(&a6.sin6_addr, &b6.sin6_addr) != 0) return true;
        }
        return false;
    };
    if (WSAEventSelect(socket->socket, impl_->event, FD_READ | FD_WRITE | FD_CONNECT | FD_CLOSE | FD_ACCEPT)) {
        error = last_error(); return {};
    }
    auto result = std::shared_ptr<HostSocket>(new HostSocket(std::move(socket)));
    { std::lock_guard lock(impl_->mutex); impl_->sockets.push_back(result); }
    error = 0;
    return result;
}
std::shared_ptr<HostSocket> HostNetwork::open_icmp(int domain, int& error) {
    auto socket = std::make_unique<HostSocket::Impl>();
    socket->datagram = true;
    socket->domain = domain;
    socket->event = impl_->event;
    auto channel = std::make_shared<IcmpChannel>();
    channel->handle = domain == 30 ? Icmp6CreateFile() : IcmpCreateFile();
    if (channel->handle == INVALID_HANDLE_VALUE) { error = 55; return {}; } // ENOBUFS
    channel->event = impl_->event;
    socket->icmp = std::move(channel);
    socket->ports = impl_->ports;
    auto result = std::shared_ptr<HostSocket>(new HostSocket(std::move(socket)));
    { std::lock_guard lock(impl_->mutex); impl_->sockets.push_back(result); }
    error = 0;
    return result;
}
HostSocket::HostSocket(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
HostSocket::~HostSocket() = default;
void HostSocket::tcp_read_limits(int32_t low, int32_t high) {
    std::lock_guard lock(impl_->mutex);
    impl_->note_low = low;
    impl_->note_high = high;
}
void HostSocket::usual_send_low(bool usual) { std::lock_guard lock(impl_->mutex); impl_->usual_send_low = usual; }
bool HostSocket::usual_send_low() const { std::lock_guard lock(impl_->mutex); return impl_->usual_send_low; }
HostSocket::State HostSocket::tcp_read_note(int64_t watermark) {
    std::lock_guard lock(impl_->mutex);
    impl_->refresh(Interest::Read);
    auto out = impl_->status;
    // xnu-10002.81.5 uipc_socket.c filt_soread_common checks SO_ACCEPTCONN
    // dynamically, then EOF/error before NOTE_LOWAT (a signed 64-bit value).
    if (!impl_->listener && !out.read_closed && !out.error &&
        out.bytes < std::clamp<int64_t>(watermark, impl_->note_low, impl_->note_high))
        out.readable = false;
    return out;
}
// xnu-10002.81.5 udp_usrreq.c udp_input -> sbappendaddr, then
// uipc_socket2.c sowakeup. FIONREAD cannot distinguish a later empty
// record. Take the available records into the guest receive queue, in
// the same order and with the same ancillary data as recvmsg. This
// also rearms FD_READ on each source, including grouped transports.
void HostSocket::collect_datagrams() {
    const auto limit = impl_->binding ? impl_->binding->capacity : size_t(kUdpReceiveSpace);
    while (!impl_->shut_read && !impl_->status.error && (impl_->collected.empty() || impl_->collected_space < limit)) {
        int error = impl_->peek_udp();
        if (!error) {
            const auto length = size_t(impl_->udp_head);
            if (!impl_->collected.empty() && sizeof(LocalPorts::Packet) + length > limit - impl_->collected_space) break;
            Impl::Datagram packet;
            packet.bytes.resize(std::max<size_t>(1, length));
            size_t received = 0;
            const auto local = impl_->local_reads;
            error = receive_transport(packet.bytes, 0, packet.address, received, nullptr, &packet.control, true);
            if (!error) {
                packet.bytes.resize(received);
                if (impl_->binding && local == impl_->local_reads) {
                    std::lock_guard table(impl_->ports->mutex);
                    impl_->binding->staged += packet.charge();
                }
                impl_->collected.emplace_back(std::move(packet));
                impl_->collected_space += impl_->collected.back().charge();
                ++impl_->status.read_sequence;
                continue;
            }
        }
        if (error != 35) {
            impl_->status.error = error;
            ++impl_->status.read_sequence;
        }
        break;
    }
}
HostSocket::State HostSocket::state(int32_t read_target, Interest interest) {
    std::lock_guard lock(impl_->mutex);
    if (interest == Interest::ReadEdge) {
        if (impl_->ports && impl_->datagram && !impl_->icmp && impl_->bound) collect_datagrams();
        else interest = Interest::Read;
    }
    impl_->refresh(interest);
    auto out = impl_->status;
    // XNU 10002.81.5 uipc_socket.c filt_soread_common reports payload
    // bytes even though a zero-length record wakes the reader. Keep the
    // readiness bit independent of the returned byte count.
    if (interest == Interest::Read && impl_->datagram && !impl_->icmp &&
        impl_->collected.empty() && out.readable && !out.error && !out.read_closed && out.bytes == 1) {
        int error = impl_->peek_udp();
        if (!error) out.bytes = impl_->udp_head;
        else if (error != 35) out.error = error;
    }
    if (!impl_->datagram && !impl_->listener && out.bytes < std::max(1, read_target) &&
        !out.read_closed && !out.error) out.readable = false;
    return out;
}
int HostSocket::next_read_size(int32_t& bytes) {
    // uipc_socket.c SO_NREAD: PR_ATOMIC walks m_next of the first
    // record only. A stream instead reports the receive queue.
    std::lock_guard lock(impl_->mutex);
    impl_->refresh(Interest::Read);
    bytes = int32_t(impl_->status.bytes);
    if (!impl_->datagram || impl_->icmp || !impl_->status.readable ||
        impl_->status.error || impl_->shut_read || !impl_->collected.empty()) return 0;
    const int error = impl_->peek_udp();
    if (error == 35) { bytes = 0; return 0; }
    if (!error) bytes = impl_->udp_head;
    return error;
}
HostSocket::State HostSocket::observed_state() const { std::lock_guard lock(impl_->mutex); return impl_->status; }
HostSocket::Accounting HostSocket::accounting() const {
    std::lock_guard lock(impl_->mutex);
    const auto& s = impl_->status;
    Accounting out;
    out.datagram = impl_->datagram;
    out.listening = impl_->listener;
    // refresh() without reading network events: a local shutdown is current.
    const bool broken = impl_->dropped;
    out.read_closed = impl_->shut_read || s.eof || broken;
    out.write_closed = impl_->shut_write || broken;
    out.disconnected = broken || (impl_->connected && !impl_->datagram && out.read_closed && impl_->shut_write);
    out.connected = impl_->connected && !out.disconnected;
    out.connecting = s.connecting;
    out.bound = impl_->bound;
    out.error = s.error;
    out.queued = impl_->incoming.size() - impl_->incoming_head;
    if (impl_->datagram) {
        for (const auto& packet : impl_->collected) out.queued += packet.bytes.size();
        u_long pending = 0;
        if (!impl_->shut_read && !impl_->icmp) {
            // proc_info is a diagnostic snapshot of the whole socket, not
            // the next datagram. Never alter the selected head here.
            auto count = [&](SOCKET fd) {
                if (!ioctlsocket(fd, FIONREAD, &pending)) out.queued += pending;
            };
            if (impl_->connected) count(impl_->transport());
            else if (impl_->flows) {
                for (const auto& p : impl_->flows->poll) count(p.fd);
            } else {
                count(impl_->socket);
                if (impl_->companion != INVALID_SOCKET) count(impl_->companion);
            }
        }
        if (impl_->binding && !impl_->shut_read) {
            std::lock_guard table(impl_->ports->mutex);
            out.queued += impl_->binding->queued - sizeof(LocalPorts::Packet) * impl_->binding->packets.size();
        }
    }
    out.written = impl_->written;
    out.completed = impl_->pending.size();
    out.backlog = impl_->backlog;
    return out;
}
int HostSocket::bind(std::span<const uint8_t> address) {
    sockaddr_storage native{}; int size = 0;
    if (int e = host_address(address, native, size)) return e;
    if (native.ss_family != (impl_->domain == 30 ? AF_INET6 : AF_INET)) return 47;
    if (impl_->ports) {
        std::lock_guard lock(impl_->mutex);
        if (!impl_->icmp) return impl_->bind_local(native);
        // rip_bind only needs to validate the address. No UDP probe on a NIC.
        if (!unspecified(native) && !device_index(unmap(native))) return 49;
        impl_->bound = true;
        return 0;
    }
    const bool shares = impl_->shares_port();
    if (shares && impl_->port_refused && impl_->port_refused(native, this)) return 48;
    std::lock_guard lock(impl_->mutex);
    if (impl_->icmp) {
        // raw_ip.c rip_bind: only a local address (or INADDR_ANY) is accepted.
        const uint32_t requested = reinterpret_cast<sockaddr_in&>(native).sin_addr.s_addr;
        if (requested) {
            SOCKET probe = ::socket(AF_INET, SOCK_DGRAM, 0);
            if (probe == INVALID_SOCKET) return last_error();
            sockaddr_in local{}; local.sin_family = AF_INET; local.sin_addr.s_addr = requested;
            const bool usable = !::bind(probe, reinterpret_cast<sockaddr*>(&local), sizeof local);
            closesocket(probe);
            if (!usable) return 49; // EADDRNOTAVAIL
        }
        impl_->bound = true;
        return 0;
    }
    // XNU 10002.81.5 in_pcb.c::in_pcbbind / in6_pcb.c::in6_pcbbind
    // allow an occupied port only after checking both PCBs and credentials.
    // Winsock SO_REUSEADDR does not perform those checks. A sole binding can
    // use the normal transport; sharing must stop until we own a PCB registry.
    // Datagram sockets do share: port_refused has checked the sockets of this
    // device, and Windows delivers as udp_input does, multicast to every member,
    // the rest to the most specific address, then to the socket bound first.
    if (shares) {
        int on = 0, length = sizeof on;
        if (getsockopt(impl_->socket, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<char*>(&on), &length)) return last_error();
        impl_->added_reuse = !on;
        on = 1;
        if (setsockopt(impl_->socket, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&on), sizeof on)) return last_error();
    } else if (impl_->reuse_port) {
        int reuse_address = 0, length = sizeof reuse_address;
        if (getsockopt(impl_->socket, SOL_SOCKET, SO_REUSEADDR,
                       reinterpret_cast<char*>(&reuse_address), &length)) return last_error();
        if (reuse_address) {
            // With Winsock's option an occupied port looks free. Without it
            // this either is the sole binding or fails with EADDRINUSE.
            const int off = 0;
            if (setsockopt(impl_->socket, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&off), sizeof off)) return last_error();
            impl_->hidden_reuse = true;
        }
    }
    if (impl_->loopback_only) {
        if (const int error = offline_bind(native)) return error;
        if (unspecified(native)) {
            if (impl_->bound) return 22; // in_pcbbind: INP_LOCAL
            const int error = impl_->bind_any(native);
            return shares && error == 13 ? 48 : error == 48 && impl_->reuse_port && !shares ? -1 : error;
        }
    }
    if (::bind(impl_->socket, reinterpret_cast<sockaddr*>(&native), size)) {
        const int error = last_error(); // EACCES: a socket of another program that does not share
        return shares && error == 13 ? 48 : error == 48 && impl_->reuse_port && !shares ? -1 : error;
    }
    impl_->trace_endpoint("bind", impl_->socket);
    impl_->bound = true; return 0;
}
int HostSocket::multicast_group(Group change, uint32_t index, const std::vector<uint8_t>& group, const std::vector<uint8_t>& source) {
    // multicast.cpp keeps membership and source filters, and passes zero
    // only for lo0. Do not subscribe Winsock on any external adapter.
    if (impl_->ports && index && !impl_->icmp) return 0;
    // RFC 3678 options of ws2ipdef.h, the same for both families.
    static constexpr int names[] = {MCAST_JOIN_GROUP, MCAST_LEAVE_GROUP, MCAST_BLOCK_SOURCE, MCAST_UNBLOCK_SOURCE,
                                    MCAST_JOIN_SOURCE_GROUP, MCAST_LEAVE_SOURCE_GROUP};
    auto put = [](SOCKADDR_STORAGE& to, const std::vector<uint8_t>& from) {
        if (from.size() == 4) {
            to.ss_family = AF_INET;
            std::memcpy(&reinterpret_cast<sockaddr_in&>(to).sin_addr, from.data(), 4);
        } else {
            to.ss_family = AF_INET6;
            std::memcpy(&reinterpret_cast<sockaddr_in6&>(to).sin6_addr, from.data(), 16);
        }
    };
    if (!index && GetBestInterface(htonl(INADDR_LOOPBACK), reinterpret_cast<DWORD*>(&index))) return 49;
    GROUP_SOURCE_REQ request{};
    GROUP_REQ plain{};
    request.gsr_interface = plain.gr_interface = index;
    put(request.gsr_group, group);
    put(plain.gr_group, group);
    if (!source.empty()) put(request.gsr_source, source);
    std::lock_guard lock(impl_->mutex);
    if (impl_->icmp) return -1;
    if (setsockopt(impl_->socket, group.size() == 4 ? IPPROTO_IP : IPPROTO_IPV6, names[int(change)],
                   source.empty() ? reinterpret_cast<const char*>(&plain) : reinterpret_cast<const char*>(&request),
                   source.empty() ? int(sizeof plain) : int(sizeof request))) return last_error();
    return 0;
}
int HostSocket::multicast_interface(uint32_t index) {
    std::lock_guard lock(impl_->mutex);
    if (impl_->icmp) return -1;
    bool loopback = false;
    if ((impl_->loopback_only || impl_->ports) && index) {
        DWORD lo = 0;
        if (GetBestInterface(htonl(INADDR_LOOPBACK), &lo)) return 49;
        if (impl_->loopback_only) index = lo;
        loopback = index == lo;
    }
    const DWORD v4 = htonl(index), v6 = index;
    const bool six = impl_->domain == 30;
    // An IPv6 socket sends to groups of both kinds; one kind may have no address on the interface.
    const int second = impl_->set_option(IPPROTO_IP, IP_MULTICAST_IF, reinterpret_cast<const char*>(&v4), sizeof v4);
    impl_->loopback_v4 = loopback && !second;
    impl_->loopback_groups = false;
    if (six ? impl_->set_option(IPPROTO_IPV6, IPV6_MULTICAST_IF, reinterpret_cast<const char*>(&v6), sizeof v6) : second) return last_error();
    impl_->loopback_groups = loopback;
    return 0;
}
int HostSocket::multicast_hops(int hops) {
    std::lock_guard lock(impl_->mutex);
    if (impl_->icmp) return -1;
    const DWORD value = DWORD(hops);
    const bool six = impl_->domain == 30;
    return impl_->set_option(six ? IPPROTO_IPV6 : IPPROTO_IP, six ? IPV6_MULTICAST_HOPS : IP_MULTICAST_TTL,
                      reinterpret_cast<const char*>(&value), sizeof value) ? last_error() : 0;
}
int HostSocket::multicast_loop(bool on) {
    // The option belongs to the sender in XNU (ip_output, imo_multicast_loop) and to
    // the receiver in Windows. A socket that does not want to hear itself gets
    // that; other sockets of this computer still hear it.
    std::lock_guard lock(impl_->mutex);
    if (impl_->icmp) return -1;
    const DWORD value = on;
    const bool six = impl_->domain == 30;
    return impl_->set_option(six ? IPPROTO_IPV6 : IPPROTO_IP, six ? IPV6_MULTICAST_LOOP : IP_MULTICAST_LOOP,
                      reinterpret_cast<const char*>(&value), sizeof value) ? last_error() : 0;
}
int HostSocket::bind_interface(uint32_t index) {
    // ws2ipdef.h: IP_UNICAST_IF takes the index in network order, IPV6_UNICAST_IF in host order.
    std::lock_guard lock(impl_->mutex);
    if (impl_->icmp) return -1;
    const DWORD v4 = htonl(index), v6 = index;
    const int first = impl_->set_option(IPPROTO_IP, IP_UNICAST_IF, reinterpret_cast<const char*>(&v4), sizeof v4);
    if (impl_->domain == 30 ? impl_->set_option(IPPROTO_IPV6, IPV6_UNICAST_IF, reinterpret_cast<const char*>(&v6), sizeof v6) : first)
        return last_error();
    return 0;
}
bool HostSocket::listening() { std::lock_guard lock(impl_->mutex); return impl_->listener; }
int HostSocket::listen(int backlog) {
    std::lock_guard lock(impl_->mutex);
    impl_->refresh();
    // xnu-10002.81.5 uipc_socket.c::solisten, tcp_usrreq.c::tcp_usr_listen.
    if (impl_->datagram) return 102; // EOPNOTSUPP
    if (impl_->outbound_stream || impl_->connected || impl_->status.connecting || impl_->status.disconnected) return 22;
    if (const int error = impl_->bind_loopback_if_needed()) return error;
    if (impl_->ports && !impl_->binding) return 22; // only a successful loopback bind may reach listen
    if (!impl_->bound) {
        sockaddr_storage address{};
        address.ss_family = impl_->domain == 30 ? AF_INET6 : AF_INET;
        int length = impl_->domain == 30 ? sizeof(sockaddr_in6) : sizeof(sockaddr_in);
        if (::bind(impl_->socket, reinterpret_cast<sockaddr*>(&address), length)) return last_error();
        impl_->bound = true;
    }
    if (backlog <= 0 || backlog > 128) backlog = 128;
    if (::listen(impl_->socket, backlog)) return last_error();
    if (impl_->companion != INVALID_SOCKET &&
        (WSAEventSelect(impl_->companion, impl_->event, FD_ACCEPT) || ::listen(impl_->companion, backlog))) return last_error();
    impl_->trace_endpoint("listen", impl_->socket);
    impl_->trace_endpoint("listen", impl_->companion);
    impl_->backlog = backlog;
    impl_->bound = impl_->listener = true;
    if (impl_->binding) {
        std::lock_guard table(impl_->ports->mutex);
        impl_->binding->listening = true;
    }
    return 0;
}
std::shared_ptr<HostSocket> HostSocket::accept(std::vector<uint8_t>& address, int& error) {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->listener) { error = 22; return {}; }
    impl_->refresh();
    if (impl_->pending.empty()) {
        error = impl_->status.error ? std::exchange(impl_->status.error, 0) : 35;
        return {};
    }
    auto& connection = impl_->pending.front();
    auto result = std::shared_ptr<HostSocket>(new HostSocket(std::move(connection.child)));
    address = std::move(connection.peer);
    impl_->pending.pop_front();
    impl_->register_socket(result);
    error = 0;
    return result;
}
void HostSocket::connection_timeout(int32_t seconds) {
    // tcp_usrreq.c TCP_CONNECTIONTIMEOUT: t_keepinit. TCP_MAXRT of Windows is the time to
    // connect, but also that of a retransmission, so it is taken back when the connection stands.
    std::lock_guard lock(impl_->mutex);
    const DWORD limit = DWORD(seconds);
    if (impl_->connected || impl_->status.connecting) return;
    impl_->limited = !impl_->set_option(IPPROTO_TCP, TCP_MAXRT, reinterpret_cast<const char*>(&limit), sizeof limit);
}
int HostSocket::inline_urgent(bool on) {
    std::lock_guard lock(impl_->mutex);
    const BOOL value = on;
    return impl_->set_option(SOL_SOCKET, SO_OOBINLINE, reinterpret_cast<const char*>(&value), sizeof value) ? last_error() : 0;
}
std::array<uint32_t, 8> HostSocket::icmp6_filter() const {
    if (!impl_->icmp) return {};
    std::lock_guard lock(impl_->icmp->mutex);
    return impl_->icmp->filter;
}
void HostSocket::icmp6_filter(const std::array<uint32_t, 8>& filter) {
    if (!impl_->icmp) return;
    std::lock_guard lock(impl_->icmp->mutex);
    impl_->icmp->filter = filter;
}
int HostSocket::connect(std::span<const uint8_t> address, bool early) {
    sockaddr_storage native{}; int size = 0;
    if (int e = host_address(address, native, size)) return e;
    if (native.ss_family != (impl_->domain == 30 ? AF_INET6 : AF_INET)) return 47;
    std::lock_guard lock(impl_->mutex);
    Address destination = unmap(native);
    const bool group = impl_->ports && impl_->datagram && multicast(destination);
    if (group && !impl_->local_group(native)) return 51;
    if (impl_->icmp) { // raw_ip.c rip_connect, raw_ip6.c rip6_connect: records the foreign address
        impl_->icmp_peer = guest_address(native, size);
        impl_->connected = true;
        return 0;
    }
    impl_->refresh();
    if (impl_->status.connecting) return 37;
    if (impl_->dropped) { // tcp_usr_connect, INPCB_STATE_DEAD
        const int error = std::exchange(impl_->status.error, 0);
        return error ? error : 22;
    }
    if (impl_->connected && !impl_->datagram) return 56;
    if (impl_->loopback_only)
        if (const int error = offline_destination(native, impl_->datagram)) return error;
    std::unique_lock<std::mutex> table;
    LocalPorts::Binding* target = nullptr;
    SOCKET fd = impl_->socket;
    bool replace = false;
    if (impl_->ports) {
        if (impl_->listener || impl_->outbound_stream) return 22;
        // A zero UDP peer disconnects Winsock and removes its receive
        // filter. in_pcbladdr / in6_pcbladdr select this device instead.
        if (unspecified(destination)) {
            project_loopback(native);
            destination = unmap(native);
        }
        const auto device = network_addresses(true);
        table = std::unique_lock(impl_->ports->mutex);
        uint32_t index = 0;
        target = impl_->ports->find(*device, destination, impl_->datagram, index);
        // An ordinary outgoing connect keeps Winsock's implicit bind (and
        // the actual source port). A self-connected UDP socket must also
        // have a local PCB to receive datagrams sent to that source port.
        if (impl_->datagram && !impl_->bound && (target || on_loopback(destination))) {
            table.unlock();
            if (const int e = impl_->bind_loopback_if_needed()) return e;
            table.lock();
            target = impl_->ports->find(*device, destination, true, index);
        }
#ifdef IPA_TEST_LOOPBACK_FLOWS
        // Reconnecting the test client must also use the flow table.
        // Echo peers have no auxiliary flows and keep their lo0 socket.
        if (impl_->flows && on_loopback(destination)) {
            target = nullptr;
            table.unlock();
            if (const int e = impl_->outgoing(native, fd, true)) return e;
        } else
#endif
        if (target || on_loopback(destination)) {
            if (target) {
                port_of(native) = target->transport;
                project_loopback(native);
            }
            if (target && !on_loopback(destination)) {
                // IP_BOUND_IF belongs to the guest route. The redirected
                // transport must be free to take the Windows loopback route.
                const DWORD none = 0;
                const bool six = destination.ss_family == AF_INET6;
                const int level = six ? IPPROTO_IPV6 : IPPROTO_IP;
                const int option = six ? IPV6_UNICAST_IF : IP_UNICAST_IF;
                if (impl_->options.contains({level, option}) &&
                    setsockopt(fd, level, option, reinterpret_cast<const char*>(&none), sizeof none)) return last_error();
            }
            if (destination.ss_family == AF_INET && impl_->companion != INVALID_SOCKET) {
                fd = impl_->companion;
                native = unmap(native);
                size = address_size(native);
                if (!impl_->datagram) {
                    if (WSAEventSelect(fd, impl_->event, FD_READ | FD_WRITE | FD_CONNECT | FD_CLOSE)) return last_error();
                    replace = true;
                }
            }
        } else {
            table.unlock();
            if (impl_->binding && !on_loopback(impl_->binding->address)) {
                if (const int e = impl_->outgoing(native, fd, true)) return e;
                replace = !impl_->datagram;
            }
        }
    }
    const bool local = native.ss_family == AF_INET6 ? IN6_IS_ADDR_LOOPBACK(&reinterpret_cast<sockaddr_in6&>(native).sin6_addr) != 0
                                                    : reinterpret_cast<sockaddr_in&>(native).sin_addr.S_un.S_un_b.s_b1 == 127;
    if (local && !impl_->datagram) {
        // Windows repeats a refused SYN for two seconds. Darwin reports the first refusal.
        TCP_INITIAL_RTO_PARAMETERS once{TCP_INITIAL_RTO_NO_SYN_RETRANSMISSIONS, TCP_INITIAL_RTO_NO_SYN_RETRANSMISSIONS};
        DWORD bytes = 0;
        WSAIoctl(fd, SIO_TCP_INITIAL_RTO, &once, sizeof once, nullptr, 0, &bytes, nullptr, nullptr);
    }
    const bool ready = impl_->datagram && fd != impl_->socket && fd != impl_->companion;
    const int error = !ready && ::connect(fd, reinterpret_cast<sockaddr*>(&native), size) ? last_error() : 0;
    if (error && error != 35) {
        if (replace && fd != impl_->companion) closesocket(fd);
        return error;
    }
    if (replace) {
        if (fd == impl_->companion) impl_->companion = INVALID_SOCKET;
        closesocket(std::exchange(impl_->socket, fd));
        impl_->outbound_stream = true;
    }
    if (impl_->datagram) {
        impl_->blocked = INVALID_SOCKET;
        impl_->ready_udp.clear();
        impl_->udp_head = -1;
    }
    if (impl_->ports && (target || impl_->binding)) {
        Address source{}; int length = sizeof source;
        if (!getsockname(fd, reinterpret_cast<sockaddr*>(&source), &length)) {
            source = unmap(source);
            const auto physical = port_of(source);
            if (target) source = destination;
            port_of(source) = physical;
            if (impl_->binding) {
                if (!impl_->any_local) source = impl_->binding->address;
                port_of(source) = port_of(impl_->binding->address);
            }
            impl_->names = {source, destination};
            if (target && !impl_->datagram) {
                target->clients[{destination.ss_family, physical}] = {destination, source};
                impl_->client_port = physical;
            }
        }
        if (impl_->binding) {
            if (!table.owns_lock()) table.lock();
            impl_->binding->remote = destination;
            if (impl_->datagram) {
                if (impl_->active != INVALID_SOCKET && impl_->active != fd) report_unreachable(impl_->active, false);
                impl_->active = fd;
            }
        }
    }
    if (error == 35) {
        impl_->bound = true; impl_->status.connecting = true;
        impl_->preconnect = early && !impl_->datagram;
        return impl_->preconnect ? 0 : 36;
    }
    if (impl_->datagram) report_unreachable(fd, true);
    impl_->connected_group = group ? destination.ss_family : AF_UNSPEC;
    impl_->connected = impl_->bound = true;
    ++impl_->status.write_sequence;
    return 0;
}
int HostSocket::name(bool peer, std::vector<uint8_t>& address) {
    sockaddr_storage native{}; int size = sizeof native;
    std::lock_guard lock(impl_->mutex);
    if (impl_->icmp) {
        // in_getpeeraddr needs a foreign address; in_getsockaddr reports the
        // PCB's local address, which raw sockets fill only on bind.
        if (peer && !impl_->connected) return 57; // ENOTCONN
        if (peer) address = impl_->icmp_peer;
        else {
            address.assign(impl_->domain == 30 ? 28 : 16, 0);
            address[0] = uint8_t(address.size()); address[1] = uint8_t(impl_->domain);
        }
        return 0;
    }
    if (!peer && !impl_->bound && !impl_->connected && !impl_->status.connecting) {
        // XNU in_setsockaddr/in6_setsockaddr on an unbound PCB: ANY, port 0.
        address.assign(impl_->domain == 30 ? 28 : 16, 0);
        address[0] = uint8_t(address.size()); address[1] = uint8_t(impl_->domain);
        return 0;
    }
    int result = peer ? getpeername(impl_->transport(), reinterpret_cast<sockaddr*>(&native), &size)
                      : getsockname(impl_->transport(), reinterpret_cast<sockaddr*>(&native), &size);
    if (result) return last_error();
    address = impl_->endpoint(peer, native, size);
    if (!peer && impl_->any_local && !impl_->connected && !impl_->status.connecting) {
        const size_t begin = impl_->domain == 30 ? 8 : 4, end = impl_->domain == 30 ? 24 : 8;
        std::fill(address.begin() + begin, address.begin() + end, uint8_t(0));
    }
    return 0;
}
int HostSocket::write_check() {
    // xnu-10002.81.5 bsd/kern/uipc_socket.c sosendcheck: SS_CANTSENDMORE,
    // so_error, then connection state. Let send handle pending connectx data.
    std::lock_guard lock(impl_->mutex);
    if (impl_->shut_write || impl_->dropped) return 32;
    if (impl_->status.error) return std::exchange(impl_->status.error, 0);
    if (!impl_->connected && !impl_->status.connecting) return impl_->datagram ? 39 : 57;
    return 0;
}
int HostSocket::send(std::span<const uint8_t> data, int flags, std::span<const uint8_t> address, size_t& sent) {
    // sys/socket.h: MSG_OOB=1, MSG_DONTROUTE=4, MSG_DONTWAIT=0x80.
    if (flags & ~(1 | 4 | 0x80)) return -1;
    sockaddr_storage native{}; int size = 0;
    if (!address.empty()) if (int e = host_address(address, native, size)) return e;
    std::lock_guard lock(impl_->mutex);
    if (impl_->shut_write || impl_->dropped) return 32; // sosendcheck: SS_CANTSENDMORE before so_error
    // xnu-10002.81.5 udp_usrreq.c:1722 and udp6_output.c:281. An explicit
    // destination on a connected PCB cannot open a second outbound flow.
    if (impl_->ports && impl_->datagram && impl_->connected && size) return 56; // EISCONN
    if (impl_->datagram && !impl_->connected && !size) return 39; // sosendcheck: EDESTADDRREQ
    if (impl_->ports && impl_->datagram) {
        if (size && multicast(unmap(native)) && !impl_->local_group(native)) return 51;
        if (!size && impl_->connected_group != AF_UNSPEC &&
            !(impl_->connected_group == AF_INET ? impl_->loopback_v4 : impl_->loopback_groups)) return 51;
    }
    if (impl_->icmp && impl_->domain == 30) {
        // icmp6_dgram_send and rip6_output. Of what they admit, Windows can send the
        // echo for us, not the node information query.
        if (size && impl_->connected) return 56;
        if (size && native.ss_family != AF_INET6) return 47;
        if (data.size() < 8) return 55; // m_pullup: ENOBUFS
        if (data[0] == 139 && data[1] <= 1) return -1; // ICMP6_NI_QUERY by address or name
        if (data[0] != 128 || data[1]) return 1;       // EPERM
        if (data.size() > size_t(impl_->icmp_send_space)) return 40;
        const auto to = size ? guest_address(native, size) : impl_->icmp_peer;
        sockaddr_in6 target{}, source{};
        std::memcpy(&target, to.data(), sizeof target);
        const auto route = network_route(to, target.sin6_scope_id);
        if (!route || route->source.size() != sizeof source) return 65; // EHOSTUNREACH
        std::memcpy(&source, route->source.data(), sizeof source);
        target.sin6_family = source.sin6_family = AF_INET6;
        target.sin6_port = source.sin6_port = 0;
        try {
            std::thread(icmp6_exchange, impl_->icmp, source, target, std::vector<uint8_t>(data.begin(), data.end()),
                        uint8_t(impl_->icmp_ttl < 0 ? 64 : impl_->icmp_ttl)).detach();
        } catch (const std::system_error&) { return 55; }
        impl_->bound = true;
        sent = data.size();
        return 0;
    }
    if (!impl_->datagram && (impl_->status.connecting || !impl_->early.empty())) {
        impl_->refresh();
        if (impl_->status.connecting && impl_->preconnect) { // the first write goes with the connection
            impl_->early.assign(data.begin(), data.end());
            impl_->preconnect = false;
            sent = data.size();
            impl_->written += sent;
            return 0;
        }
        if (impl_->dropped) return 32; // refresh may have observed a failed connect
        if (!impl_->early.empty()) return 35;
    }
    if (impl_->icmp) {
        // ip_icmp.c icmp_dgram_send / rip_send: a connected socket takes no
        // address, an unconnected one needs it; icmp_dgram_ok admits only
        // informational types. Echo is the one Windows can send for us.
        uint32_t to = 0;
        if (impl_->icmp_peer.size() == 16) std::memcpy(&to, &impl_->icmp_peer[4], 4);
        if (size) {
            if (impl_->connected) return 56; // EISCONN
            if (native.ss_family != AF_INET) return 47;
            to = reinterpret_cast<sockaddr_in&>(native).sin_addr.s_addr;
        }
        if (data.size() < 8) return 22; // ICMP_MINLEN
        const uint8_t type = data[0];
        if (type != 8) {
            constexpr uint8_t informational[] = {0, 13, 14, 15, 16, 17, 18};
            const bool admitted = std::find(std::begin(informational), std::end(informational), type) != std::end(informational) ||
                                  (type == 3 && data[1] == 4);
            return admitted ? -1 : 1; // EPERM
        }
        if (data.size() > size_t(impl_->icmp_send_space)) return 40; // EMSGSIZE
        try {
            std::thread(icmp_exchange, impl_->icmp, to, std::vector<uint8_t>(data.begin(), data.end()),
                        uint8_t(impl_->icmp_ttl), uint8_t(impl_->icmp_tos)).detach();
        } catch (const std::system_error&) { return 55; } // ENOBUFS
        impl_->bound = true;
        sent = data.size();
        return 0;
    }
    if (impl_->loopback_only && size && impl_->datagram) {
        // in_pcbladdr: without a route a group is reached through imo_multicast_ifp.
        const bool group = impl_->loopback_groups &&
            (native.ss_family == AF_INET ? ntohl(reinterpret_cast<sockaddr_in&>(native).sin_addr.s_addr) >> 28 == 14
                                         : IN6_IS_ADDR_MULTICAST(&reinterpret_cast<sockaddr_in6&>(native).sin6_addr) != 0);
        if (const int error = group ? 0 : offline_destination(native, true)) return error;
        if (const int error = impl_->bind_loopback_if_needed()) return error;
    }
    SOCKET fd = impl_->transport();
    if (impl_->ports && impl_->datagram && (!impl_->bound || impl_->binding)) {
        if (size && native.ss_family != (impl_->domain == 30 ? AF_INET6 : AF_INET)) return 47;
        Address dest = size ? unmap(native) : impl_->names.peer;
        if (size && unspecified(dest)) {
            project_loopback(native);
            dest = unmap(native);
        }
        const bool external = size && !on_loopback(dest) && !(multicast(dest) && impl_->loopback_groups);
        if (!impl_->bound && external) {
            bool self = false;
            {
                const auto device = network_addresses();
                std::lock_guard table(impl_->ports->mutex);
                uint32_t index = 0;
                self = impl_->ports->find(*device, dest, true, index) != nullptr;
            }
            if (!self) {
                if (const int e = impl_->outgoing(native, fd, false)) return e;
                size = 0;
            }
        }
        if (const int e = impl_->bind_loopback_if_needed()) return e;
        if (dest.ss_family == AF_INET && impl_->domain == 30 && !impl_->binding->dual &&
            impl_->binding->address.ss_family != AF_INET) return 22;
        bool delivered = false;
        if (int e = impl_->send_local(dest, data, delivered)) return e;
        if (delivered) { sent = data.size(); return 0; }
#ifdef IPA_TEST_LOOPBACK_FLOWS
        const bool use_flow = size && on_loopback(dest);
#else
        const bool use_flow = size && external && !on_loopback(impl_->binding->address);
#endif
        if (use_flow) {
            if (const int e = impl_->outgoing(native, fd, false)) return e;
            size = 0;
        } else if (size && dest.ss_family == AF_INET && impl_->companion != INVALID_SOCKET) {
            fd = impl_->companion;
            native = dest;
            size = address_size(dest);
        }
    }
    const int result = sendto(fd, reinterpret_cast<const char*>(data.data()), int(data.size()), flags & 5,
                       size ? reinterpret_cast<sockaddr*>(&native) : nullptr, size);
    if (result == SOCKET_ERROR) {
        const int error = impl_->transfer_error();
        if (error == 35 && impl_->datagram && impl_->binding) impl_->blocked = fd;
        return error;
    }
    impl_->bound = true;
    if (impl_->datagram && impl_->trace) impl_->trace_endpoint("send", fd, size ? &native : nullptr);
    if (!impl_->datagram) impl_->written += uint64_t(result);
    sent = result; return 0;
}
int HostSocket::receive(std::span<uint8_t> data, int flags, std::vector<uint8_t>& address, size_t& received, bool* truncated,
                        std::vector<uint8_t>* control) {
    // MSG_PEEK=2, MSG_DONTWAIT=0x80. Unsupported flags stop at the guest boundary.
    if (flags & ~(1 | 2 | 0x80)) return -1;
    std::lock_guard lock(impl_->mutex);
    if (control) control->clear();
    if (impl_->shut_read) { received = 0; return 0; }
    if (!impl_->datagram && !(flags & 1)) {
        impl_->refresh(Interest::Read);
        if (!impl_->connected && !impl_->dropped) return impl_->status.connecting ? 35 : 57; // soreceive, PR_CONNREQUIRED
        const auto available = impl_->incoming.size() - impl_->incoming_head;
        // xnu-10002.81.5 uipc_socket.c soreceive: data precedes so_error.
        // MSG_PEEK reports the pending error without consuming it.
        if (!available && impl_->status.error)
            return flags & 2 ? impl_->status.error : std::exchange(impl_->status.error, 0);
        if (data.empty()) { received = 0; return 0; }
        if (!available && !impl_->status.eof && !impl_->status.error) return 35;
        const auto n = std::min(data.size(), available);
        if (n) std::copy_n(impl_->incoming.begin()+impl_->incoming_head, n, data.begin());
        sockaddr_storage peer{};
        int peer_size = sizeof peer;
        if (!getpeername(impl_->socket, reinterpret_cast<sockaddr*>(&peer), &peer_size))
            address = impl_->endpoint(true, peer, peer_size);
        received = n;
        if (flags & 2) return 0;
        impl_->incoming_head += n;
        if (impl_->incoming_head == impl_->incoming.size()) {
            impl_->incoming.clear();
            impl_->incoming_head = 0;
        }
        // The first drain stopped at capacity or at EWOULDBLOCK/EOF.
        // Only a full queue can need an immediate refill to rearm FD_READ.
        if (available >= size_t(impl_->receive_capacity)) impl_->refresh(Interest::Read);
        else {
            impl_->status.bytes = available - n;
            impl_->status.readable = impl_->status.bytes || impl_->status.eof || impl_->status.error;
        }
        return 0;
    }
    if (impl_->icmp) {
        std::lock_guard queue(impl_->icmp->mutex);
        if (impl_->icmp->received.empty()) return 35;
        const auto& datagram = impl_->icmp->received.front();
        const size_t count = std::min(data.size(), datagram.bytes.size());
        std::memcpy(data.data(), datagram.bytes.data(), count);
        if (count < datagram.bytes.size() && truncated) *truncated = true;
        address = datagram.source;
        received = count;
        if (!(flags & 2)) impl_->icmp->received.pop_front(); // MSG_PEEK keeps it
        return 0;
    }
    if (!impl_->collected.empty()) {
        const auto& packet = impl_->collected.front();
        received = std::min(data.size(), packet.bytes.size());
        std::copy_n(packet.bytes.begin(), received, data.begin());
        if (truncated && received < packet.bytes.size()) *truncated = true;
        address = packet.address;
        if (control) *control = packet.control;
        if (!(flags & MSG_PEEK)) {
            if (impl_->binding) {
                std::lock_guard table(impl_->ports->mutex);
                impl_->binding->staged -= packet.charge();
            }
            impl_->collected_space -= packet.charge();
            impl_->collected.pop_front();
        }
        return 0;
    }
    return receive_transport(data, flags, address, received, truncated, control);
}
int HostSocket::receive_transport(std::span<uint8_t> data, int flags, std::vector<uint8_t>& address, size_t& received,
                                  bool* truncated, std::vector<uint8_t>* control, bool staging) {
    // An unbound UDP PCB has no destination port on which data can arrive.
    // XNU soreceive waits (or returns EWOULDBLOCK); Winsock would return EINVAL.
    if (impl_->datagram && !impl_->bound && !impl_->connected) return 35;
next_source:
    sockaddr_storage native{}; int size = sizeof native;
    if (impl_->datagram && impl_->ports) {
        if (impl_->status.error && impl_->udp_head < 0)
            return flags & MSG_PEEK ? impl_->status.error : std::exchange(impl_->status.error, 0);
        if (const int e = impl_->choose_udp()) return e;
        if (impl_->udp_input() == INVALID_SOCKET) {
            impl_->receive_local(data, flags, address, received, truncated, control, staging);
            return 0;
        }
    }
    const SOCKET fd = impl_->datagram ? impl_->udp_input() : impl_->socket;
    auto finish = [&](int error) {
        if (impl_->datagram) {
            if (!error && impl_->flows) impl_->flows->touch(fd, true);
            if (!(flags & MSG_PEEK) || error) impl_->advance_udp();
        }
        return error;
    };
    if (control && impl_->datagram && impl_->receive_control) {
        static const LPFN_WSARECVMSG receive_message = [&] {
            GUID id = WSAID_WSARECVMSG;
            LPFN_WSARECVMSG function = nullptr;
            DWORD bytes = 0;
            WSAIoctl(impl_->socket, SIO_GET_EXTENSION_FUNCTION_POINTER, &id, sizeof id, &function, sizeof function,
                     &bytes, nullptr, nullptr);
            return function;
        }();
        if (!receive_message) return 45; // ENOTSUP: the provider cannot return ancillary data
        alignas(WSACMSGHDR) char ancillary[256];
        WSABUF buffer{ULONG(data.size()), reinterpret_cast<char*>(data.data())};
        WSAMSG message{reinterpret_cast<sockaddr*>(&native), size, &buffer, 1, {sizeof ancillary, ancillary}, DWORD(flags & 3)};
        DWORD bytes = 0;
        if (receive_message(fd, &message, &bytes, nullptr, nullptr)) {
            const int error = impl_->transfer_error();
            if (error == 35 && impl_->next_udp(error)) goto next_source;
            if (error != 40) return finish(error);
            bytes = DWORD(data.size());
            message.dwFlags |= MSG_TRUNC;
        }
        if ((message.dwFlags & MSG_TRUNC) && truncated) *truncated = true;
        finish(0);
        received = bytes;
        if (message.namelen > 0) address = impl_->binding ? impl_->guest_name(native, message.namelen) : guest_address(native, message.namelen);
        // ip_savecontrol: IP_RECVTTL then IP_RECVTOS as one byte each;
        // ip6_savecontrol: IPV6_HOPLIMIT (47) then IPV6_TCLASS (36) as int.
        int32_t hops = -1, traffic = -1;
        bool six = false, have_info = false;
        // netinet/in.h struct in_pktinfo: ipi_ifindex, ipi_spec_dst (zero
        // from bzero in ip_savecontrol), ipi_addr = ip_dst. Guest interface
        // indexes are the Windows IfIndex (network_interfaces.cpp).
        struct { uint32_t index; uint8_t spec[4]; uint8_t destination[4]; } info{};
        struct { uint8_t destination[16]; uint32_t index; } info6{}; // netinet6/in6.h in6_pktinfo
        bool have_info6 = false, mapped = false;
        for (WSACMSGHDR* m = WSA_CMSG_FIRSTHDR(&message); m; m = WSA_CMSG_NXTHDR(&message, m)) {
            const size_t length = m->cmsg_len - WSA_CMSG_LEN(0);
            int32_t v = 0;
            std::memcpy(&v, WSA_CMSG_DATA(m), std::min<size_t>(length, sizeof v));
            if (length == 1) v &= 0xff;
            if (m->cmsg_level == IPPROTO_IP && m->cmsg_type == IP_PKTINFO && length >= sizeof(IN_PKTINFO)) {
                IN_PKTINFO native_info;
                std::memcpy(&native_info, WSA_CMSG_DATA(m), sizeof native_info);
                info.index = native_info.ipi_ifindex;
                std::memcpy(info.destination, &native_info.ipi_addr, 4);
                have_info = true;
            } else if (m->cmsg_level == IPPROTO_IP && (m->cmsg_type == 21 || m->cmsg_type == IP_TTL)) hops = v;
            else if (m->cmsg_level == IPPROTO_IP && (m->cmsg_type == 40 || m->cmsg_type == IP_TOS)) traffic = v;
            else if (m->cmsg_level == IPPROTO_IPV6 && m->cmsg_type == IPV6_PKTINFO && length >= sizeof(IN6_PKTINFO)) {
                IN6_PKTINFO native_info;
                std::memcpy(&native_info, WSA_CMSG_DATA(m), sizeof native_info);
                std::memcpy(info6.destination, &native_info.ipi6_addr, 16);
                info6.index = native_info.ipi6_ifindex;
                mapped = IN6_IS_ADDR_V4MAPPED(&native_info.ipi6_addr);
                have_info6 = true;
            } else if (m->cmsg_level == IPPROTO_IPV6 && m->cmsg_type == 21) hops = v, six = true;
            else if (m->cmsg_level == IPPROTO_IPV6 && (m->cmsg_type == 39 || m->cmsg_type == 40)) traffic = v, six = true;
        }
        // An IPv4 datagram on an AF_INET6 socket names its destination as a mapped address.
        if (impl_->domain == 30 && have_info && !have_info6) {
            info6.destination[10] = info6.destination[11] = 0xff;
            std::memcpy(info6.destination + 12, info.destination, 4);
            info6.index = info.index;
            have_info6 = mapped = true;
        }
        const bool packet_info6 = have_info6 && (impl_->receive_control & kReceivePacketInfo6);
        if (mapped) { // ip6_savecontrol_v4, v4only: no hop limit
            if ((impl_->receive_control & kReceiveClass << 2) && traffic >= 0) darwin_control(*control, 41, 36, &traffic, 4);
            if (packet_info6) darwin_control(*control, 41, 46, &info6, sizeof info6);
            return 0;
        }
        if (packet_info6) darwin_control(*control, 41, 46, &info6, sizeof info6);
        const unsigned wanted = impl_->receive_control >> (six ? 2 : 0);
        if (!six) {
            const uint8_t ttl = uint8_t(hops), tos = uint8_t(traffic);
            // ip_savecontrol order: IP_RECVDSTADDR, IP_RECVIF, IP_RECVTTL, IP_RECVPKTINFO, IP_RECVTOS.
            if ((impl_->receive_control & kReceiveDestination) && have_info) darwin_control(*control, 0, 7, info.destination, 4);
            if ((impl_->receive_control & kReceiveInterface) && have_info) {
                const auto link = interface_link_address(info.index, !impl_->loopback_only);
                darwin_control(*control, 0, 20, link.data(), uint32_t(link.size()));
            }
            if ((wanted & kReceiveHops) && hops >= 0) darwin_control(*control, 0, 24, &ttl, 1);
            if ((impl_->receive_control & kReceivePacketInfo) && have_info) darwin_control(*control, 0, 26, &info, sizeof info);
            if ((wanted & kReceiveClass) && traffic >= 0) darwin_control(*control, 0, 27, &tos, 1);
        } else {
            if ((wanted & kReceiveHops) && hops >= 0) darwin_control(*control, 41, 47, &hops, 4);
            if ((wanted & kReceiveClass) && traffic >= 0) darwin_control(*control, 41, 36, &traffic, 4);
        }
        return 0;
    }
    int result = recvfrom(fd, reinterpret_cast<char*>(data.data()), int(data.size()), flags & 3,
                          reinterpret_cast<sockaddr*>(&native), &size);
    if (result == SOCKET_ERROR) {
        const int error = impl_->transfer_error();
        // Winsock truncates a datagram into the supplied buffer and reports
        // WSAEMSGSIZE. XNU soreceive returns the copied bytes and drops the tail.
        if (impl_->datagram && error == 40) { result = int(data.size()); if (truncated) *truncated = true; }
        else if (impl_->datagram && error == 35 && impl_->next_udp(error)) goto next_source;
        else return finish(error);
    }
    received = result;
    finish(0);
    if (size > 0) address = impl_->binding ? impl_->guest_name(native, size) : guest_address(native, size);
    if (!impl_->datagram && !result) impl_->status.eof = true;
    return 0;
}
int HostSocket::shutdown(int how) {
    if (how < 0 || how > 2) return 22;
    std::lock_guard lock(impl_->mutex);
    impl_->refresh(Interest::Read);
    // xnu-10002.81.5 uipc_socket.c soshutdown/soshutdownlock_final:
    // SHUT_RDWR flushes the read side before checking SS_CANTSENDMORE.
    // A repeated shutdown is ENOTCONN, including after a received FIN.
    if (!impl_->status.connected && !impl_->status.connecting) return 57;
    if (how != 1) {
        if (impl_->status.read_closed) return 57;
        if (!impl_->icmp && ::shutdown(impl_->transport(), SD_RECEIVE)) return last_error();
        impl_->shut_read = true;
        impl_->collected.clear();
        impl_->collected_space = 0;
        impl_->incoming.clear(); impl_->incoming_head = 0; // sorflush
        if (impl_->binding && impl_->datagram) {
            std::lock_guard table(impl_->ports->mutex);
            impl_->ready_udp.clear();
            impl_->udp_head = -1;
            impl_->binding->packets.clear();
            impl_->local_reads = impl_->binding->arrivals.load(std::memory_order_relaxed);
            impl_->binding->queued = impl_->binding->staged = impl_->binding->capacity = 0;
        }
        ++impl_->status.read_sequence;
    }
    if (how != 0) {
        if (impl_->status.write_closed) return 57;
        if (!impl_->icmp && ::shutdown(impl_->transport(), SD_SEND)) return last_error();
        impl_->shut_write = true;
        ++impl_->status.write_sequence;
    }
    return 0;
}
int HostSocket::linger(bool set, int32_t& on, int32_t& seconds) {
    std::lock_guard lock(impl_->mutex);
    if (impl_->datagram) { // sosetoptlock keeps it for every socket; Winsock has it for streams
        if (set) impl_->icmp_linger[0] = on, impl_->icmp_linger[1] = seconds;
        else on = impl_->icmp_linger[0], seconds = impl_->icmp_linger[1];
        return 0;
    }
    ::linger value{u_short(on != 0), u_short(seconds)};
    int size = sizeof value;
    const int result = set ? impl_->set_option(SOL_SOCKET, SO_LINGER, reinterpret_cast<const char*>(&value), size)
                           : getsockopt(impl_->socket, SOL_SOCKET, SO_LINGER, reinterpret_cast<char*>(&value), &size);
    if (result) return last_error();
    on = value.l_onoff, seconds = value.l_linger;
    return 0;
}
HostSocket::Tcp HostSocket::tcp() {
    std::lock_guard lock(impl_->mutex);
    Tcp out;
    TCP_INFO_v0 info{};
    DWORD version = 0, size = 0;
    if (WSAIoctl(impl_->socket, SIO_TCP_INFO, &version, sizeof version, &info, sizeof info, &size, nullptr, nullptr)) return out; // closed
    // mstcpip.h TCPSTATE to xnu bsd/netinet/tcp_fsm.h.
    static constexpr uint8_t states[] = {0, 1, 2, 3, 4, 6, 9, 5, 7, 8, 10};
    if (size_t(info.State) < std::size(states)) out.state = states[info.State];
    out.segment = info.Mss;
    out.rtt = info.RttUs;
    out.best_rtt = info.MinRttUs == UINT32_MAX ? 0 : info.MinRttUs;
    out.in_flight = info.BytesInFlight;
    out.congestion = info.Cwnd;
    out.send_window = info.SndWnd;
    out.receive_window = info.RcvWnd;
    out.reordered = info.BytesReordered;
    out.retransmitted = info.BytesRetrans;
    out.syn_retransmitted = info.SynRetrans;
    out.sent = info.BytesOut;
    out.received = info.BytesIn;
    out.timestamps = info.TimestampsEnabled;
    return out;
}
int HostSocket::take_error() {
    std::lock_guard lock(impl_->mutex);
    impl_->refresh();
    if (impl_->icmp) return std::exchange(impl_->status.error, 0);
    int error = 0, size = sizeof error;
    if (getsockopt(impl_->transport(), SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &size)) return last_error();
    const int recorded = std::exchange(impl_->status.error, 0);
    return recorded || impl_->dropped ? recorded : darwin_error(error); // each error is given out once
}
int HostSocket::option(bool set, int level, int name, int32_t& value) {
    // xnu bsd/sys/socket.h, netinet/in.h, netinet/tcp.h, netinet6/in6.h.
    if (!impl_->datagram && level == 0xffff && (name == 0x1001 || name == 0x1002)) {
        std::lock_guard lock(impl_->mutex);
        auto& capacity = name == 0x1001 ? impl_->send_capacity : impl_->receive_capacity;
        if (!set) { value = capacity; return 0; }
        if (value < 1) return 22;
        if (value > socket_abi::max_reservation) return 55;
        const int option = name == 0x1001 ? SO_SNDBUF : SO_RCVBUF;
        if (impl_->set_option(SOL_SOCKET,option,reinterpret_cast<const char*>(&value),sizeof value))
            return last_error();
        capacity = value;
        return 0;
    }
    // ip_ctloutput and ip6_ctloutput: only the level of their own protocol.
    if ((level == 0 && impl_->domain == 30) || (level == 41 && impl_->domain == 2)) return 22;
    if (impl_->icmp && impl_->domain == 30 && level == 41) { // icmp6_dgram_ctloutput
        std::lock_guard lock(impl_->mutex);
        if (name == 4) { // IPV6_UNICAST_HOPS
            if (!set) value = impl_->icmp_ttl < 0 ? 64 : impl_->icmp_ttl;
            else if (value < -1 || value >= 256) return 22;
            else impl_->icmp_ttl = value;
            return 0;
        }
        constexpr int kept[] = {27, 35, 36, 37, 61};    // V6ONLY, RECVTCLASS, TCLASS, RECVHOPLIMIT, RECVPKTINFO
        constexpr int admitted[] = {26, 42, 38, 44, 46, 47, 49, 50, 9, 10, 11, 12, 13, 14, 28, 25, 19, 20, 22, 23, 24, 125, 126};
        if (std::find(std::begin(kept), std::end(kept), name) == std::end(kept))
            return std::find(std::begin(admitted), std::end(admitted), name) == std::end(admitted) ? 1 : -1;
        auto& stored = impl_->icmp6_options[size_t(std::find(std::begin(kept), std::end(kept), name) - std::begin(kept))];
        if (set) stored = name == 36 ? value : value != 0;
        else value = stored;
        return 0;
    }
    if (impl_->icmp) {
        // SO_SNDBUF / SO_RCVBUF (sbreserve) and ip_ctloutput IP_TOS / IP_TTL.
        std::lock_guard lock(impl_->mutex);
        const bool send_space = level == 0xffff && name == 0x1001, receive_space = level == 0xffff && name == 0x1002;
        const bool tos = level == 0 && name == 3, ttl = level == 0 && name == 4;
        if (!send_space && !receive_space && !tos && !ttl) return -1;
        if (!set) {
            if (receive_space) { std::lock_guard queue(impl_->icmp->mutex); value = int32_t(impl_->icmp->capacity); }
            else value = send_space ? impl_->icmp_send_space : tos ? impl_->icmp_tos : impl_->icmp_ttl;
            return 0;
        }
        if ((tos || ttl) && (value < 0 || value > 255)) return 22;
        if ((send_space || receive_space) && value <= 0) return 22;
        if (send_space) impl_->icmp_send_space = value;
        else if (receive_space) { std::lock_guard queue(impl_->icmp->mutex); impl_->icmp->capacity = size_t(value); }
        else (tos ? impl_->icmp_tos : impl_->icmp_ttl) = value;
        return 0;
    }
    if (level == 0xffff && name == 0x200) {
        // uipc_socket.c::sosetoptlock stores a bit for any nonzero int;
        // sogetoptlock returns the mask, not boolean 1. Retain this in the
        // transport object so dup shares it and accept inherits it. Automatic
        // ephemeral binds remain exclusive; explicit sharing stops in bind.
        std::lock_guard lock(impl_->mutex);
        if (set) {
            impl_->reuse_port = value != 0;
            if (impl_->binding) {
                std::lock_guard table(impl_->ports->mutex);
                impl_->binding->reuse = impl_->reuse_port;
            }
        }
        else value = impl_->reuse_port ? 0x200 : 0;
        return 0;
    }
    // ip_ctloutput IP_RECVTTL (24) / IP_RECVTOS (27) and ip6_ctloutput
    // IPV6_RECVHOPLIMIT (37) / IPV6_RECVTCLASS (35): option bits after which
    // ip_savecontrol / ip6_savecontrol add a control message to each datagram.
    // xnu-10002.81.5 ip_output.c ip_ctloutput IP_RECVPKTINFO (26): OPTSET
    // INP_PKTINFO for any socket; ip_savecontrol then adds a struct
    // in_pktinfo to each IPv4 datagram. Windows (ws2ipdef.h IP_PKTINFO 19)
    // reports the destination and receiving interface of datagrams.
    // An AF_INET6 socket takes IPPROTO_IP options to ip6_ctloutput, whose
    // non-IPPROTO_IPV6 branch is EINVAL.
    // IP_RECVDSTADDR (7) and IP_RECVIF (20) are parts of the same information.
    if (level == 0 && (name == 26 || name == 7 || name == 20)) {
        if (impl_->domain == 30) return 22;
        const unsigned bit = name == 26 ? kReceivePacketInfo : name == 7 ? kReceiveDestination : kReceiveInterface;
        std::lock_guard lock(impl_->mutex);
        if (!set) { value = (impl_->receive_control & bit) != 0; return 0; }
        const unsigned wanted = value ? impl_->receive_control | bit : impl_->receive_control & ~bit;
        const DWORD on = (wanted & (kReceivePacketInfo | kReceiveDestination | kReceiveInterface)) != 0;
        if (impl_->datagram && !impl_->icmp &&
            impl_->set_option(IPPROTO_IP, IP_PKTINFO, reinterpret_cast<const char*>(&on), sizeof on))
            return last_error();
        impl_->receive_control = wanted;
        return 0;
    }
    // ip6_ctloutput IPV6_RECVPKTINFO (61), in6_pktinfo as IPV6_PKTINFO (46).
    if (level == 41 && name == 61) {
        if (impl_->domain != 30) return 22; // ip_ctloutput
        std::lock_guard lock(impl_->mutex);
        if (!set) { value = (impl_->receive_control & kReceivePacketInfo6) != 0; return 0; }
        const DWORD on = value != 0;
        if (impl_->datagram &&
            impl_->set_option(IPPROTO_IPV6, IPV6_PKTINFO, reinterpret_cast<const char*>(&on), sizeof on))
            return last_error();
        // Windows reports IPv4 datagrams of a dual-stack socket through the IPv4
        // option, and refuses that one on an IPv6-only socket.
        if (impl_->datagram) impl_->set_option(IPPROTO_IP, IP_PKTINFO, reinterpret_cast<const char*>(&on), sizeof on);
        impl_->receive_control = on ? impl_->receive_control | kReceivePacketInfo6 : impl_->receive_control & ~kReceivePacketInfo6;
        return 0;
    }
    if ((level == 0 && (name == 24 || name == 27)) || (level == 41 && (name == 37 || name == 35))) {
        const unsigned bit = (name == 24 || name == 37 ? kReceiveHops : kReceiveClass) << (level == 41 ? 2 : 0);
        std::lock_guard lock(impl_->mutex);
        if (!set) { value = (impl_->receive_control & bit) != 0; return 0; }
        // ws2ipdef.h: IP_RECVTTL / IPV6_HOPLIMIT 21, IP_RECVTOS / IPV6_RECVTCLASS 40.
        const DWORD on = value != 0;
        // A stream keeps the bit; only a datagram has the control message.
        if (impl_->datagram && impl_->set_option(level == 0 ? IPPROTO_IP : IPPROTO_IPV6, bit & (kReceiveHops | kReceiveHops << 2) ? 21 : 40,
                       reinterpret_cast<const char*>(&on), sizeof on)) return last_error();
        impl_->receive_control = on ? impl_->receive_control | bit : impl_->receive_control & ~bit;
        return 0;
    }
    // netinet6/in6.h IPV6_DONTFRAG (62): ip6_ctloutput passes it to ip6_pcbopt,
    // which sets IP6PO_DONTFRAG for any nonzero int and ip6_getpcbopt reads 0/1.
    // TCP and UDP sockets both accept it. Windows (ws2ipdef.h IPV6_DONTFRAG) applies
    // it to datagrams; its IPv6 TCP never fragments locally, sizing segments by path MTU.
    if (level == 41 && name == 62 && impl_->domain == 30) {
        std::lock_guard lock(impl_->mutex);
        if (!set) { value = impl_->dont_fragment; return 0; }
        const DWORD on = value != 0;
        if (impl_->datagram && impl_->set_option(IPPROTO_IPV6, IPV6_DONTFRAG,
                                          reinterpret_cast<const char*>(&on), sizeof on)) return last_error();
        impl_->dont_fragment = on != 0;
        return 0;
    }
    int native_level = level, native_name = -1;
    if (level == 0xffff && name == 4) {
        std::lock_guard lock(impl_->mutex);
        if (!set && (impl_->hidden_reuse || impl_->added_reuse)) { value = impl_->hidden_reuse ? 4 : 0; return 0; }
        if (set) impl_->hidden_reuse = impl_->added_reuse = false;
    }
    if (level == 0xffff) {
        native_level = SOL_SOCKET;
        switch (name) {
        case 4: native_name = SO_REUSEADDR; break; case 8: native_name = SO_KEEPALIVE; break;
        case 0x10: native_name = SO_DONTROUTE; break; case 0x20: native_name = SO_BROADCAST; break;
        case 0x1001: native_name = SO_SNDBUF; break; case 0x1002: native_name = SO_RCVBUF; break;
        default: return -1;
        }
    } else if (level == 6) {
        switch (name) {
        case 1: native_name = TCP_NODELAY; break;
        case 2: native_name = TCP_MAXSEG; break;
        case 0x10: native_name = TCP_KEEPIDLE; break;
        case 0x101: native_name = TCP_KEEPINTVL; break;
        case 0x102: native_name = TCP_KEEPCNT; break;
        default: return -1;
        }
    } else if (level == 0) {
        if (name == 28 && !impl_->datagram) return 0; // INP_DONTFRAG; Windows TCP always sets DF
        native_name = name == 3 ? IP_TOS : name == 4 ? IP_TTL : name == 28 ? IP_DONTFRAGMENT : -1;
    } else if (level == 41) {
        native_name = name == 4 ? IPV6_UNICAST_HOPS : name == 27 ? IPV6_V6ONLY : -1;
    }
    if (native_name < 0) return -1;
    std::lock_guard lock(impl_->mutex);
    if (level == 6 && name == 2) {
        if (impl_->datagram) return 42; // ENOPROTOOPT
        // XNU 10002.81.5 tcp_subr.c::tcp_newtcpcb starts with the IPv4
        // or IPv6 default. After negotiation the transport owns the MSS.
        TCP_INFO_v0 info{};
        DWORD version = 0, bytes = 0;
        int32_t current = impl_->domain == 30 ? 1024 : 512;
        if (impl_->connected) {
            if (WSAIoctl(impl_->socket, SIO_TCP_INFO, &version, sizeof version, &info, sizeof info,
                         &bytes, nullptr, nullptr)) return last_error();
            if (!info.Mss) return 42;
            current = int32_t(info.Mss);
        }
        if (impl_->requested_mss) current = std::min(current, impl_->requested_mss);
        if (!set) { value = current; return 0; }
        // tcp_usrreq.c::tcp_ctloutput: reductions must satisfy TCP_MINMSS
        // including the 40-byte headers. A real change requires transport
        // support; propagate the Winsock result for providers without it.
        if (value < 216 - 40 || value > current) return 22;
        if (value == current) return 0;
    }
    int size = sizeof value;
    int result = set ? impl_->set_option(native_level, native_name, reinterpret_cast<const char*>(&value), size)
                     : getsockopt(impl_->socket, native_level, native_name, reinterpret_cast<char*>(&value), &size);
    if (result) return last_error();
    if (set && impl_->binding && level == 0xffff && (name == 4 || name == 0x1002)) {
        std::lock_guard table(impl_->ports->mutex);
        if (name == 4) impl_->binding->reuse_address = value != 0;
        else if (!impl_->shut_read) impl_->binding->capacity = size_t(value);
    }
    if (set && level == 6 && name == 2) impl_->requested_mss = value;
    if (set && level == 41 && name == 27 && !value && impl_->datagram && (impl_->receive_control & kReceivePacketInfo6)) {
        const DWORD on = 1;
        impl_->set_option(IPPROTO_IP, IP_PKTINFO, reinterpret_cast<const char*>(&on), sizeof on);
    }
    // sogetoptlock returns the option bit; tcp_ctloutput returns TF_NODELAY.
    if (!set && value && level == 0xffff && (name == 4 || name == 8 || name == 0x10 || name == 0x20)) value = name;
    if (!set && value && level == 6 && name == 1) value = 4;
    return 0;
}
}
#endif
