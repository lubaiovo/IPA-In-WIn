// Windows transport. All addresses and errors at this boundary use Darwin ABI.
#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace ipa {
constexpr int32_t kUdpReceiveSpace = 786896; // udp_usrreq.c udp_recvspace
class HostSocket;
// The TCP and UDP ports of a device that is online without local_network, as its
// processes see them. One table for all processes of an IpcDomain.
struct LocalPorts;
std::shared_ptr<LocalPorts> make_local_ports();
class HostNetwork {
public:
    // loopback_only: a device without a network. Its sockets reach lo0 and nothing
    // else, and no Windows socket of it is bound to an address of another interface.
    // Online, only local_network permits listeners and group memberships off lo0.
    explicit HostNetwork(std::function<void(const std::string&)> changed, bool loopback_only = false, bool local_network = false,
                         std::shared_ptr<LocalPorts> ports = nullptr, bool trace = false);
    ~HostNetwork();
    void stop();
    void wake();
    std::shared_ptr<HostSocket> open(int domain, int type, int& error, uint32_t uid = 0);
    // SOCK_DGRAM IPPROTO_ICMP or IPPROTO_ICMPV6, served by the host's ICMP echo API.
    std::shared_ptr<HostSocket> open_icmp(int domain, int& error);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
class HostSocket {
public:
    ~HostSocket();
    struct State {
        bool readable = false, writable = false, eof = false, connecting = false, read_closed = false, write_closed = false,
             connected = false, disconnected = false;
        int error = 0;
        int64_t bytes = 0;
        int queued_connections = -1; // only meaningful on a listening socket
        uint64_t read_sequence = 0, write_sequence = 0;
    };
    // ReadEdge is for EV_CLEAR: count new UDP records behind an unread head.
    enum class Interest { Both, Read, ReadEdge };
    // Read scans can skip sampling write readiness. Query Both before
    // using writable, including after an earlier Read on the same socket.
    State state(int32_t read_target = 1, Interest interest = Interest::Both);
    // TCP EVFILT_READ only. The transport lock protects the guest limits
    // together with the bytes, EOF and connection queue being sampled.
    void tcp_read_limits(int32_t low, int32_t high);
    // TCP EVFILT_WRITE: whether SO_SNDLOWAT is what sbreserve chose. Another one has no Winsock counterpart.
    void usual_send_low(bool usual);
    bool usual_send_low() const;
    State tcp_read_note(int64_t watermark);
    int next_read_size(int32_t& bytes); // SO_NREAD, one record for UDP
    State observed_state() const; // diagnostics only, never consume pending network events
    // What the guest kernel holds for this transport (proc_info socket_info),
    // read without consuming pending network events.
    struct Accounting {
        bool datagram = false, listening = false, connected = false, connecting = false, bound = false,
             read_closed = false, write_closed = false, disconnected = false;
        int error = 0;
        uint64_t queued = 0;  // stream bytes in the guest receive storage; UDP: bytes Windows holds (FIONREAD)
        uint64_t written = 0; // stream bytes the guest has handed to the transport
        size_t completed = 0, backlog = 0; // listening: completed connections, the backlog limit
    };
    Accounting accounting() const;
    int bind(std::span<const uint8_t> address);
    int listen(int backlog);
    std::shared_ptr<HostSocket> accept(std::vector<uint8_t>& address, int& error);
    // `early`: connectx with CONNECT_RESUME_ON_READ_WRITE or with data (SOF1_PRECONNECT_DATA).
    // The connection starts at once; what the guest writes before it stands is kept for it.
    int connect(std::span<const uint8_t> address, bool early = false);
    void connection_timeout(int32_t seconds); // TCP_CONNECTIONTIMEOUT, before connect
    int inline_urgent(bool on);               // SO_OOBINLINE
    std::array<uint32_t, 8> icmp6_filter() const;
    void icmp6_filter(const std::array<uint32_t, 8>&);
    int name(bool peer, std::vector<uint8_t>& address);
    int write_check(); // addressless soo_write, before copying the payload
    int send(std::span<const uint8_t> data, int flags, std::span<const uint8_t> address, size_t& sent);
    // `control`, when given, receives the Darwin control messages (cmsghdr
    // records) for IPv4 TTL, packet info, TOS and IPv6 hop limit/class.
    int receive(std::span<uint8_t> data, int flags, std::vector<uint8_t>& address, size_t& received, bool* truncated = nullptr,
                std::vector<uint8_t>* control = nullptr);
    int shutdown(int how);
    int option(bool set, int level, int name, int32_t& value);
    // multicast.cpp. An interface of 0 is none; for a group it is the loopback of Windows.
    enum class Group { Join, Leave, Block, Unblock, JoinSource, LeaveSource };
    int multicast_group(Group change, uint32_t index, const std::vector<uint8_t>& group, const std::vector<uint8_t>& source);
    int multicast_interface(uint32_t index);
    int multicast_hops(int hops);
    int multicast_loop(bool on);
    int bind_interface(uint32_t index);
    int linger(bool set, int32_t& on, int32_t& seconds);
    int take_error();
    bool listening();
    // Byte counts, sizes in bytes, times in microseconds. `state` is a Darwin TCPS_*.
    struct Tcp {
        uint32_t state = 0, segment = 0, rtt = 0, best_rtt = 0, in_flight = 0, congestion = 0, send_window = 0,
                 receive_window = 0, reordered = 0, retransmitted = 0, syn_retransmitted = 0;
        uint64_t sent = 0, received = 0;
        bool timestamps = false;
    };
    Tcp tcp();
private:
    // Caller holds the socket lock. Also used to collect whole UDP
    // records when an EV_CLEAR reader needs to distinguish new arrivals.
    int receive_transport(std::span<uint8_t>, int, std::vector<uint8_t>&, size_t&, bool*, std::vector<uint8_t>*, bool staging = false);
    void collect_datagrams();
    friend class HostNetwork;
    struct Impl;
    explicit HostSocket(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};
}
