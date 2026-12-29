// Read-only projection of Windows interfaces/routes into the Darwin namespace.
#pragma once
#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>
namespace ipa {
struct NetworkAddress {
    std::vector<uint8_t> bytes;
    uint8_t prefix = 0;
    uint32_t flags = 0; // IPv6: netinet6/in6_var.h IN6_IFF_*
};
struct NetworkInterface {
    uint32_t index = 0, generation = 0, functional_type = 0, mtu = 0, flags = 0;
    size_t adapter_order = 0; // Windows route preference before sorting by guest ifindex
    uint8_t type = 0;
    std::string name;
    std::vector<uint8_t> hardware;
    std::vector<NetworkAddress> addresses;
    bool has_dns = false;
    uint64_t speed = 0;
    uint64_t luid = 0; // of the Windows adapter
    // if_data order: ipackets,ierrors,opackets,oerrors,collisions,ibytes,
    // obytes,imcasts,omcasts,iqdrops,noproto.
    std::array<uint64_t, 11> counters{};
};
struct NetworkRoute {
    uint32_t index = 0, metric = 0;
    uint8_t prefix_length = 0;
    bool local = false, direct = false;
    std::vector<uint8_t> source, gateway;
};
std::vector<NetworkInterface> network_interfaces();
// The addresses alone, for each datagram: a finished table that the change
// notifications of Windows renew in the background. The call does not read the
// adapters itself, except for the first table, after a failed refresh,
// or, with `current`, while the
// table for a change that was reported is not there yet.
struct NetworkAddresses {
    struct Entry { std::vector<uint8_t> bytes; uint32_t index; };
    std::vector<Entry> list;
    uint64_t changes = 0;
};
std::shared_ptr<const NetworkAddresses> network_addresses(bool current = false);
uint64_t network_changes(); // reports of a changed interface, address or route so far
// The attached ifnets: the projected Windows adapters with a network, lo0 alone without one.
std::vector<NetworkInterface> attached_interfaces(bool network);
std::vector<uint8_t> network_ifconf(size_t capacity, bool network);
// The netmask of the address as a sockaddr of its family.
std::vector<uint8_t> network_mask(const NetworkAddress&);
std::string network_resolver_config();
// The interface whose name servers answer for this name: the one with a matching domain of its own, else the one
// that carries the default route. 0 when that one has no name servers.
uint32_t network_resolver_interface(const std::string& name);
std::optional<NetworkRoute> network_route(std::span<const uint8_t> destination, uint32_t scope = 0);
// Loopback: 127/8, ::1, their mapped form, and the unspecified address, which
// in_pcbladdr / in6_pcbladdr replace with the first local address (lo0's offline).
bool loopback_destination(std::span<const uint8_t> address);
// The route among the attached ifnets: without a network only lo0 leads anywhere.
std::optional<NetworkRoute> attached_route(std::span<const uint8_t> destination, uint32_t scope, bool network);
std::vector<uint8_t> network_interface_list(int family, uint32_t index, bool extended, bool network);
struct NetworkRouteQuery {
    std::span<const uint8_t> destination, mask;
    uint32_t scope;
    bool interface_addresses;
};
std::vector<uint8_t> network_route_list(int family, bool gateways_only, bool extended, bool network,
                                        const NetworkRouteQuery* query = nullptr);
// The sockaddr_dl of an interface; without a name when there is none.
std::vector<uint8_t> interface_link_address(uint32_t index, bool network);
std::vector<uint8_t> network_interface_details(uint32_t index, bool network);
std::optional<bool> network_is_expensive(std::span<const uint8_t> destination);
std::optional<bool> network_interface_expensive(const NetworkInterface&);
// configd IPMonitor's nwi_state (libsystem_configuration 21D61 nwi_state_copy
// reads version 0x20170601) for the interfaces that carry a default route.
std::vector<uint8_t> network_information_state();
}
