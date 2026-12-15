#include "host_network.h"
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
#include <deque>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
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
// Bits of Impl::receive_control; the IPv6 options use the same bits shifted by two.
constexpr unsigned kReceiveHops = 1, kReceiveClass = 2;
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
    struct Datagram { std::vector<uint8_t> bytes; uint32_t source; };
    std::deque<Datagram> received;
    uint64_t arrivals = 0;
    size_t capacity = 8192; // raw_ip.c RIPRCVQ, or SO_RCVBUF
    HANDLE handle = INVALID_HANDLE_VALUE;
    WSAEVENT event = WSA_INVALID_EVENT;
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
    {
        std::lock_guard lock(channel->mutex);
        // sbappendaddr: a full receive buffer drops the packet.
        size_t queued = 0;
        for (const auto& d : channel->received) queued += d.bytes.size();
        if (queued + packet.size() > channel->capacity) return;
        channel->received.push_back({std::move(packet), reply.Address});
        ++channel->arrivals;
    }
    WSASetEvent(channel->event);
}
}

struct HostSocket::Impl {
    SOCKET socket = INVALID_SOCKET;
    std::mutex mutex;
    State status;
    bool datagram = false, connected = false, bound = false, listener = false, shut_read = false, shut_write = false;
    WSAEVENT event = WSA_INVALID_EVENT;
    std::function<void(const std::shared_ptr<HostSocket>&)> register_socket;
    int domain = 2;
    int32_t requested_mss = 0;
    // Guest TCP receive storage. Drain actual transport bytes up to this
    // high water, so a raised SO_RCVLOWAT waits without spinning on FD_READ.
    // Unread bytes survive a reduction of the configured high water.
    int32_t send_capacity = 1448 * 256, receive_capacity = 1448 * 384;
    std::vector<uint8_t> incoming;
    size_t incoming_head = 0;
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
    uint32_t icmp_peer = 0;
    int32_t icmp_ttl = 64, icmp_tos = 0, icmp_send_space = 8192;
    int32_t icmp_linger[2] = {0, 0};
    ~Impl() { if (socket != INVALID_SOCKET) closesocket(socket); }
    void refresh() {
        read_events();
        // A refused, reset or timed out stream is closed; a datagram error is temporary.
        const bool broken = !datagram && status.error != 0;
        status.read_closed = shut_read || status.eof || broken;
        status.write_closed = shut_write || broken;
        status.disconnected = broken || (connected && !datagram && status.read_closed && shut_write);
        status.connected = connected && !status.disconnected;
    }
    void read_events() {
        if (icmp) {
            std::lock_guard lock(icmp->mutex);
            status.read_sequence += icmp->arrivals - icmp_seen;
            icmp_seen = icmp->arrivals;
            status.bytes = icmp->received.empty() ? 0 : icmp->received.front().bytes.size();
            status.readable = shut_read || !icmp->received.empty();
            status.writable = true;
            return;
        }
        WSANETWORKEVENTS events{};
        if (WSAEnumNetworkEvents(socket, nullptr, &events)) {
            status.error = last_error(); return;
        }
        if (events.lNetworkEvents & FD_CONNECT) {
            status.connecting = false;
            status.error = darwin_error(events.iErrorCode[FD_CONNECT_BIT]);
            // A Windows filter (firewall, VPN) rejects the connection. An iOS app sees
            // a rejecting firewall as a refused connection: EACCES is only the missing
            // broadcast permission there. Network.framework depends on it to keep the
            // connection that it has made to another address of the host.
            if (status.error == 13) status.error = 61;
            connected = !status.error;
            ++status.write_sequence;
        }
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
                if (child->socket == INVALID_SOCKET) {
                    int error = last_error();
                    if (error != 35) status.error = error;
                    break;
                }
                child->event = event;
                child->domain = domain;
                child->reuse_port = reuse_port;
                child->dont_fragment = dont_fragment; // tcp_input: ip6_copypktopts of the listener
                child->connected = child->bound = true;
                child->send_capacity = send_capacity;
                child->receive_capacity = receive_capacity;
                if (WSAEventSelect(child->socket, event, FD_READ | FD_WRITE | FD_CLOSE)) {
                    status.error = last_error();
                    break;
                }
                pending.push_back({std::move(child), guest_address(peer, length)});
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
            status.writable = datagram || status.error != 0;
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
        fd_set reads{}, writes{};
        FD_ZERO(&reads); FD_ZERO(&writes);
        FD_SET(socket, &reads); FD_SET(socket, &writes);
        timeval immediate{};
        if (::select(0, &reads, &writes, nullptr, &immediate) == SOCKET_ERROR) {
            status.error = last_error(); return;
        }
        u_long count = 0;
        if (ioctlsocket(socket, FIONREAD, &count)) status.error = last_error();
        status.bytes = datagram ? size_t(count) : incoming.size() - incoming_head;
        status.readable = shut_read || status.eof || status.error || (datagram ? FD_ISSET(socket, &reads) : status.bytes != 0);
        status.writable = shut_write || status.error || ((connected || datagram) && FD_ISSET(socket, &writes));
    }
};

struct HostNetwork::Impl {
    WSAEVENT event = WSA_INVALID_EVENT;
    std::atomic<bool> stopping{false};
    std::mutex mutex;
    std::vector<std::weak_ptr<HostSocket>> sockets;
    std::function<void(const std::string&)> changed;
    std::thread worker;
    explicit Impl(std::function<void(const std::string&)> callback) : changed(std::move(callback)) {
        WSADATA data{};
        int error = WSAStartup(MAKEWORD(2, 2), &data);
        if (error) throw std::runtime_error("WSAStartup " + std::to_string(error));
        event = WSACreateEvent();
        if (event == WSA_INVALID_EVENT) { WSACleanup(); throw std::runtime_error("WSACreateEvent failed"); }
        worker = std::thread([this] {
            try { while (!stopping) {
                if (WSAWaitForMultipleEvents(1, &event, FALSE, WSA_INFINITE, FALSE) == WSA_WAIT_FAILED)
                    throw std::runtime_error("WSAWaitForMultipleEvents " + std::to_string(WSAGetLastError()));
                if (stopping) break;
                // One manual-reset event for the process. Reset BEFORE reading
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
                for (const auto& socket : live) socket->state();
                changed({});
            } } catch (const std::exception& e) { changed(e.what()); }
        });
    }
    ~Impl() {
        stop();
        WSACloseEvent(event); WSACleanup();
    }
    void stop() {
        stopping = true; WSASetEvent(event);
        if (worker.joinable()) worker.join();
    }
};
HostNetwork::HostNetwork(std::function<void(const std::string&)> changed) : impl_(std::make_unique<Impl>(std::move(changed))) {}
HostNetwork::~HostNetwork() = default;
void HostNetwork::stop() { impl_->stop(); }
void HostNetwork::wake() { WSASetEvent(impl_->event); }
std::shared_ptr<HostSocket> HostNetwork::open(int domain, int type, int& error) {
    auto socket = std::make_unique<HostSocket::Impl>();
    socket->datagram = type == 2;
    socket->domain = domain;
    socket->socket = ::socket(domain == 30 ? AF_INET6 : AF_INET, type == 2 ? SOCK_DGRAM : SOCK_STREAM, 0);
    if (socket->socket == INVALID_SOCKET) { error = last_error(); return {}; }
    if (!socket->datagram) {
        // Explicitly configure transport storage too. The guest queues and
        // reported capacities do not inherit provider-specific defaults.
        for (const auto [name, value] : {std::pair{SO_SNDBUF, socket->send_capacity},
                                        std::pair{SO_RCVBUF, socket->receive_capacity}}) {
            if (setsockopt(socket->socket, SOL_SOCKET, name, reinterpret_cast<const char*>(&value), sizeof value)) {
                error = last_error(); return {};
            }
        }
    }
    socket->event = impl_->event;
    socket->register_socket = [owner=impl_.get()](const std::shared_ptr<HostSocket>& accepted) {
        std::lock_guard lock(owner->mutex); owner->sockets.push_back(accepted);
    };
    if (WSAEventSelect(socket->socket, impl_->event, FD_READ | FD_WRITE | FD_CONNECT | FD_CLOSE | FD_ACCEPT)) {
        error = last_error(); return {};
    }
    auto result = std::shared_ptr<HostSocket>(new HostSocket(std::move(socket)));
    { std::lock_guard lock(impl_->mutex); impl_->sockets.push_back(result); }
    error = 0;
    return result;
}
std::shared_ptr<HostSocket> HostNetwork::open_icmp(int& error) {
    auto socket = std::make_unique<HostSocket::Impl>();
    socket->datagram = true;
    socket->domain = 2;
    socket->event = impl_->event;
    auto channel = std::make_shared<IcmpChannel>();
    channel->handle = IcmpCreateFile();
    if (channel->handle == INVALID_HANDLE_VALUE) { error = 55; return {}; } // ENOBUFS
    channel->event = impl_->event;
    socket->icmp = std::move(channel);
    auto result = std::shared_ptr<HostSocket>(new HostSocket(std::move(socket)));
    { std::lock_guard lock(impl_->mutex); impl_->sockets.push_back(result); }
    error = 0;
    return result;
}
HostSocket::HostSocket(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
HostSocket::~HostSocket() = default;
HostSocket::State HostSocket::state(int32_t read_target) {
    std::lock_guard lock(impl_->mutex);
    impl_->refresh();
    auto out = impl_->status;
    if (!impl_->datagram && !impl_->listener && out.bytes < std::max(1, read_target) &&
        !out.read_closed && !out.error) out.readable = false;
    return out;
}
HostSocket::State HostSocket::observed_state() const { std::lock_guard lock(impl_->mutex); return impl_->status; }
int HostSocket::bind(std::span<const uint8_t> address) {
    sockaddr_storage native{}; int size = 0;
    if (int e = host_address(address, native, size)) return e;
    if (native.ss_family != (impl_->domain == 30 ? AF_INET6 : AF_INET)) return 47;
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
    if (impl_->reuse_port) {
        int reuse_address = 0, length = sizeof reuse_address;
        if (getsockopt(impl_->socket, SOL_SOCKET, SO_REUSEADDR,
                       reinterpret_cast<char*>(&reuse_address), &length)) return last_error();
        if (reuse_address) return -1;
    }
    if (::bind(impl_->socket, reinterpret_cast<sockaddr*>(&native), size)) {
        const int error = last_error();
        return error == 48 && impl_->reuse_port ? -1 : error;
    }
    impl_->bound = true; return 0;
}
bool HostSocket::listening() { std::lock_guard lock(impl_->mutex); return impl_->listener; }
int HostSocket::listen(int backlog) {
    std::lock_guard lock(impl_->mutex);
    impl_->refresh();
    // xnu-10002.81.5 uipc_socket.c::solisten, tcp_usrreq.c::tcp_usr_listen.
    if (impl_->datagram) return 102; // EOPNOTSUPP
    if (impl_->connected || impl_->status.connecting || impl_->status.disconnected) return 22;
    if (!impl_->bound) {
        sockaddr_storage address{};
        address.ss_family = impl_->domain == 30 ? AF_INET6 : AF_INET;
        int length = impl_->domain == 30 ? sizeof(sockaddr_in6) : sizeof(sockaddr_in);
        if (::bind(impl_->socket, reinterpret_cast<sockaddr*>(&address), length)) return last_error();
        impl_->bound = true;
    }
    if (backlog <= 0 || backlog > 128) backlog = 128;
    if (::listen(impl_->socket, backlog)) return last_error();
    impl_->backlog = backlog;
    impl_->bound = impl_->listener = true;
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
int HostSocket::connect(std::span<const uint8_t> address) {
    sockaddr_storage native{}; int size = 0;
    if (int e = host_address(address, native, size)) return e;
    if (native.ss_family != (impl_->domain == 30 ? AF_INET6 : AF_INET)) return 47;
    std::lock_guard lock(impl_->mutex);
    if (impl_->icmp) { // raw_ip.c rip_connect: records the foreign address
        impl_->icmp_peer = reinterpret_cast<sockaddr_in&>(native).sin_addr.s_addr;
        impl_->connected = true;
        return 0;
    }
    impl_->refresh();
    if (impl_->status.connecting) return 37;
    if (impl_->connected && !impl_->datagram) return 56;
    const bool local = native.ss_family == AF_INET6 ? IN6_IS_ADDR_LOOPBACK(&reinterpret_cast<sockaddr_in6&>(native).sin6_addr) != 0
                                                    : reinterpret_cast<sockaddr_in&>(native).sin_addr.S_un.S_un_b.s_b1 == 127;
    if (local && !impl_->datagram) {
        // Windows repeats a refused SYN for two seconds. Darwin reports the first refusal.
        TCP_INITIAL_RTO_PARAMETERS once{TCP_INITIAL_RTO_NO_SYN_RETRANSMISSIONS, TCP_INITIAL_RTO_NO_SYN_RETRANSMISSIONS};
        DWORD bytes = 0;
        WSAIoctl(impl_->socket, SIO_TCP_INITIAL_RTO, &once, sizeof once, nullptr, 0, &bytes, nullptr, nullptr);
    }
    if (::connect(impl_->socket, reinterpret_cast<sockaddr*>(&native), size)) {
        int error = last_error();
        if (error == 35) { impl_->bound = true; impl_->status.connecting = true; return 36; }
        return error;
    }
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
        address = guest_ipv4(peer ? impl_->icmp_peer : 0);
        return 0;
    }
    if (!peer && !impl_->bound && !impl_->connected && !impl_->status.connecting) {
        // XNU in_setsockaddr/in6_setsockaddr on an unbound PCB: ANY, port 0.
        address.assign(impl_->domain == 30 ? 28 : 16, 0);
        address[0] = uint8_t(address.size()); address[1] = uint8_t(impl_->domain);
        return 0;
    }
    int result = peer ? getpeername(impl_->socket, reinterpret_cast<sockaddr*>(&native), &size)
                      : getsockname(impl_->socket, reinterpret_cast<sockaddr*>(&native), &size);
    if (result) return last_error();
    address = guest_address(native, size); return 0;
}
int HostSocket::send(std::span<const uint8_t> data, int flags, std::span<const uint8_t> address, size_t& sent) {
    // sys/socket.h: MSG_OOB=1, MSG_DONTROUTE=4, MSG_DONTWAIT=0x80.
    if (flags & ~(1 | 4 | 0x80)) return -1;
    sockaddr_storage native{}; int size = 0;
    if (!address.empty()) if (int e = host_address(address, native, size)) return e;
    std::lock_guard lock(impl_->mutex);
    if (impl_->shut_write) return 32;
    if (impl_->icmp) {
        // ip_icmp.c icmp_dgram_send / rip_send: a connected socket takes no
        // address, an unconnected one needs it; icmp_dgram_ok admits only
        // informational types. Echo is the one Windows can send for us.
        uint32_t to = impl_->icmp_peer;
        if (size) {
            if (impl_->connected) return 56; // EISCONN
            if (native.ss_family != AF_INET) return 47;
            to = reinterpret_cast<sockaddr_in&>(native).sin_addr.s_addr;
        } else if (!impl_->connected) return 57; // ENOTCONN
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
    int result = sendto(impl_->socket, reinterpret_cast<const char*>(data.data()), int(data.size()), flags & 5,
                       size ? reinterpret_cast<sockaddr*>(&native) : nullptr, size);
    if (result == SOCKET_ERROR) return last_error();
    impl_->bound = true;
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
        impl_->refresh();
        if (!impl_->connected) return 57; // soreceive, PR_CONNREQUIRED
        if (data.empty()) { received = 0; return 0; }
        const auto available = impl_->incoming.size() - impl_->incoming_head;
        if (!available && !impl_->status.eof && !impl_->status.error) return 35;
        if (!available && impl_->status.error) return std::exchange(impl_->status.error, 0);
        const auto n = std::min(data.size(), available);
        if (n) std::copy_n(impl_->incoming.begin()+impl_->incoming_head, n, data.begin());
        sockaddr_storage peer{};
        int peer_size = sizeof peer;
        if (!getpeername(impl_->socket, reinterpret_cast<sockaddr*>(&peer), &peer_size))
            address = guest_address(peer, peer_size);
        received = n;
        if (flags & 2) return 0;
        impl_->incoming_head += n;
        if (impl_->incoming_head == impl_->incoming.size()) {
            impl_->incoming.clear();
            impl_->incoming_head = 0;
        }
        impl_->refresh(); // free space can admit queued transport bytes
        return 0;
    }
    if (impl_->icmp) {
        std::lock_guard queue(impl_->icmp->mutex);
        if (impl_->icmp->received.empty()) return 35;
        const auto& datagram = impl_->icmp->received.front();
        const size_t count = std::min(data.size(), datagram.bytes.size());
        std::memcpy(data.data(), datagram.bytes.data(), count);
        if (count < datagram.bytes.size() && truncated) *truncated = true;
        address = guest_ipv4(datagram.source);
        received = count;
        if (!(flags & 2)) impl_->icmp->received.pop_front(); // MSG_PEEK keeps it
        return 0;
    }
    // An unbound UDP PCB has no destination port on which data can arrive.
    // XNU soreceive waits (or returns EWOULDBLOCK); Winsock would return EINVAL.
    if (impl_->datagram && !impl_->bound && !impl_->connected) return 35;
    sockaddr_storage native{}; int size = sizeof native;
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
        if (receive_message(impl_->socket, &message, &bytes, nullptr, nullptr)) {
            const int error = last_error();
            if (error != 40) return error;
            bytes = DWORD(data.size());
            message.dwFlags |= MSG_TRUNC;
        }
        if ((message.dwFlags & MSG_TRUNC) && truncated) *truncated = true;
        received = bytes;
        if (message.namelen > 0) address = guest_address(native, message.namelen);
        // ip_savecontrol: IP_RECVTTL then IP_RECVTOS as one byte each;
        // ip6_savecontrol: IPV6_HOPLIMIT (47) then IPV6_TCLASS (36) as int.
        int32_t hops = -1, traffic = -1;
        bool six = false;
        for (WSACMSGHDR* m = WSA_CMSG_FIRSTHDR(&message); m; m = WSA_CMSG_NXTHDR(&message, m)) {
            const size_t length = m->cmsg_len - WSA_CMSG_LEN(0);
            int32_t v = 0;
            std::memcpy(&v, WSA_CMSG_DATA(m), std::min<size_t>(length, sizeof v));
            if (length == 1) v &= 0xff;
            if (m->cmsg_level == IPPROTO_IP && (m->cmsg_type == 21 || m->cmsg_type == IP_TTL)) hops = v;
            else if (m->cmsg_level == IPPROTO_IP && (m->cmsg_type == 40 || m->cmsg_type == IP_TOS)) traffic = v;
            else if (m->cmsg_level == IPPROTO_IPV6 && m->cmsg_type == 21) hops = v, six = true;
            else if (m->cmsg_level == IPPROTO_IPV6 && (m->cmsg_type == 39 || m->cmsg_type == 40)) traffic = v, six = true;
        }
        const unsigned wanted = impl_->receive_control >> (six ? 2 : 0);
        if (!six) {
            const uint8_t ttl = uint8_t(hops), tos = uint8_t(traffic);
            if ((wanted & kReceiveHops) && hops >= 0) darwin_control(*control, 0, 24, &ttl, 1);
            if ((wanted & kReceiveClass) && traffic >= 0) darwin_control(*control, 0, 27, &tos, 1);
        } else {
            if ((wanted & kReceiveHops) && hops >= 0) darwin_control(*control, 41, 47, &hops, 4);
            if ((wanted & kReceiveClass) && traffic >= 0) darwin_control(*control, 41, 36, &traffic, 4);
        }
        return 0;
    }
    int result = recvfrom(impl_->socket, reinterpret_cast<char*>(data.data()), int(data.size()), flags & 3,
                          reinterpret_cast<sockaddr*>(&native), &size);
    if (result == SOCKET_ERROR) {
        const int error = last_error();
        // Winsock truncates a datagram into the supplied buffer and reports
        // WSAEMSGSIZE. XNU soreceive returns the copied bytes and drops the tail.
        if (impl_->datagram && error == 40) { result = int(data.size()); if (truncated) *truncated = true; }
        else return error;
    }
    received = result;
    if (size > 0) address = guest_address(native, size);
    if (!impl_->datagram && !result) impl_->status.eof = true;
    return 0;
}
int HostSocket::shutdown(int how) {
    if (how < 0 || how > 2) return 22;
    std::lock_guard lock(impl_->mutex);
    if (!impl_->icmp && ::shutdown(impl_->socket, how)) return last_error();
    if (how != 1) impl_->shut_read = true;
    if (how != 1 && !impl_->datagram) {
        impl_->incoming.clear(); impl_->incoming_head = 0; // sorflush
    }
    if (how != 0) impl_->shut_write = true;
    ++impl_->status.read_sequence; ++impl_->status.write_sequence;
    return 0;
}
int HostSocket::linger(bool set, int32_t& on, int32_t& seconds) {
    std::lock_guard lock(impl_->mutex);
    if (impl_->icmp) {
        if (set) impl_->icmp_linger[0] = on, impl_->icmp_linger[1] = seconds;
        else on = impl_->icmp_linger[0], seconds = impl_->icmp_linger[1];
        return 0;
    }
    ::linger value{u_short(on != 0), u_short(seconds)};
    int size = sizeof value;
    const int result = set ? setsockopt(impl_->socket, SOL_SOCKET, SO_LINGER, reinterpret_cast<const char*>(&value), size)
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
    if (getsockopt(impl_->socket, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &size)) return last_error();
    const int recorded = std::exchange(impl_->status.error, 0);
    return recorded ? recorded : darwin_error(error);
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
        if (setsockopt(impl_->socket,SOL_SOCKET,option,reinterpret_cast<const char*>(&value),sizeof value))
            return last_error();
        capacity = value;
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
        if (set) impl_->reuse_port = value != 0;
        else value = impl_->reuse_port ? 0x200 : 0;
        return 0;
    }
    // ip_ctloutput IP_RECVTTL (24) / IP_RECVTOS (27) and ip6_ctloutput
    // IPV6_RECVHOPLIMIT (37) / IPV6_RECVTCLASS (35): option bits after which
    // ip_savecontrol / ip6_savecontrol add a control message to each datagram.
    if ((level == 0 && (name == 24 || name == 27)) || (level == 41 && (name == 37 || name == 35))) {
        const unsigned bit = (name == 24 || name == 37 ? kReceiveHops : kReceiveClass) << (level == 41 ? 2 : 0);
        std::lock_guard lock(impl_->mutex);
        if (!set) { value = (impl_->receive_control & bit) != 0; return 0; }
        // ws2ipdef.h: IP_RECVTTL / IPV6_HOPLIMIT 21, IP_RECVTOS / IPV6_RECVTCLASS 40.
        const DWORD on = value != 0;
        if (setsockopt(impl_->socket, level == 0 ? IPPROTO_IP : IPPROTO_IPV6, bit & (kReceiveHops | kReceiveHops << 2) ? 21 : 40,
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
        if (impl_->datagram && setsockopt(impl_->socket, IPPROTO_IPV6, IPV6_DONTFRAG,
                                          reinterpret_cast<const char*>(&on), sizeof on)) return last_error();
        impl_->dont_fragment = on != 0;
        return 0;
    }
    int native_level = level, native_name = -1;
    if (level == 0xffff) {
        native_level = SOL_SOCKET;
        switch (name) {
        case 2: if (!set) { value = listening() ? 2 : 0; return 0; } return 42; // SO_ACCEPTCONN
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
    int result = set ? setsockopt(impl_->socket, native_level, native_name, reinterpret_cast<const char*>(&value), size)
                     : getsockopt(impl_->socket, native_level, native_name, reinterpret_cast<char*>(&value), &size);
    if (result) return last_error();
    if (set && level == 6 && name == 2) impl_->requested_mss = value;
    // sogetoptlock returns the option bit; tcp_ctloutput returns TF_NODELAY.
    if (!set && value && level == 0xffff && (name == 4 || name == 8 || name == 0x10 || name == 0x20)) value = name;
    if (!set && value && level == 6 && name == 1) value = 4;
    return 0;
}
}
#endif
