// Multicast groups, the interface a socket is bound to, and the other options of
// ip_ctloutput / ip6_ctloutput that belong to an interface.
#pragma once
#include <array>
#include <cstdint>
#include <functional>
#include <set>
#include <vector>

namespace ipa {
class HostSocket;

struct MulticastOptions { // netinet/ip_var.h ip_moptions, netinet6/ip6_var.h ip6_moptions
    struct Membership {
        uint32_t index = 0;
        std::vector<uint8_t> group;  // the bare address, 4 or 16 bytes
        bool include = false;        // MCAST_INCLUDE: only from `sources`; else from all but `sources`
        std::set<std::vector<uint8_t>> sources;
    };
    uint32_t interface_index = 0;
    std::array<uint8_t, 4> address{}; // imo_multicast_addr: IP_MULTICAST_IF given as 0.x.x.x
    uint8_t hops = 1, loop = 1;       // IP_DEFAULT_MULTICAST_TTL, IP_DEFAULT_MULTICAST_LOOP
    std::vector<Membership> memberships;
};

// What the inpcb keeps of these options.
struct InterfaceOptions {
    MulticastOptions v4, v6;
    uint32_t bound = 0;           // inp_boundifp
    int32_t port_range = 0;       // INP_HIGHPORT
    bool no_cellular = false, receive_options = false, receive_return_options = false, background = false;
    bool chosen = false;          // the default interface of multicast has been given to Windows
};

struct SocketOption {
    int domain, type;
    bool set;
    int level, name;
    uint32_t size;                                   // sopt_valsize
    std::function<bool(void*, size_t)> read;         // of the guest's value, `size` bytes at most
    std::vector<uint8_t> out;                        // sooptcopyout, before it is cut to `size`
};
// The errno, 0, kNotImplemented, or kOtherOption when the option is not one of these.
constexpr int kNotImplemented = -1, kOtherOption = -2;
int interface_option(InterfaceOptions& options, SocketOption& call, HostSocket* host, bool network);
// Before the first datagram to a group: ip_output sends it out of the interface
// of the default route, Windows out of whichever has the lowest metric.
void choose_multicast_interface(InterfaceOptions& options, int domain, const std::vector<uint8_t>& peer, HostSocket& host, bool network);
}
