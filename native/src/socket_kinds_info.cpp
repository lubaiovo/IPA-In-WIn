// xnu-10002.81.5 bsd/kern/proc_info.c pid_socketinfo, bsd/kern/socket_info.c
// fill_socketinfo / fill_common_sockinfo / fill_sockbuf_info for PF_INET and
// PF_INET6 TCP (SOCKINFO_TCP) and UDP (SOCKINFO_IN) sockets and PF_LOCAL
// sockets (SOCKINFO_UN), from this runtime's guest socket model.
//
// What the guest kernel holds itself is exact: identities, generation,
// options, linger, socket state, the receive storage, low waters, timeouts,
// knotes, addresses, TTL/TOS. UDP datagrams wait in the Windows socket, so
// the receive count is the bytes Windows reports pending. The TCP control
// block lives in the Windows transport, so its fields come from SIO_TCP_INFO (as TCP_INFO and
// SIOCGCONNINFO already do) converted by the XNU rules cited at each field;
// see docs/analysis/socket-info-plan.md for the list of converted fields.
#include "kernel_files.h"
#include "guest_process.h"
#include "network_interfaces.h"
#include "local_stream.h"
#include <algorithm>
#include <cstring>
#include <optional>

namespace ipa {
namespace {
// bsd/sys/proc_info.h struct in_sockinfo and struct tcp_sockinfo (arm64).
struct InSockInfo {
    int32_t foreign_port, local_port;
    uint64_t generation;
    uint32_t flags, flow;
    uint8_t version, ttl;
    uint32_t reserved;
    uint8_t foreign[16], local[16];
    uint8_t tos;
    struct {
        uint8_t hop_limit;
        int32_t checksum;
        uint16_t interface;
        int16_t hops;
    } v6;
};
struct TcpSockInfo {
    InSockInfo in;
    int32_t state, timers[4], segment;
    uint32_t flags, reserved;
    uint64_t control_block;
};
static_assert(offsetof(InSockInfo, generation) == 8 && offsetof(InSockInfo, version) == 24 &&
              offsetof(InSockInfo, foreign) == 32 && offsetof(InSockInfo, local) == 48 &&
              offsetof(InSockInfo, tos) == 64 && offsetof(InSockInfo, v6) == 68 && sizeof(InSockInfo) == 80);
static_assert(offsetof(TcpSockInfo, state) == 80 && offsetof(TcpSockInfo, segment) == 100 &&
              offsetof(TcpSockInfo, control_block) == 112 && sizeof(TcpSockInfo) == 120);
static_assert(sizeof(TcpSockInfo) <= sizeof(socket_abi::SocketInfo::control) + sizeof(socket_abi::SocketInfo::rest));

// tcp_fsm.h
constexpr int closed = 0, listen = 1, syn_sent = 2, established = 4, fin_wait_2 = 9, time_wait = 10;
// tcp_timer.h with TCP_RETRANSHZ 1000: timer values are milliseconds.
constexpr int32_t keep_init = 75 * 1000, keep_idle = 120 * 60 * 1000, msl = 15 * 1000;
constexpr int32_t rexmt_slop = 200, rtt_min = 100; // tcp_timer.c tcp_rexmt_slop, tcp_TCPTV_MIN

// sballoc: every mbuf adds _MSIZE (512 on arm64, sys/mbuf.h) and its
// cluster. Socket data is carried in 2 KiB clusters (MCLBYTES).
uint32_t mbuf_memory(uint64_t bytes) {
    const uint64_t clusters = (bytes + socket_abi::cluster_bytes - 1) / socket_abi::cluster_bytes;
    return uint32_t(std::min<uint64_t>(clusters * (512 + socket_abi::cluster_bytes), UINT32_MAX));
}

bool mapped_address(const std::vector<uint8_t>& sa) {
    return sa.size() >= 24 && sa[1] == 30 && std::all_of(sa.begin() + 8, sa.begin() + 18, [](uint8_t b) { return !b; }) &&
           sa[18] == 0xff && sa[19] == 0xff;
}
bool unspecified_address(const std::vector<uint8_t>& sa) {
    const size_t begin = sa.size() > 1 && sa[1] == 30 ? 8 : 4, end = begin == 8 ? 24 : 8;
    return sa.size() < end || std::all_of(sa.begin() + begin, sa.begin() + end, [](uint8_t b) { return !b; });
}

// sockaddr_in / sockaddr_in6 to the inpcb fields: port in network order,
// IPv4 in the last word of in4in6_addr, IPv6 as is. A v4-mapped address
// makes the PCB IPv4 (in6_sin6_2_sin before in_pcbbind / in_pcbconnect).
void address_of(const std::vector<uint8_t>& sa, int32_t& port, uint8_t (&address)[16]) {
    if (sa.size() >= 4) port = int32_t(sa[2]) | int32_t(sa[3]) << 8;
    if (sa.size() >= 8 && sa[1] == 2) std::memcpy(address + 12, &sa[4], 4);
    if (mapped_address(sa)) std::memcpy(address + 12, &sa[20], 4);
    else if (sa.size() >= 24 && sa[1] == 30) std::memcpy(address, &sa[8], 16);
}
}

uint32_t KernelFiles::shared_status(const Descriptor& descriptor) const {
    // PROC_FP_SHARED is fg_count > 1. Only installed fileprocs count; temporary
    // C++ owners of the open file do not.
    for (const auto& [fd, other] : descriptors_)
        if (&other != &descriptor && other.file == descriptor.file) return 1;
    return 0;
}

void KernelFiles::attach_internet_pcb(Socket& socket) {
    // socreate_internal allocates the socket; pr_attach (tcp_attach,
    // udp_attach, rip_attach) calls in_pcballoc: inp_gencnt = ++ipi_gencnt
    // of the protocol's pcbinfo. tcp_newtcpcb sets up the tcpcb in the same
    // allocation (struct inp_tp).
    socket.socket_object = namespace_->next_socket_object++;
    socket.pcb_object = namespace_->next_socket_object++;
    if (socket.protocol == 6) socket.protocol_object = namespace_->next_socket_object++;
    const size_t table = socket.protocol == 6 ? 0 : socket.protocol == 17 ? 1 : 2;
    socket.generation = ++namespace_->pcb_generations[table];
}

void KernelFiles::attach_local_pcb(Socket& socket) {
    // socreate_internal and unp_attach: the socket and its unpcb. unp_attach
    // drops the datagram so_snd low water to 1 (soreserve made it MCLBYTES).
    socket.socket_object = namespace_->next_socket_object++;
    socket.pcb_object = namespace_->next_socket_object++;
    if (socket.type == 2) socket.tcp_low[0] = 1;
}

void KernelFiles::fill_local_info(const Descriptor& descriptor, ProcFdSocketInfoSnapshot& snapshot) const {
    const auto& file = *descriptor.file;
    const auto& socket = *file.socket;
    const auto& stream = socket.local;
    const auto account = stream ? stream->accounting() : LocalStream::Accounting{};
    snapshot.status |= shared_status(descriptor);

    auto& out = snapshot.output.emplace(); // pid_socketinfo bzero
    out.open_flags = snapshot.open_flags;
    out.status = snapshot.status;
    out.offset = file.offset;
    out.type = 2; // DTYPE_SOCKET
    out.guard_flags = snapshot.guard_flags;
    auto& si = out.info;
    si.socket = socket.socket_object;
    si.pcb = socket.pcb_object;
    si.type = socket.type;
    si.family = 1;
    si.protocol = 0; // uipc_proto.c localsw pr_protocol
    si.options = uint16_t(socket.options);
    si.linger = int16_t(socket.linger[1]);

    // unp_connect2 / soconnect2: SS_ISCONNECTED. unp_disconnect when the
    // peer detaches: a stream end becomes SS_ISDISCONNECTED with both
    // directions shut; a datagram end only loses SS_ISCONNECTED (unp_drop
    // leaves ECONNRESET in so_error). uipc_shutdown: socantsendmore here and
    // (unp_shutdown, streams) socantrcvmore at the peer; SHUT_RD socantrcvmore.
    const bool linked = stream && !account.peer_detached;
    uint16_t so_state = (socket.uid == 0 ? 0x80 : 0) | (file.flags & 4 ? 0x100 : 0) | (file.flags & 0x40 ? 0x200 : 0);
    if (linked) so_state |= 0x2;
    else if (stream && !account.datagram) so_state |= 0x2000 | 0x20 | 0x10;
    if (account.write_closed) so_state |= 0x10;
    if (account.read_closed || (!account.datagram && account.peer_write_closed)) so_state |= 0x20;
    si.state = so_state;
    if (stream) si.error = uint16_t(stream->state().error);

    // unp_attach: soreserve(unpst_sendspace, unpst_recvspace) = PIPSIZ for
    // streams, unpdg_sendspace 2048 / unpdg_recvspace 4096 for datagrams;
    // SB_UNIX on both and SB_RECV on so_rcv; SO_SNDBUF / SO_RCVBUF sbreserve
    // with SB_USRSIZE. uipc_send (streams) appends to the peer's so_rcv and
    // lowers this so_snd hiwat / mbmax by what that holds; so_snd stays empty.
    auto fill_buffer = [&](socket_abi::BufferInfo& buffer, size_t side) {
        const size_t reserved = stream ? stream->capacity(side == 0) : size_t(socket.buffer_bytes[side]);
        buffer.high = uint32_t(reserved);
        buffer.max_memory = std::min(buffer.high * 8, socket_abi::sb_max);
        buffer.low = side ? 1u : uint32_t(std::min<int64_t>(socket.tcp_low[0], int64_t(reserved)));
        buffer.ticks = snapshot.timeout_ticks[side];
        const auto& knotes = socket.knotes[side];
        const bool attached = std::any_of(knotes.begin(), knotes.end(),
            [](const auto& watch) { return !ControlEndpoint::expired(watch); });
        buffer.flags = uint16_t(0x100 | (side ? 0x4 : 0) | (socket.tcp_user_size[side] ? 0x200 : 0) |
                                (file.flags & 0x40 ? 0x10 : 0) | (attached ? 0x40 : 0));
    };
    fill_buffer(si.send, 0);
    fill_buffer(si.receive, 1);
    // so_rcv: the data, plus for datagrams the sun_noname MT_SONAME and any
    // SCM_RIGHTS record (sbappendaddr). Memory: an mbuf per datagram for the
    // address and clusters for the data.
    si.receive.bytes = uint32_t(std::min<size_t>(account.bytes + account.protocol_bytes, UINT32_MAX));
    si.receive.memory = account.datagram ? uint32_t(std::min<uint64_t>(uint64_t(account.records) * 512 +
                                                                         mbuf_memory(account.bytes), UINT32_MAX))
                                         : mbuf_memory(account.bytes);
    if (linked && !account.datagram) {
        const uint32_t peer_memory = mbuf_memory(account.peer_bytes);
        si.send.high -= uint32_t(std::min<size_t>(account.peer_bytes, si.send.high));
        si.send.max_memory -= std::min(peer_memory, si.send.max_memory);
    }

    // fill_socketinfo PF_UNIX: SOCKINFO_UN with unp_conn, its socket and
    // its unp_addr. No guest socket has its own unp_addr (bind is not
    // modeled), so unsi_addr stays empty.
    si.kind = 3;
    struct UnSockInfo {
        uint64_t connected_socket, connected_pcb;
        uint8_t address[255], peer_address[255];
    } info{};
    static_assert(offsetof(UnSockInfo, peer_address) == 271 && sizeof(UnSockInfo) == 528);
    if (linked) {
        info.connected_socket = socket.peer_socket_object;
        info.connected_pcb = socket.peer_pcb_object;
        std::memcpy(info.peer_address, socket.peer_address.data(), std::min<size_t>(socket.peer_address.size(), 255));
    }
    std::memcpy(&si.control, &info, sizeof info);
}

void KernelFiles::fill_internet_info(const Descriptor& descriptor, ProcFdSocketInfoSnapshot& snapshot) const {
    const auto& file = *descriptor.file;
    const auto& socket = *file.socket;
    const auto& host = socket.host;
    const auto account = host ? host->accounting() : HostSocket::Accounting{};
    const bool stream = socket.protocol == 6;
    const auto tcp = stream && host && !account.listening ? host->tcp() : HostSocket::Tcp{};
    snapshot.status |= shared_status(descriptor);

    auto& out = snapshot.output.emplace(); // pid_socketinfo bzero
    out.open_flags = snapshot.open_flags;
    out.status = snapshot.status;
    out.offset = file.offset;
    out.type = 2; // DTYPE_SOCKET
    out.guard_flags = snapshot.guard_flags;
    auto& si = out.info;

    // TCP state: a listening PCB is TCPS_LISTEN (tcp_usr_listen); one that
    // never sent a SYN is TCPS_CLOSED (tcp_newtcpcb). Otherwise the
    // transport's state, mapped from Windows TCPSTATE to tcp_fsm.h.
    int state = closed;
    if (account.listening) state = listen;
    else if (stream && (account.connecting || account.connected || account.disconnected)) state = int(tcp.state);
    if (account.connecting && state == closed) state = syn_sent;
    const bool synchronized = state >= established;

    // fill_common_sockinfo
    si.socket = socket.socket_object;
    si.pcb = socket.pcb_object;
    si.type = socket.type;
    si.family = socket.domain;
    si.protocol = socket.protocol;
    si.options = uint16_t(socket.options | (account.listening ? 0x2u : 0u)); // solisten: SO_ACCEPTCONN
    si.linger = int16_t(socket.linger[1]);
    // so_state: socreate_internal SS_PRIV for root, soo_ioctl FIONBIO /
    // FIOASYNC; soisconnecting / soisconnected; socantsendmore /
    // socantrcvmore; soisdisconnected (tcp_input) in TIME_WAIT, or in
    // FIN_WAIT_2 once nothing more can be received, or when dropped.
    uint16_t so_state = (socket.uid == 0 ? 0x80 : 0) | (file.flags & 4 ? 0x100 : 0) | (file.flags & 0x40 ? 0x200 : 0);
    // udp_connect / udp6_connect: soisconnected. UDP is never disconnected
    // by its peer.
    const bool disconnected = stream && (account.disconnected || state == time_wait ||
                              (state == fin_wait_2 && account.read_closed) ||
                              (state == closed && (account.connected || account.read_closed || account.write_closed)));
    if (disconnected) so_state |= 0x2000 | 0x20 | 0x10;
    else {
        if (account.connecting) so_state |= 0x4;
        if (account.connected) so_state |= 0x2;
        if (account.read_closed) so_state |= 0x20;
        if (account.write_closed) so_state |= 0x10;
    }
    si.state = so_state;
    // solisten: so_qlimit = min(backlog, somaxconn); so_qlen counts
    // completed connections. Windows keeps the incomplete queue (so_incqlen).
    if (account.listening) {
        si.queued = uint16_t(account.completed);
        si.limit = uint16_t(account.backlog);
    }
    si.error = uint16_t(account.error);

    // fill_sockbuf_info. tcp_attach sets SB_AUTOSIZE unless SO_SNDBUF /
    // SO_RCVBUF set SB_USRSIZE (udp_attach sets neither); socreate_internal sets SB_RECV; FIOASYNC
    // sets SB_ASYNC on both; a live knote sets SB_KNOTE (filt_sorattach,
    // filt_sowattach). mbmax is sbreserve's hiwat * sb_efficiency (8).
    auto fill_buffer = [&](socket_abi::BufferInfo& buffer, size_t side) {
        buffer.high = uint32_t(socket.buffer_bytes[side]);
        buffer.max_memory = std::min(buffer.high * 8, socket_abi::sb_max);
        buffer.low = uint32_t(socket.tcp_low[side]);
        buffer.ticks = snapshot.timeout_ticks[side];
        const auto& knotes = socket.knotes[side];
        const bool attached = std::any_of(knotes.begin(), knotes.end(),
            [](const auto& watch) { return !ControlEndpoint::expired(watch); });
        buffer.flags = uint16_t((side ? 0x4 : 0) | (socket.tcp_user_size[side] ? 0x200 : stream ? 0x400 : 0) |
                                (file.flags & 0x40 ? 0x10 : 0) | (attached ? 0x40 : 0));
    };
    fill_buffer(si.send, 0);
    fill_buffer(si.receive, 1);
    // The receive sockbuf is the guest receive storage. The send sockbuf
    // holds every written byte until the peer acknowledges it (sbdrop in
    // tcp_input): written - (unique bytes sent - bytes in flight).
    // udp_input appends each datagram with sbappendaddr: an MT_SONAME mbuf
    // (sockaddr_in, or sockaddr_in6 for an IPv6 socket) before the data.
    // Windows tells the pending bytes, not how many datagrams hold them:
    // they are counted as one datagram. UDP never queues in so_snd.
    si.receive.bytes = uint32_t(std::min<uint64_t>(account.queued, UINT32_MAX));
    if (!stream && account.queued)
        si.receive.bytes = uint32_t(std::min<uint64_t>(account.queued + (socket.domain == 30 ? 28 : 16), UINT32_MAX));
    uint64_t unacknowledged = 0;
    if (stream && !disconnected && account.written) {
        const uint64_t unique = tcp.sent > tcp.retransmitted ? tcp.sent - tcp.retransmitted : 0;
        const uint64_t acknowledged = unique > tcp.in_flight ? unique - tcp.in_flight : 0;
        unacknowledged = account.written > acknowledged ? account.written - acknowledged : 0;
    }
    si.send.bytes = uint32_t(std::min<uint64_t>(unacknowledged, UINT32_MAX));
    si.receive.memory = stream ? mbuf_memory(si.receive.bytes) :
                        account.queued ? 512 + mbuf_memory(account.queued) : 0; // MSIZE for the address
    si.send.memory = mbuf_memory(si.send.bytes);

    // fill_socketinfo: PF_INET / PF_INET6 is SOCKINFO_IN, SOCKINFO_TCP with a tcpcb.
    si.kind = stream ? 2 : 1;
    TcpSockInfo info{};
    auto& in = info.in;
    std::vector<uint8_t> local, remote;
    if (host) {
        if (account.bound || account.connecting || account.connected || account.listening)
            if (host->name(false, local)) local.clear();
        if ((account.connecting || account.connected) && host->name(true, remote)) remote = socket.foreign;
        if (account.disconnected) remote = socket.foreign;
    }
    address_of(remote, in.foreign_port, in.foreign);
    address_of(local, in.local_port, in.local);
    in.generation = socket.generation;
    const auto option = [&](int level, int name) -> std::optional<int32_t> {
        const auto it = socket.other_options.find({level, name});
        if (it == socket.other_options.end()) return std::nullopt;
        return it->second;
    };
    // inp_vflag (INP_IPV4 1, INP_IPV6 2, INP_V4MAPPEDV6 4). tcp_attach: IPV6;
    // udp6_attach: IPV6, and IPV4 while ip6_mapped_addr_on (v6only 0).
    // IPV6_V6ONLY clears or sets IPV4 before bind. tcp6_usr_bind /
    // udp6_bind and tcp6_usr_listen (anonymous): IPV6, plus IPV4 for an
    // unspecified address unless V6ONLY; a v4-mapped address makes the PCB
    // IPV4 (UDP also V4MAPPEDV6). tcp6_usr_connect / udp6_connect: the same
    // for a v4-mapped peer, otherwise IPV6 alone.
    uint8_t vflag = 1;
    if (socket.domain == 30) {
        const auto v6only = option(41, 27);
        const bool dual = !v6only.value_or(0);
        const uint8_t mapped = stream ? 1 : 5;
        vflag = (stream ? v6only && dual : dual) ? 3 : 2;
        if (!remote.empty()) vflag = mapped_address(remote) ? mapped : 2;
        else if (socket.bound && !local.empty())
            vflag = dual && unspecified_address(local) ? 3 : dual && mapped_address(local) ? mapped : 2;
        else if (account.listening) vflag = dual ? 3 : 2;
    }
    in.version = vflag;
    in.ttl = socket.ttl; // tcp_newtcpcb / udp_attach: ip_defttl unless IP_TTL
    // inp_flags: in_pcballoc sets IN6P_AUTOFLOWLABEL (ip6_auto_flowlabel 1)
    // for every PCB and IN6P_IPV6_V6ONLY only by IPV6_V6ONLY (net.inet6.ip6.
    // v6only 0); in_pcbbind INP_ANONPORT; in_pcbconnect INP_INADDR_ANY.
    in.flags = 0x800000 | (socket.anonymous_port ? 0x40 : 0) | (socket.unspecified_local ? 0x800 : 0) |
               (socket.domain == 30 && option(41, 27).value_or(0) ? 0x8000 : 0);
    in.tos = socket.domain == 2 ? socket.tos : 0;
    // tcp_attach / udp6_attach: in6p_hops = -1; udp6_attach: in6p_cksum = -1.
    if (socket.domain == 30) {
        in.v6.hops = int16_t(option(41, 4).value_or(-1));
        if (!stream) in.v6.checksum = -1;
    }
    if (!stream) {
        std::memcpy(&si.control, &in, sizeof in);
        return;
    }

    info.state = state;
    // tcp_newtcpcb: t_maxseg = tcp_mssdflt (TCP_MSS 512) or tcp_v6mssdflt
    // (TCP6_MSS 1024) until tcp_mss sets the negotiated segment.
    info.segment = synchronized && tcp.segment ? int32_t(tcp.segment) : socket.domain == 30 ? 1024 : 512;
    // t_flags: tcp_newtcpcb TF_REQ_SCALE | TF_REQ_TSTMP (tcp_do_timestamps);
    // TCP_NODELAY; tcp_dooptions TF_RCVD_TSTMP; tcp_mss TF_PMTUD
    // (path_mtu_discovery); TF_TIMER_ONLIST while a timer runs.
    uint32_t flags = 0x20 | 0x80 | (socket.no_delay ? 0x4 : 0);
    if (synchronized) flags |= 0x4000000 | (tcp.timestamps ? 0x100 : 0);
    // t_timer, as OFFSET_FROM_START right after the timer list ran:
    // retransmission while data is in flight (TCP_REXMTVAL with the first
    // sample's rttvar = srtt / 2, plus tcp_rexmt_slop); keep-alive from
    // the SYN (tcp_keepinit) and in synchronized states (tcp_keepalive_reset,
    // TCP_CONN_KEEPIDLE); 2*MSL in TIME_WAIT.
    const int32_t srtt = int32_t(tcp.rtt / 1000);
    const int32_t rexmt = std::max(rtt_min, srtt + 4 * (srtt / 2)) + rexmt_slop;
    if (tcp.in_flight && state != time_wait) info.timers[0] = rexmt;
    if (tcp.in_flight == 0 && unacknowledged && tcp.send_window == 0 && synchronized) info.timers[1] = rexmt;
    const auto keep = option(6, 0x10); // TCP_KEEPALIVE, seconds
    const int32_t idle = (socket.options & 0x8) && keep && *keep ? *keep * 1000 : keep_idle;
    if (state == syn_sent) info.timers[2] = keep_init;
    else if (synchronized && state != time_wait) info.timers[2] = idle;
    if (state == time_wait) info.timers[3] = 2 * msl;
    // tcp_input FIN_WAIT_1 -> FIN_WAIT_2 with SS_CANTRCVMORE: TCP_CONN_MAXIDLE
    // (tcp_keepcnt 8 * tcp_keepintvl 75 s).
    if (state == fin_wait_2 && account.read_closed) info.timers[3] = 8 * 75 * 1000;
    if (std::any_of(std::begin(info.timers), std::end(info.timers), [](int32_t t) { return t != 0; }))
        flags |= 0x40000000;
    info.flags = flags;
    info.control_block = socket.protocol_object;
    std::memcpy(&si.control, &info, sizeof info);
}
}
