#include "interface_ioctl.h"
#include "network_interfaces.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <optional>
#include <string>

namespace ipa {
namespace {
constexpr int kNoDevice = 6, kInvalid = 22, kPermission = 1, kNoAddress = 49, kNotSupported = 102;
constexpr size_t kName = 16; // IFNAMSIZ; the sockaddr follows in struct ifreq and in6_ifreq
constexpr size_t kRequest = 32, kRequest6 = 0x120; // sizeof(struct ifreq), sizeof(struct in6_ifreq)

const NetworkInterface* find(const std::vector<NetworkInterface>& all, std::string name) {
    // net/if.c ifunit_extract: a name and a decimal unit, without leading zeros of meaning.
    const size_t start = name.find_last_not_of("0123456789") + 1;
    if (!start || start == name.size() || name.size() - start > 7) return nullptr;
    name = name.substr(0, start) + std::to_string(std::stoul(name.substr(start)));
    for (const auto& one : all) if (one.name == name) return &one;
    return nullptr;
}
// in.c in_control: the address named in the request, else the first of the interface.
const NetworkAddress* ipv4(const NetworkInterface& interface, const uint8_t* wanted) {
    const NetworkAddress* first = nullptr;
    for (const auto& a : interface.addresses) {
        if (a.bytes[1] != 2) continue;
        if (!std::memcmp(a.bytes.data() + 4, wanted + 4, 4)) return &a;
        if (!first) first = &a;
    }
    return first;
}
// net/if.c SIOCGIFEFLAGS is ifp->if_eflags (net/if_private.h). net/if_loop.c gives lo0 IFEF_SENDLIST and
// IFEF_ECN_DISABLE. A driver with a start callback, as all but the old kind are, has IFEF_TXSTART (net/kpi_interface.c
// ifnet_allocate_extended), and IPv6 autoconfiguration sets IFEF_ACCEPT_RTADV (netinet6/in6.c in6_autoconf). No adapter here
// is a clone, a bond, AWDL, or restricted. AVConference asks for the AWDL bit (ICE _IsAWDLInterface 0x1f85aae40).
uint32_t extended_flags(const NetworkInterface& interface) {
    if (interface.flags & 8) return 0x12000000; // IFF_LOOPBACK
    const bool six = std::any_of(interface.addresses.begin(), interface.addresses.end(), [](const auto& a) { return a.bytes[1] == 30; });
    return six ? 0xc0 : 0x80;
}
int ipv4_ioctl(uint32_t number, const NetworkInterface& interface, std::span<uint8_t> data) {
    uint8_t* const out = data.data() + kName;
    const auto* address = ipv4(interface, out);
    if (number == 34 && !(interface.flags & 0x10)) return kInvalid; // inctl_ifdstaddr, IFF_POINTOPOINT
    if (!address) return kNoAddress;
    if (number == 35 && !(interface.flags & 2)) return kInvalid;    // inctl_ifbrdaddr, IFF_BROADCAST
    std::array<uint8_t, 16> value{16, 2};
    if (number == 37) {
        const auto mask = network_mask(*address);
        std::copy(mask.begin(), mask.end(), value.begin());
    } else {
        std::copy_n(address->bytes.begin(), 16, value.begin());
        if (number == 35) {
            const auto mask = network_mask(*address);
            for (size_t i = 4; i < 8; ++i) value[i] |= uint8_t(~mask[i]);
        }
    }
    std::copy(value.begin(), value.end(), out);
    return 0;
}
int ipv6_ioctl(uint32_t number, const NetworkInterface& interface, std::span<uint8_t> data) {
    uint8_t* const at = data.data() + kName;
    if (at[1] != 30) return kNoAddress; // no address is looked up for another family
    uint32_t scope;
    std::memcpy(&scope, at + 24, 4);
    std::array<uint8_t, 16> wanted;
    std::copy_n(at + 8, 16, wanted.begin());
    if (wanted[0] == 0xfe && (wanted[1] & 0xc0) == 0x80) { // the embedded form is accepted as well
        const uint32_t embedded = uint32_t(wanted[2]) << 8 | wanted[3];
        if ((embedded && embedded != interface.index) || (scope && scope != interface.index)) return kInvalid;
        wanted[2] = wanted[3] = 0;
    }
    const NetworkAddress* address = nullptr;
    for (const auto& a : interface.addresses)
        if (a.bytes[1] == 30 && std::equal(wanted.begin(), wanted.end(), a.bytes.begin() + 8)) { address = &a; break; }
    if (!address) return kNoAddress;
    if (number == 73) { std::memcpy(at, &address->flags, 4); return 0; }
    if (number == 37) {
        const auto mask = network_mask(*address);
        std::copy(mask.begin(), mask.end(), at);
        return 0;
    }
    if (number == 34) return interface.flags & 0x10 ? -1 : kInvalid; // the peer of a tunnel is not known
    std::copy(address->bytes.begin(), address->bytes.end(), at);
    return 0;
}
}

int interface_ioctl(uint32_t command, int domain, std::span<uint8_t> data, bool network) {
    const uint32_t number = command & 0xff, direction = command >> 30;
    const size_t size = command >> 16 & 0x1fff;
    if ((command >> 8 & 0xff) != 'i' || size != data.size() || size < kRequest) return -1;
    const bool four = size == kRequest && (number == 33 || number == 34 || number == 35 || number == 37);
    const bool six = size == kRequest6 && (number == 33 || number == 34 || number == 37 || number == 73);
    const bool plain = size == kRequest && (number == 23 || number == 53 || number == 142);
    if (direction != 3 || (!four && !six && !plain)) return -1;
    std::string name(reinterpret_cast<const char*>(data.data()), kName);
    name.resize(std::min(name.find('\0'), kName - 1));
    const auto all = attached_interfaces(network);
    const auto* interface = find(all, name);
    if (!interface) return kNoDevice;
    if (plain) { // if_metric and if_physical: no driver of this device sets them
        const uint32_t value = number == 142 ? extended_flags(*interface) : 0;
        std::memcpy(data.data() + kName, &value, 4);
        return 0;
    }
    if (four) return domain == 2 ? ipv4_ioctl(number, *interface, data) : domain == 30 ? kInvalid : kNotSupported;
    return domain == 30 ? ipv6_ioctl(number, *interface, data) : kNotSupported;
}

int other_socket_ioctl(uint32_t command, int domain) {
    const char group = char(command >> 8);
    if (group == 'i' || (group == 's' && (command & 0xff) >= 150)) return -1; // interfaces, associations
    if (group == 'r') return kNoDevice; // rtioctl
    return domain == 2 || domain == 30 ? kNoDevice : kNotSupported;
}
}
