#include "necp_client.h"
#include "network_interfaces.h"
#include <algorithm>
#include <cstring>

namespace ipa {
namespace {
template<class T> void tlv(std::vector<uint8_t>& out, uint8_t type, const T& value) {
    out.push_back(type);
    uint32_t size = sizeof value;
    const auto* p = reinterpret_cast<const uint8_t*>(&size); out.insert(out.end(), p, p + 4);
    p = reinterpret_cast<const uint8_t*>(&value); out.insert(out.end(), p, p + size);
}
std::vector<uint8_t> any(int family) {
    std::vector<uint8_t> address(family == 2 ? 16 : 28);
    address[0] = uint8_t(address.size()); address[1] = uint8_t(family); return address;
}
// if.c ifa_ifwithaddr_scoped_locked: a link-local address belongs to the interface in its scope ID, which route.c sa_copy
// takes from the second word of the address first.
bool has_address(const NetworkInterface& iface, const std::vector<uint8_t>& wanted) {
    const bool v4 = wanted[1] == 2;
    auto address = wanted;
    uint32_t scope = 0;
    const bool link = !v4 && address[8] == 0xfe && (address[9] & 0xc0) == 0x80;
    if (link) {
        std::memcpy(&scope, &address[24], 4);
        if (const uint32_t embedded = address[10] << 8 | address[11]) scope = embedded;
        address[10] = address[11] = 0;
    }
    return (!link || scope == iface.index) && std::any_of(iface.addresses.begin(), iface.addresses.end(), [&](const auto& a) {
        return a.bytes[1] == address[1] && std::equal(address.begin() + (v4 ? 4 : 8), address.begin() + (v4 ? 8 : 24), a.bytes.begin() + (v4 ? 4 : 8));
    });
}
}

std::vector<uint8_t> necp_local_address(const std::vector<uint8_t>& parameters) {
    // xnu-10002.81.5 necp_client.c necp_client_parse_parameters: LOCAL_ADDRESS (after its prefix byte) and LOCAL_ENDPOINT,
    // the last valid one of them; the wildcard is no restriction.
    std::vector<uint8_t> local;
    for (size_t at = 0; parameters.size() - at >= 5;) {
        const uint8_t type = parameters[at];
        uint32_t size;
        std::memcpy(&size, parameters.data() + at + 1, 4);
        at += 5;
        if (size > parameters.size() - at) break;
        if ((type == 12 && size >= 29) || (type == 200 && size >= 28)) {
            const auto* address = parameters.data() + at + (type == 12);
            if ((address[0] == 16 && address[1] == 2) || (address[0] == 28 && address[1] == 30))
                local.assign(address, address + address[0]);
        }
        at += size;
    }
    if (local.empty()) return local;
    const bool v4 = local[1] == 2;
    if (std::all_of(local.begin() + (v4 ? 4 : 8), local.begin() + (v4 ? 8 : 24), [](uint8_t b) { return !b; })) local.clear();
    return local;
}

uint32_t necp_bound_interface(const std::vector<uint8_t>& parameters, bool network) {
    // xnu-10002.81.5 necp_client.c necp_client_parse_parameters and necp.c necp_application_find_policy_match_internal:
    // at most IFXNAMSIZ bytes, the last of them read as the end of the name. A name that no interface has is ignored.
    uint32_t index = 0;
    std::optional<std::vector<NetworkInterface>> interfaces;
    for (size_t at = 0; parameters.size() - at >= 5;) {
        const uint8_t type = parameters[at];
        uint32_t size;
        std::memcpy(&size, parameters.data() + at + 1, 4);
        at += 5;
        if (size > parameters.size() - at) break;
        if (type == 9 && size && size <= 16) {
            const auto* text = reinterpret_cast<const char*>(parameters.data() + at);
            const std::string name(text, std::find(text, text + size - 1, '\0'));
            if (!interfaces) interfaces = attached_interfaces(network);
            for (const auto& each : *interfaces) if (each.name == name) index = each.index;
        }
        at += size;
    }
    return index;
}

std::vector<uint8_t> necp_online_result(const NecpDescriptor::Id& id, const std::vector<uint8_t>& parameters,
                                       bool network, std::string& unsupported) {
    // xnu-10002.81.5 necp.c necp_application_find_policy_match_internal and
    // necp_client.c necp_update_client_result. The bridge has no NECP rules or
    // netagents; routability is determined by the actual Windows route table,
    // or by lo0 alone without a network.
    std::vector<uint8_t> remote;
    std::vector<uint8_t> prohibited_types;
    std::vector<std::string> prohibited_names;
    uint8_t required_type = 0;
    uint32_t request_flags = 0;
    for (size_t at = 0; parameters.size() - at >= 5;) {
        uint8_t type = parameters[at]; uint32_t size;
        std::memcpy(&size, parameters.data()+at+1, 4); at += 5;
        if (size > parameters.size() - at) break;
        const uint8_t* data = parameters.data() + at; at += size;
        if (!size) continue;
        if (type == 101) prohibited_types.push_back(*data);
        if (type == 111 && !required_type) required_type = *data;
        if (type == 100) {
            const auto end = std::find(data, data + size, uint8_t(0));
            prohibited_names.emplace_back(reinterpret_cast<const char*>(data), size_t(end-data));
        }
        if (type == 250 && size >= 4) std::memcpy(&request_flags, data, 4);
        if ((type == 13 || type == 201) && size >= (type == 13 ? 29u : 28u)) {
            const auto* address = data + (type == 13);
            if ((address[0] == 16 && address[1] == 2) || (address[0] == 28 && address[1] == 30))
                remote.assign(address, address + address[0]);
        }
    }
    auto interfaces = attached_interfaces(network);
    // xnu-10002.81.5 necp_client.c::necp_update_client_result: the routed
    // interface comes first, then matching members of ifnet_ordered_head.
    // GetAdaptersAddresses enumerates in route preference order on Windows 10+.
    const bool multipath = (request_flags & 1) != 0;
    if (multipath && (request_flags & (0x4 | 0x1000))) {
        unsupported = "NECP multipath per-interface cost restrictions";
        return {};
    }
    std::vector<const NetworkInterface*> alternatives;
    std::optional<NetworkRoute> selected;
    const NetworkInterface* chosen = nullptr;
    const NetworkInterface* bound = nullptr;
    if (const auto index = necp_bound_interface(parameters, network))
        for (const auto& iface : interfaces) if (iface.index == index) bound = &iface;
    // xnu-10002.81.5 necp_client.c:5630..5659, 4743. ONLY_PRIMARY_REQUIRES_TYPE
    // (necp.h, 0x100) relaxes just REQUIRE_IF_TYPE for secondary options.
    // A secondary still has to pass both prohibition lists.
    const auto allowed = [&](const NetworkInterface& iface, bool secondary = false) {
        return (!required_type || required_type == iface.functional_type || (secondary && (request_flags & 0x100))) &&
            std::find(prohibited_names.begin(), prohibited_names.end(), iface.name) == prohibited_names.end() &&
            std::find(prohibited_types.begin(), prohibited_types.end(), iface.functional_type) == prohibited_types.end();
    };
    // A local address scopes the path to the interface that has it (necp_find_matching_interface_index); without one
    // there is no path at all (necp_calculate_client_result). A named interface comes first, its route is then refused
    // unless it leads to an interface with the address or to lo0 (necp.c, "Validate local address on routed interface").
    const auto local = necp_local_address(parameters);
    bool nowhere = false;
    if (!local.empty() && !bound) {
        for (const auto& iface : interfaces)
            if (allowed(iface) && has_address(iface, local) && (!bound || iface.adapter_order < bound->adapter_order)) bound = &iface;
        nowhere = !bound;
    }
    // necp_is_loopback passes a path that is bound to lo0, or from its address, before any route is looked up.
    const NetworkInterface* loopback = bound && (bound->flags & 8) ? bound : nullptr;
    if (!nowhere && !local.empty() && loopback_destination(local))
        for (const auto& iface : interfaces) if (!loopback && (iface.flags & 8) && has_address(iface, local)) loopback = &iface;
    const bool bypass = loopback != nullptr;
    if (bypass) {
        selected.emplace();
        selected->index = loopback->index;
        selected->local = selected->direct = true;
        chosen = loopback;
    }
    for (const auto& iface : interfaces) {
        if (bypass || nowhere || !(iface.flags & 1) || (bound && bound != &iface)) continue;
        if (!local.empty() && !(iface.flags & 8) && !has_address(iface, local)) continue;
        if (multipath && !(iface.flags & 8) && !iface.addresses.empty() && allowed(iface, true))
            alternatives.push_back(&iface);
        if (!allowed(iface)) continue;
        for (int family : {2, 30}) {
            if (!remote.empty() && remote[1] != family) continue;
            // Offline no remote means no path: any() would name the loopback destination.
            if (!network && remote.empty()) continue;
            auto route = attached_route(remote.empty() ? any(family) : remote, iface.index, network);
            // Longest matching prefix wins before route/interface metric.
            if (route && (!selected || route->prefix_length > selected->prefix_length ||
                (route->prefix_length == selected->prefix_length && route->metric < selected->metric))) {
                selected = route; chosen = &iface;
            }
        }
    }
    uint32_t flags = 0, reason = 0;
    if (selected && !bypass && (request_flags & 4)) {
        auto expensive = network ? network_is_expensive(remote) : std::optional<bool>(false);
        if (!expensive) { unsupported = "NECP network cost unavailable"; return {}; }
        if (*expensive) { selected.reset(); chosen = nullptr; reason = 1; }
    }
    std::optional<NetworkRoute> v4, v6;
    if (selected) {
        flags |= 0x20; // SATISFIED only for a real matching route
        if (selected->local) flags |= 1;
        if (selected->direct) flags |= 2;
        if (network && !bypass) v4 = network_route(any(2), selected->index), v6 = network_route(any(30), selected->index);
        if (v4) flags |= 4;
        if (v6) flags |= 8;
    }
    std::vector<uint8_t> result;
    tlv(result, 7, flags);
    if (reason) tlv(result, 18, reason);
    tlv(result, 1, id);
    if (bound && selected && selected->index == bound->index) { // SOCKET_SCOPED: the client asked for the interface that the route has
        tlv(result, 2, uint32_t(12));
        tlv(result, 3, selected->index);
    } else tlv(result, 2, uint32_t(0)); // no installed NECP routing rules
    if (selected) {
        tlv(result, 5, selected->index);
        if (!bypass) tlv(result, 10, chosen->mtu);
        for (const auto* route : {&v4, &v6}) if (*route) {
            const auto& bytes = (*route)->gateway;
            const auto offset = bytes[1] == 2 ? 4 : 8, end = bytes[1] == 2 ? 8 : 24;
            if (std::any_of(bytes.begin()+offset, bytes.begin()+end, [](uint8_t b) { return b != 0; })) {
                std::array<uint8_t, 28> endpoint{};
                std::copy(bytes.begin(), bytes.end(), endpoint.begin()); tlv(result, 212, endpoint);
            }
        }
        tlv(result, 8, std::array<uint32_t, 2>{chosen->generation, chosen->index});
    } else if (bound) tlv(result, 8, std::array<uint32_t, 2>{bound->generation, bound->index}); // its agents still count
    if (multipath) {
        // necp.h::necp_client_interface_option (no registered nexus agents).
        struct Option {
            uint32_t index, generation;
            std::array<uint8_t, 16> nexus;
        };
        static_assert(sizeof(Option) == 24);
        auto append_option = [&](const NetworkInterface& iface) {
            tlv(result, 9, Option{iface.index, iface.generation, {}});
        };
        size_t count = 0;
        if (chosen) {
            append_option(*chosen);
            ++count;
        }
        std::sort(alternatives.begin(), alternatives.end(), [](const auto* a, const auto* b) {
            return a->adapter_order < b->adapter_order;
        });
        for (const auto* iface : alternatives) {
            if (count == 32) break; // necp_client.c NECP_CLIENT_MAX_INTERFACE_OPTIONS
            if (iface == chosen) continue;
            append_option(*iface);
            ++count;
        }
    }
    return result;
}
}
