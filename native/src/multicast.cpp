// xnu-10002.81.5 bsd/netinet/ip_output.c ip_ctloutput, netinet/in_mcast.c,
// netinet6/ip6_output.c ip6_ctloutput and netinet6/in6_mcast.c.
#include "multicast.h"
#include "host_network.h"
#include "network_interfaces.h"
#include <algorithm>
#include <cstring>

namespace ipa {
namespace {
constexpr int kInvalid = 22, kFault = 14, kNoDevice = 6, kNoAddress = 49, kNotSupported = 102, kInUse = 48, kNoOption = 42;
constexpr uint32_t kUp = 1, kLoopback = 8, kMulticast = 0x8000;
using Bytes = std::vector<uint8_t>;

struct Interfaces {
    std::vector<NetworkInterface> list;
    explicit Interfaces(bool network) : list(attached_interfaces(network)) {}
    uint32_t last() const { // if_index
        uint32_t out = 0;
        for (const auto& i : list) out = std::max(out, i.index);
        return out;
    }
    const NetworkInterface* find(uint32_t index) const {
        for (const auto& i : list) if (i.index == index) return &i;
        return nullptr;
    }
    static const NetworkAddress* primary(const NetworkInterface& i, int domain) {
        for (const auto& a : i.addresses) if (a.bytes[1] == domain) return &a;
        return nullptr;
    }
    // ip_multicast_if: 0.x.x.x is an interface index, anything else one of its addresses.
    const NetworkInterface* named(const std::array<uint8_t, 4>& address, uint32_t* index = nullptr) const {
        if (!address[0]) {
            const uint32_t n = uint32_t(address[1]) << 16 | uint32_t(address[2]) << 8 | address[3];
            const auto* found = find(n);
            if (found && index) *index = n;
            return found;
        }
        for (const auto& i : list)
            for (const auto& a : i.addresses)
                if (a.bytes[1] == 2 && !std::memcmp(&a.bytes[4], address.data(), 4)) return &i;
        return nullptr;
    }
    // inp_lookup_mcast_ifp / in6p_lookup_mcast_ifp without an address: the bound
    // interface, the one of the default route (224.0.0/4 and ff00::/8 of a phone
    // are routes of en0), else the first that is no loopback and has an address.
    const NetworkInterface* usual(uint32_t bound, int domain) const {
        if (bound) return find(bound);
        const NetworkInterface* first = nullptr;
        for (const auto& i : list) {
            if ((i.flags & (kUp | kLoopback | kMulticast)) != (kUp | kMulticast) || !primary(i, domain)) continue;
            if (i.name == "en0") return &i;
            if (!first) first = &i;
        }
        return first;
    }
};

bool unspecified(const std::array<uint8_t, 4>& a) { return a == std::array<uint8_t, 4>{}; }
bool is_group(const Bytes& a) { return a.size() == 4 ? (a[0] & 0xf0) == 0xe0 : a[0] == 0xff; }

// imo_match_group: an unknown interface matches a membership on any.
MulticastOptions::Membership* match(MulticastOptions& options, uint32_t index, const Bytes& group) {
    for (auto& m : options.memberships)
        if ((!index || m.index == index) && m.group == group) return &m;
    return nullptr;
}

int join(MulticastOptions& options, const NetworkInterface* on, const Bytes& group, const Bytes& source, HostSocket* host) {
    if (!on || !(on->flags & kMulticast)) return kNoAddress;
    auto* member = match(options, on->index, group);
    if (member) {
        if (source.empty()) return member->include ? kInvalid : kInUse;
        if (!member->include) return kInvalid;
        if (member->sources.contains(source)) return kNoAddress;
    }
    if (host)
        if (const int error = host->multicast_group(source.empty() ? HostSocket::Group::Join : HostSocket::Group::JoinSource,
                                                    on->flags & kLoopback ? 0 : on->index, group, source)) return error;
    if (!member) member = &options.memberships.emplace_back(MulticastOptions::Membership{on->index, group, !source.empty(), {}});
    if (!source.empty()) member->sources.insert(source);
    return 0;
}

int leave(MulticastOptions& options, const Interfaces& interfaces, uint32_t index, const Bytes& group, const Bytes& source, HostSocket* host) {
    auto* member = match(options, index, group);
    if (!member) return kNoAddress;
    if (!source.empty() && (!member->include || !member->sources.contains(source))) return kNoAddress;
    const auto* on = interfaces.find(member->index);
    if (host && on) // Windows ends the memberships of an interface that has gone
        if (const int error = host->multicast_group(source.empty() ? HostSocket::Group::Leave : HostSocket::Group::LeaveSource,
                                                    on->flags & kLoopback ? 0 : on->index, group, source)) return error;
    if (source.empty()) options.memberships.erase(options.memberships.begin() + (member - options.memberships.data()));
    else member->sources.erase(source);
    return 0;
}

int block(MulticastOptions& options, const Interfaces& interfaces, uint32_t index, const Bytes& group, const Bytes& source, bool on, HostSocket* host) {
    auto* member = match(options, index, group);
    if (!member) return kNoAddress;
    if (member->include) return kInvalid;
    if (member->sources.contains(source) == on) return kNoAddress;
    const auto* interface = interfaces.find(member->index);
    if (host && interface)
        if (const int error = host->multicast_group(on ? HostSocket::Group::Block : HostSocket::Group::Unblock,
                                                    interface->flags & kLoopback ? 0 : interface->index, group, source)) return error;
    if (on) member->sources.insert(source);
    else member->sources.erase(source);
    return 0;
}

template <class T> Bytes value(const T& v) {
    Bytes out(sizeof v);
    std::memcpy(out.data(), &v, sizeof v);
    return out;
}
}

int interface_option(InterfaceOptions& options, SocketOption& call, HostSocket* host, bool network) {
    const bool six = call.domain == 30;
    if (call.level != 0 && call.level != 41) return kOtherOption;
    // Every option of the two levels that this kernel has.
    static const std::set<int> v4 = {1, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 19, 20, 21, 24, 25, 26, 27, 28, 65, 66, 70, 71, 72, 73, 74,
                                     80, 81, 82, 83, 84, 85, 6969, 9696};
    static const std::set<int> v6 = {4, 9, 10, 11, 12, 13, 14, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44,
                                     46, 47, 48, 49, 50, 51, 57, 59, 61, 62, 63, 74, 80, 81, 82, 83, 84, 85, 125, 6969, 9696};
    if (call.level != (six ? 41 : 0)) return kInvalid; // ip_ctloutput, ip6_ctloutput: sopt_level
    if (!(six ? v6 : v4).contains(call.name)) return kNoOption;

    // sooptcopyin(sopt, buf, len, len)
    auto in = [&](auto& to) {
        if (call.size < sizeof to) return kInvalid;
        return call.read(&to, sizeof to) ? 0 : kFault;
    };
    auto out = [&](const auto& from) { call.out = value(from); return 0; };
    int error = 0;
    auto flag = [&](bool& kept) {
        int32_t v = kept;
        if (!call.set) return out(v);
        if ((error = in(v))) return error;
        kept = v != 0;
        return 0;
    };

    const int name = call.name;
    if (!six) {
        // Datagrams reach a socket without their options ("notyet" in ip_savecontrol).
        if (name == 5) return flag(options.receive_options);
        if (name == 6) return flag(options.receive_return_options);
        if (name == 65) return flag(options.background); // IP_TRAFFIC_MGT_BACKGROUND
    }
    if (name == (six ? 14 : 19)) { // IP_PORTRANGE, IPV6_PORTRANGE
        int32_t v = options.port_range;
        if (!call.set) return out(v);
        if ((error = in(v))) return error;
        if (v < 0 || v > 2) return kInvalid;
        if (v == 2) return kNotImplemented; // IP_PORTRANGE_LOW
        options.port_range = v; // ipport_hifirstauto..ipport_hilastauto is the default range too
        return 0;
    }
    if (name == 6969) { // IP_NO_IFT_CELLULAR, IPV6_NO_IFT_CELLULAR: there is no such interface
        int32_t v = options.no_cellular;
        if (!call.set) return out(v);
        if ((error = in(v))) return error;
        if (!v && options.no_cellular) return kInvalid;
        options.no_cellular = true;
        return 0;
    }
    if (name == (six ? 125 : 25)) { // IP_BOUND_IF, IPV6_BOUND_IF
        uint32_t v = options.bound;
        if (!call.set) return out(v);
        if ((error = in(v))) return error;
        const NetworkInterface* found = nullptr; // inp_bindif
        const Interfaces interfaces(network);
        if (v && !(found = interfaces.find(v))) return kNoDevice;
        if (host && network && (error = host->bind_interface(v))) return error;
        options.bound = v;
        options.chosen = false;
        return 0;
    }

    const bool multicast = (name >= 9 && name <= 13) || (!six && (name == 14 || name == 66 || (name >= 70 && name <= 73))) || name == 74 ||
                           (name >= 80 && name <= 85);
    if (!multicast) return kOtherOption;
    if (call.type == 1) return kNotSupported; // inp_setmoptions, inp_getmoptions
    if (name == 74) return !call.set && (six ? options.v6 : options.v4).memberships.empty() ? kNoAddress : kNotImplemented; // IP_MSFILTER
    auto& kept = six ? options.v6 : options.v4;

    if (!call.set) {
        switch (name) {
        case 9: case 66: {
            if (six || name == 66) return out(kept.interface_index);
            struct { std::array<uint8_t, 4> group, address; int32_t index; } request{};
            if (!unspecified(kept.address)) request.address = kept.address;
            else if (kept.interface_index) {
                request.index = int32_t(kept.interface_index);
                const Interfaces interfaces(network);
                const auto* found = interfaces.find(kept.interface_index);
                if (const auto* address = found ? Interfaces::primary(*found, 2) : nullptr) std::memcpy(request.address.data(), &address->bytes[4], 4);
            }
            return call.size == sizeof request ? out(request) : out(request.address);
        }
        case 10: case 11: {
            const uint8_t v = name == 10 ? kept.hops : kept.loop;
            return !six && call.size == 1 ? out(v) : out(uint32_t(v));
        }
        default: return kNoOption;
        }
    }

    const Interfaces interfaces(network);
    auto select = [&](const NetworkInterface* found) {
        if (host && (error = host->multicast_interface(found ? found->index : 0))) return error;
        kept.interface_index = found ? found->index : 0;
        options.chosen = found != nullptr;
        return 0;
    };
    switch (name) {
    case 9: {
        if (six) { // in6p_set_multicast_if
            uint32_t v;
            if (call.size != sizeof v) return kInvalid;
            if ((error = in(v))) return error;
            if (v > interfaces.last()) return kInvalid;
            const auto* found = interfaces.find(v);
            return found && (found->flags & kMulticast) ? select(found) : kNoAddress;
        }
        struct { std::array<uint8_t, 4> group, address; int32_t index; } request;
        const NetworkInterface* found = nullptr;
        std::array<uint8_t, 4> address{};
        uint32_t index = 0;
        if (call.size == sizeof request) {
            if ((error = in(request))) return error;
            if (request.index < 0 || uint32_t(request.index) > interfaces.last()) return kInvalid;
            if (request.index && !(found = interfaces.find(uint32_t(request.index)))) return kNoAddress;
        } else {
            if ((error = in(address))) return error;
            if (!unspecified(address) && !(found = interfaces.named(address, &index))) return kNoAddress;
        }
        if (found && !(found->flags & kMulticast)) return kNotSupported;
        if ((error = select(found))) return error;
        kept.address = index ? address : std::array<uint8_t, 4>{};
        return 0;
    }
    case 66: { // IP_MULTICAST_IFINDEX
        uint32_t v;
        if ((error = in(v))) return error;
        if (v > interfaces.last()) return kNoDevice;
        const auto* found = v ? interfaces.find(v) : nullptr;
        if (v && (!found || !(found->flags & kMulticast))) return kNoAddress;
        if ((error = select(found))) return error;
        if (v) kept.address = {};
        return 0;
    }
    case 10: case 11: { // *_MULTICAST_TTL / HOPS, *_MULTICAST_LOOP
        int32_t v;
        if (six) {
            if (call.size != sizeof v) return kInvalid;
            if ((error = in(v))) return error;
            if (name == 10 ? v < -1 || v > 255 : uint32_t(v) > 1) return kInvalid;
            if (name == 10 && v == -1) v = 1; // ip6_defmcasthlim
        } else if (call.size == 1) {
            uint8_t byte;
            if ((error = in(byte))) return error;
            v = byte;
        } else {
            if ((error = in(v))) return error;
            if (name == 10 && uint32_t(v) > 255) return kInvalid;
        }
        const uint8_t wanted = name == 10 ? uint8_t(v) : uint8_t(v) != 0;
        if (host && (error = name == 10 ? host->multicast_hops(wanted) : host->multicast_loop(wanted != 0))) return error;
        (name == 10 ? kept.hops : kept.loop) = wanted;
        return 0;
    }
    default: break;
    }

    if (name == 14) return kNotSupported; // IP_MULTICAST_VIF: the default of inp_setmoptions
    if (six && (name == 12 || name == 13)) { // IPV6_JOIN_GROUP, IPV6_LEAVE_GROUP
        struct { std::array<uint8_t, 16> group; uint32_t index; } request;
        if ((error = in(request))) return error;
        static constexpr uint8_t mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff};
        const bool v4_group = !std::memcmp(request.group.data(), mapped, sizeof mapped);
        const Bytes group(request.group.begin() + (v4_group ? 12 : 0), request.group.end());
        const NetworkInterface* on = nullptr;
        if (request.index) {
            on = interfaces.find(request.index);
            if (!on || (v4_group && !Interfaces::primary(*on, 2))) return kNoAddress; // in6p_lookup_v4addr
        }
        if (!is_group(group)) return kInvalid;
        auto& to = v4_group ? options.v4 : options.v6;
        if (name == 13) return leave(to, interfaces, request.index, group, {}, host);
        return join(to, on ? on : interfaces.usual(options.bound, v4_group ? 2 : 30), group, {}, host);
    }
    Bytes group, source;
    const NetworkInterface* on = nullptr;
    uint32_t index = 0;
    if (name < 80) { // ip_mreq {group, interface}, ip_mreq_source {group, source, interface}
        std::array<uint8_t, 4> address{};
        if (name >= 70) {
            std::array<std::array<uint8_t, 4>, 3> request;
            if ((error = in(request))) return error;
            group.assign(request[0].begin(), request[0].end());
            source.assign(request[1].begin(), request[1].end());
            address = request[2];
        } else {
            std::array<std::array<uint8_t, 4>, 2> request;
            if ((error = in(request))) return error;
            group.assign(request[0].begin(), request[0].end());
            address = request[1];
        }
        if (!is_group(group)) return kInvalid;
        const bool joining = name == 12 || name == 70;
        if (!unspecified(address)) on = interfaces.named(address);
        else if (joining) on = interfaces.usual(options.bound, 2);
        index = on ? on->index : 0;
    } else { // group_req, group_source_req: #pragma pack(4)
        const bool sourced = name >= 82;
        std::array<uint8_t, 4 + 2 * 128> request{};
        const uint32_t size = sourced ? 260 : 132;
        if (call.size < size) return kInvalid;
        if (!call.read(request.data(), size)) return kFault;
        const uint8_t length = six ? 28 : 16, family = six ? 30 : 2, at = six ? 8 : 4;
        auto address = [&](size_t offset, Bytes& to) {
            if (request[offset + 1] != family || request[offset] != length) return false;
            to.assign(&request[offset + at], &request[offset + at] + (six ? 16 : 4));
            return true;
        };
        if (!address(4, group) || (sourced && !address(132, source))) return kInvalid;
        if (six && sourced && is_group(source)) return kInvalid;
        if (!is_group(group)) return kInvalid;
        std::memcpy(&index, request.data(), sizeof index);
        if (!index || !(on = interfaces.find(index))) return kNoAddress;
    }
    switch (name) {
    case 12: case 70: case 80: case 82: return join(kept, on, group, source, host);
    case 13: case 71: case 81: case 83: return leave(kept, interfaces, index, group, source, host);
    default: return block(kept, interfaces, index, group, source, name == 72 || name == 84, host);
    }
}

void choose_multicast_interface(InterfaceOptions& options, int domain, const std::vector<uint8_t>& peer, HostSocket& host, bool network) {
    if (options.chosen || !network || peer.size() < (domain == 30 ? 24u : 8u)) return;
    const bool v4 = peer[1] == 2 || (peer[18] == 0xff && peer[19] == 0xff && !peer[8]);
    if (!(peer[1] == 2 ? (peer[4] & 0xf0) == 0xe0 : v4 ? (peer[20] & 0xf0) == 0xe0 : peer[8] == 0xff)) return;
    options.chosen = true;
    const Interfaces interfaces(network);
    if (const auto* on = interfaces.usual(options.bound, v4 ? 2 : 30)) host.multicast_interface(on->index);
}
}
