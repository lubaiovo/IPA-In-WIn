#include "network_interfaces.h"
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <netlistmgr.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>

namespace ipa {
namespace {
constexpr uint32_t kLoopbackMtu = 16384; // xnu bsd/net/if_loop.c LOMTU
template<class T> void put(std::vector<uint8_t>& data, size_t at, T value) {
    std::memcpy(data.data() + at, &value, sizeof value);
}
std::vector<uint8_t> address(const SOCKADDR* input) {
    const size_t size = input->sa_family == AF_INET ? 16 : input->sa_family == AF_INET6 ? 28 : 0;
    if (!size) return {};
    std::vector<uint8_t> result(size);
    std::memcpy(result.data(), input, size);
    result[0] = uint8_t(size); result[1] = size == 16 ? 2 : 30;
    return result;
}
uint32_t generation(uint32_t index, uint64_t identity) {
    // These are virtual ifnet objects. Allocate a generation on attachment,
    // retain it for the same Windows LUID, replace it when the index is reused.
    static std::mutex mutex;
    static uint32_t next = 0;
    static std::map<uint32_t, std::pair<uint64_t, uint32_t>> attached;
    std::lock_guard lock(mutex);
    auto& item = attached[index];
    if (!item.second || item.first != identity) item = {identity, ++next};
    return item.second;
}
// The iPhone's own network interface is always en0, and apps look for that name
// to show the address of a "Wi-Fi transfer" page. Here it is the physical
// adapter that leads out of this computer; it keeps the name while it is up.
struct Adapter { size_t item; uint64_t luid; int rank; };
size_t main_adapter(const std::vector<Adapter>& adapters) {
    static std::mutex mutex;
    static uint64_t chosen = 0;
    std::lock_guard lock(mutex);
    const Adapter* best = nullptr;
    for (const auto& a : adapters) {
        if (a.luid == chosen && a.rank > 1) return a.item;
        if (!best || a.rank > best->rank) best = &a; // equal ranks: the order of Windows
    }
    chosen = best ? best->luid : 0;
    return best ? best->item : SIZE_MAX;
}
std::vector<uint8_t> default_address(int family) {
    std::vector<uint8_t> result(family == 2 ? 16 : 28);
    result[0] = uint8_t(result.size()); result[1] = uint8_t(family);
    return result;
}
// netinet6/in6_var.h IN6_IFF_*, from what Windows knows about the origin of the address.
constexpr uint32_t kNoDad = 0x20;
uint32_t address_flags(const IP_ADAPTER_UNICAST_ADDRESS& a, bool loopback) {
    if (a.Address.lpSockaddr->sa_family != AF_INET6) return 0;
    uint32_t flags = a.DadState == IpDadStateTentative ? 2 : a.DadState == IpDadStateDeprecated ? 0x10 : 0;
    if (loopback) return flags | kNoDad; // in6_ifattach_loopback
    if (a.PrefixOrigin == IpPrefixOriginDhcp) flags |= 0x100; // IN6_IFF_DYNAMIC
    if (a.PrefixOrigin == IpPrefixOriginRouterAdvertisement) flags |= a.SuffixOrigin == IpSuffixOriginRandom ? 0xc0 : 0x440;
    if (a.PrefixOrigin == IpPrefixOriginWellKnown) flags |= 0x400; // the link-local address: IN6_IFF_SECURED
    return flags;
}
std::vector<uint8_t> netmask(const NetworkAddress& addr) {
    auto mask = default_address(addr.bytes[1]);
    const size_t offset = mask[1] == 2 ? 4 : 8;
    const size_t size = mask[1] == 2 ? 4 : 16;
    for (size_t i = 0; i < size; ++i) {
        const int bits = std::clamp(int(addr.prefix) - int(i * 8), 0, 8);
        mask[offset + i] = uint8_t(0xff << (8 - bits));
    }
    return mask;
}
void append_address(std::vector<uint8_t>& out, const std::vector<uint8_t>& data) {
    out.insert(out.end(), data.begin(), data.end());
    out.resize((out.size() + 3) & ~size_t(3)); // rtsock.c ROUNDUP32, including on LP64
}
}

static std::vector<NetworkInterface> read_adapters() {
    ULONG size = 16384;
    std::vector<uint8_t> storage(size);
    ULONG error;
    for (;;) {
        error = GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_INCLUDE_PREFIX | GAA_FLAG_INCLUDE_GATEWAYS,
            nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(storage.data()), &size);
        if (error != ERROR_BUFFER_OVERFLOW) break;
        storage.resize(size);
    }
    if (error == ERROR_NO_DATA) return {};
    if (error) throw std::runtime_error("GetAdaptersAddresses " + std::to_string(error));
    std::vector<NetworkInterface> result;
    std::vector<Adapter> physical;
    bool lo0 = false;
    for (auto* adapter = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(storage.data()); adapter; adapter = adapter->Next) {
        NetworkInterface item;
        item.adapter_order = result.size();
        item.index = adapter->IfIndex ? adapter->IfIndex : adapter->Ipv6IfIndex;
        if (!item.index) continue;
        if (item.index > UINT16_MAX) throw std::runtime_error("interface index exceeds Darwin routing message ABI");
        item.generation = generation(item.index, adapter->Luid.Value);
        const bool loopback = adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK;
        const bool ethernet = adapter->IfType == IF_TYPE_ETHERNET_CSMACD;
        const bool wifi = adapter->IfType == IF_TYPE_IEEE80211;
        const bool ppp = adapter->IfType == IF_TYPE_PPP || adapter->IfType == IF_TYPE_TUNNEL;
        // xnu bsd/net/if.h IFRTYPE_FUNCTIONAL_*, if_types.h IFT_*.
        item.functional_type = loopback ? 1 : ethernet ? 2 : wifi ? 3 : 0;
        item.type = uint8_t(adapter->IfType <= UINT8_MAX ? adapter->IfType : 1);
        // if_loop.c loopattach: the one loopback ifnet is unit 0 with LOMTU.
        const bool first = loopback && !lo0;
        lo0 = lo0 || loopback;
        item.name = first ? "lo0" : (loopback ? "lo" : ppp ? "utun" : "en") + std::to_string(item.index);
        item.mtu = loopback ? kLoopbackMtu : adapter->Mtu;
        item.flags = (adapter->OperStatus == IfOperStatusUp ? 0x41 : 0) |
                     (loopback ? 8 : ppp ? 0x10 : 2) | (adapter->NoMulticast ? 0 : 0x8000);
        item.has_dns = adapter->FirstDnsServerAddress != nullptr;
        item.hardware.assign(adapter->PhysicalAddress, adapter->PhysicalAddress + adapter->PhysicalAddressLength);
        item.speed = adapter->TransmitLinkSpeed;
        for (auto* a = adapter->FirstUnicastAddress; a; a = a->Next) {
            auto bytes = address(a->Address.lpSockaddr);
            if (!bytes.empty() && a->DadState != IpDadStateInvalid && a->DadState != IpDadStateDuplicate)
                item.addresses.push_back({std::move(bytes), a->OnLinkPrefixLength, address_flags(*a, loopback)});
        }
        item.luid = adapter->Luid.Value;
        if (adapter->PhysicalAddressLength && (ethernet || wifi)) {
            const bool up = adapter->OperStatus == IfOperStatusUp;
            const bool v4 = std::any_of(item.addresses.begin(), item.addresses.end(),
                                        [](const auto& a) { return a.bytes[1] == 2 && !(a.bytes[4] == 169 && a.bytes[5] == 254); });
            physical.push_back({result.size(), adapter->Luid.Value,
                                up && adapter->FirstGatewayAddress ? 4 : up && v4 ? 3 : up ? 2 : wifi ? 1 : 0});
        }
        result.push_back(std::move(item));
    }
    if (const size_t main = main_adapter(physical); main < result.size()) result[main].name = "en0";
    std::sort(result.begin(), result.end(), [](const auto& a, const auto& b) { return a.index < b.index; });
    return result;
}

namespace {
// GetAdaptersAddresses asks other Windows processes and takes 2 to 7 ms, and an App asks some ten times a second:
// for every connection, every getifaddrs. The adapters stay as they are until Windows reports a change. It reports
// none for new name servers, so they are read again after two seconds in any case. The counters are always new.
struct Known {
    std::mutex mutex;
    std::atomic<uint64_t> changes{1};
    uint64_t read_at = 0;
    std::chrono::steady_clock::time_point time;
    std::vector<NetworkInterface> list;
    std::atomic<std::shared_ptr<const NetworkAddresses>> addresses;
    std::atomic<bool> renewing{false};
    std::atomic<uint64_t> failed_at{0};
    void retry_on_read() {
        // Concurrent failures must not lower the generation a reader needs.
        const auto generation = changes.load();
        auto last = failed_at.load();
        while (last < generation && !failed_at.compare_exchange_weak(last, generation)) {}
    }
    std::atomic<int64_t> polled{0}; // steady_clock, only without the reports
    bool watched = false;
    Known() {
        HANDLE interfaces{}, addresses_{}, routes{};
        watched = !NotifyIpInterfaceChange(AF_UNSPEC, [](void* p, MIB_IPINTERFACE_ROW*, MIB_NOTIFICATION_TYPE) { static_cast<Known*>(p)->change(); }, this, FALSE, &interfaces) &&
            !NotifyUnicastIpAddressChange(AF_UNSPEC, [](void* p, MIB_UNICASTIPADDRESS_ROW*, MIB_NOTIFICATION_TYPE) { static_cast<Known*>(p)->change(); }, this, FALSE, &addresses_) &&
            !NotifyRouteChange2(AF_UNSPEC, [](void* p, MIB_IPFORWARD_ROW2*, MIB_NOTIFICATION_TYPE) { static_cast<Known*>(p)->change(); }, this, FALSE, &routes);
    }
    void change() {
        ++changes;
        if (renewing.exchange(true)) return;
        const auto renew = [](PTP_CALLBACK_INSTANCE, void* p) {
            auto& known = *static_cast<Known*>(p);
            known.renewing = false; // before reading: a change meanwhile asks for another table
            try {
                std::lock_guard lock(known.mutex);
                if (known.read_at != known.changes) known.read();
            } catch (const std::exception&) { known.retry_on_read(); }
        };
        if (!TrySubmitThreadpoolCallback(renew, this, nullptr)) {
            renewing = false; // include changes coalesced while submission was pending
            retry_on_read();
        }
    }
    void read() { // under the mutex
        const uint64_t before = changes; // a change meanwhile makes this reading old
        auto next = read_adapters();
        auto table = std::make_shared<NetworkAddresses>();
        table->changes = before;
        for (const auto& item : next)
            for (const auto& a : item.addresses) table->list.push_back({a.bytes, item.index});
        // The worker catches allocation failures. Commit the generation
        // only with a complete snapshot, so a foreground read can retry.
        list = std::move(next);
        addresses.store(std::move(table));
        time = std::chrono::steady_clock::now();
        read_at = before;
    }
    void poll() { // Windows refused the reports: count a change every two seconds
        if (watched) return;
        const int64_t now = std::chrono::steady_clock::now().time_since_epoch() / std::chrono::seconds(1);
        int64_t last = polled;
        if (now - last >= 2 && polled.compare_exchange_strong(last, now)) change();
    }
};
Known& known_adapters() {
    static Known& known = *new Known; // never destroyed: a notification can arrive while the program ends
    return known;
}
}

std::shared_ptr<const NetworkAddresses> network_addresses(bool current) {
    auto& known = known_adapters();
    known.poll();
    auto table = known.addresses.load();
    if (table && (current ? table->changes == known.changes : table->changes >= known.failed_at)) return table;
    std::lock_guard lock(known.mutex);
    if (known.read_at != known.changes) known.read();
    return known.addresses.load();
}

uint64_t network_changes() {
    auto& known = known_adapters();
    known.poll();
    return known.changes;
}

std::vector<NetworkInterface> network_interfaces() {
    auto& known = known_adapters();
    std::vector<NetworkInterface> result;
    {
        std::lock_guard lock(known.mutex);
        if (!known.watched || known.read_at != known.changes || std::chrono::steady_clock::now() - known.time > std::chrono::seconds(2)) known.read();
        result = known.list;
    }
    for (auto& item : result) {
        MIB_IF_ROW2 stats{}; stats.InterfaceLuid.Value = item.luid;
        if (GetIfEntry2(&stats)) continue;
        item.counters = {stats.InUcastPkts + stats.InNUcastPkts, stats.InErrors,
            stats.OutUcastPkts + stats.OutNUcastPkts, stats.OutErrors, 0,
            stats.InOctets, stats.OutOctets, stats.InNUcastPkts, stats.OutNUcastPkts,
            stats.InDiscards, stats.InUnknownProtos};
    }
    return result;
}

std::vector<uint8_t> network_mask(const NetworkAddress& address) { return netmask(address); }

std::vector<NetworkInterface> attached_interfaces(bool network) {
    if (network) return network_interfaces();
    // xnu-10002.81.5 bsd_init.c calls loopattach on every boot, so a device
    // without a network still has lo0: if_loop.c (IFT_LOOP, LOMTU, LOOPBACK |
    // MULTICAST, then UP | RUNNING with its first address), in6_ifattach.c
    // in6_ifattach_loopback (::1/128) and in6_ifattach_aliasreq (fe80::1/64).
    // Apps read the first entry of getifaddrs without a check for that reason.
    NetworkInterface lo;
    lo.index = lo.generation = lo.functional_type = 1; // the first ifnet; IFRTYPE_FUNCTIONAL_LOOPBACK
    lo.type = 24;
    lo.name = "lo0";
    lo.mtu = kLoopbackMtu;
    lo.flags = 0x8049;
    auto v4 = default_address(2), v6 = default_address(30), link = v6;
    v4[4] = 127; v4[7] = 1;
    v6[23] = link[23] = 1;
    link[8] = 0xfe; link[9] = 0x80; put<uint32_t>(link, 24, lo.index);
    lo.addresses = {{std::move(v4), 8}, {std::move(v6), 128, kNoDad}, {std::move(link), 64}};
    return {std::move(lo)};
}

std::string network_resolver_config() {
    // Apple's libresolv res_init.c falls back to /etc/resolv.conf when
    // dns_configuration_copy has no daemon configuration. Project actual
    // Windows adapter DNS servers, in GetAdaptersAddresses metric order.
    ULONG size = 16384, error;
    std::vector<uint8_t> storage(size);
    for (;;) {
        error = GetAdaptersAddresses(AF_UNSPEC, 0, nullptr,
            reinterpret_cast<IP_ADAPTER_ADDRESSES*>(storage.data()), &size);
        if (error != ERROR_BUFFER_OVERFLOW) break;
        storage.resize(size);
    }
    if (error == ERROR_NO_DATA) return {};
    if (error) throw std::runtime_error("GetAdaptersAddresses DNS " + std::to_string(error));
    std::vector<std::string> seen;
    std::string result;
    for (auto* a = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(storage.data()); a; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp) continue;
        for (auto* server = a->FirstDnsServerAddress; server; server = server->Next) {
            const auto* sa = server->Address.lpSockaddr;
            char text[INET6_ADDRSTRLEN]{};
            const void* bytes = sa->sa_family == AF_INET ?
                static_cast<const void*>(&reinterpret_cast<const sockaddr_in*>(sa)->sin_addr) :
                sa->sa_family == AF_INET6 ? static_cast<const void*>(&reinterpret_cast<const sockaddr_in6*>(sa)->sin6_addr) : nullptr;
            if (!bytes || !InetNtopA(sa->sa_family, const_cast<void*>(bytes), text, sizeof text)) continue;
            std::string name(text);
            if (sa->sa_family == AF_INET6) {
                const auto scope = reinterpret_cast<const sockaddr_in6*>(sa)->sin6_scope_id;
                if (scope) name += "%" + std::to_string(scope);
            }
            if (std::find(seen.begin(), seen.end(), name) != seen.end()) continue;
            seen.push_back(name);
            result += "nameserver " + name + "\n";
        }
    }
    return result;
}

uint32_t network_resolver_interface(const std::string& name) {
    // configd IPMonitor makes the servers of the primary service the default resolver; those of the other services
    // are asked for their own domains only (dns_configuration.c, supplemental match domains).
    ULONG size = 16384, error;
    std::vector<uint8_t> storage(size);
    for (;;) {
        error = GetAdaptersAddresses(AF_UNSPEC, 0, nullptr,
            reinterpret_cast<IP_ADAPTER_ADDRESSES*>(storage.data()), &size);
        if (error != ERROR_BUFFER_OVERFLOW) break;
        storage.resize(size);
    }
    if (error) return 0;
    uint32_t primary = 0;
    for (uint8_t family : {uint8_t(2), uint8_t(30)}) {
        std::vector<uint8_t> any(family == 2 ? 16 : 28);
        any[0] = uint8_t(any.size()); any[1] = family;
        if (const auto route = network_route(any)) { primary = route->index; break; }
    }
    std::string asked = name;
    if (!asked.empty() && asked.back() == '.') asked.pop_back();
    uint32_t result = 0;
    size_t matched = 0;
    for (auto* a = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(storage.data()); a; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp || !a->FirstDnsServerAddress) continue;
        const uint32_t index = a->IfIndex ? a->IfIndex : a->Ipv6IfIndex;
        if (!matched && index == primary) result = index;
        std::string domain;
        for (const wchar_t* ch = a->DnsSuffix; ch && *ch; ++ch) domain += *ch < 128 ? char(*ch) : '?';
        if (domain.size() <= matched || asked.size() <= domain.size() || asked[asked.size() - domain.size() - 1] != '.' ||
            _stricmp(asked.c_str() + asked.size() - domain.size(), domain.c_str())) continue;
        matched = domain.size();
        result = index;
    }
    return result;
}

std::optional<NetworkRoute> network_route(std::span<const uint8_t> destination, uint32_t scope) {
    if (destination.size() < 2 || (destination[1] != 2 && destination[1] != 30)) return {};
    const size_t size = destination[1] == 2 ? 16 : 28;
    if (destination.size() < size) return {};
    SOCKADDR_INET target{}, source{};
    std::memcpy(&target, destination.data(), size);
    target.si_family = destination[1] == 2 ? AF_INET : AF_INET6;
    // Loopback destinations belong to the loopback interface. Windows returns
    // ERROR_INVALID_PARAMETER (not ERROR_NOT_FOUND) when scoped to Ethernet or
    // a tunnel; do not turn this valid no-route case into a host exception.
    const bool loopback = target.si_family == AF_INET ? destination[4] == 127 :
        IN6_IS_ADDR_LOOPBACK(&target.Ipv6.sin6_addr);
    if (scope && loopback) {
        MIB_IF_ROW2 iface{}; iface.InterfaceIndex = scope;
        const auto status = GetIfEntry2(&iface);
        if (status == ERROR_NOT_FOUND) return {};
        if (status) throw std::runtime_error("GetIfEntry2 " + std::to_string(status));
        if (iface.Type != IF_TYPE_SOFTWARE_LOOPBACK) return {};
    }
    MIB_IPFORWARD_ROW2 route{};
    const auto error = GetBestRoute2(nullptr, scope, nullptr, &target, 0, &route, &source);
    if (error == ERROR_NOT_FOUND || error == ERROR_NETWORK_UNREACHABLE || error == ERROR_HOST_UNREACHABLE) return {};
    if (error) throw std::runtime_error("GetBestRoute2 " + std::to_string(error));
    NetworkRoute result;
    result.index = route.InterfaceIndex; result.metric = route.Metric;
    result.prefix_length = route.DestinationPrefix.PrefixLength;
    result.source = address(reinterpret_cast<SOCKADDR*>(&source));
    result.gateway = address(reinterpret_cast<SOCKADDR*>(&route.NextHop));
    const size_t offset = destination[1] == 2 ? 4 : 8;
    const size_t length = destination[1] == 2 ? 4 : 16;
    result.local = !std::memcmp(destination.data() + offset, result.source.data() + offset, length);
    result.direct = route.Loopback || std::all_of(result.gateway.begin() + offset,
        result.gateway.begin() + offset + length, [](uint8_t b) { return b == 0; });
    result.local |= route.Loopback != 0;
    MIB_IPINTERFACE_ROW iface{}; iface.Family = target.si_family; iface.InterfaceIndex = result.index;
    if (!GetIpInterfaceEntry(&iface)) result.metric += iface.Metric;
    return result;
}

bool loopback_destination(std::span<const uint8_t> address) {
    if (address.size() < 2) return false;
    auto v4 = [](const uint8_t* a) { return a[0] == 127 || !(a[0] | a[1] | a[2] | a[3]); };
    if (address[1] == 2) return address.size() >= 8 && v4(&address[4]);
    if (address[1] != 30 || address.size() < 24) return false;
    const uint8_t* a = &address[8];
    if (std::any_of(a, a + 10, [](uint8_t b) { return b != 0; })) return false;
    if (a[10] == 0xff && a[11] == 0xff) return v4(a + 12);
    return !(a[10] | a[11] | a[12] | a[13] | a[14]) && a[15] <= 1;
}

std::optional<NetworkRoute> attached_route(std::span<const uint8_t> destination, uint32_t scope, bool network) {
    if (network) return network_route(destination, scope);
    if (!loopback_destination(destination) || scope > 1) return {};
    NetworkRoute result; // 127/8 and ::1 through lo0 (attached_interfaces)
    result.index = 1;
    result.prefix_length = destination[1] == 2 ? 8 : 128;
    result.local = result.direct = true;
    result.source = result.gateway = default_address(destination[1]);
    if (destination[1] == 2) result.source[4] = 127, result.source[7] = 1;
    else result.source[23] = 1;
    return result;
}

static std::vector<uint8_t> link_address(const NetworkInterface& iface);

// route.c rt_lookup_common/node_lookup, radix.c rn_lookup_args/rn_match_args.
// Walk the same live prefixes as sysctl_dumpentry, not a second routing table.
// Resolve duplicate Windows prefixes by the same route + interface metric as
// network_route; an explicit mask only searches duplicates of the winning key.
static const MIB_IPFORWARD_ROW2* lookup_route(const MIB_IPFORWARD_TABLE2& table,
        const std::vector<NetworkInterface>& interfaces, const NetworkRouteQuery& q) {
    const bool v6 = q.destination[1] == 30;
    const size_t offset = v6 ? 8 : 4, width = v6 ? 16 : 4;
    using Row = MIB_IPFORWARD_ROW2;
    const Row *best = nullptr, *fallback = nullptr;
    uint64_t cost = 0, default_cost = 0;
    auto key = [&](const Row& row) {
        return reinterpret_cast<const uint8_t*>(&row.DestinationPrefix.Prefix) + offset;
    };
    auto consider = [&](const Row& row, const Row*& current, uint64_t& metric) {
        const auto prefix = row.DestinationPrefix.PrefixLength;
        if (current && current->DestinationPrefix.PrefixLength > prefix) return;
        MIB_IPINTERFACE_ROW iface{};
        iface.Family = row.NextHop.si_family;
        iface.InterfaceLuid = row.InterfaceLuid;
        const auto status = GetIpInterfaceEntry(&iface);
        if (status) throw std::runtime_error("GetIpInterfaceEntry route " + std::to_string(status));
        const uint64_t value = uint64_t(row.Metric) + iface.Metric;
        if (current && current->DestinationPrefix.PrefixLength == prefix && metric <= value) return;
        current = &row;
        metric = value;
    };
    auto eligible = [&](const Row& row) {
        if (!row.ValidLifetime) return false;
        if (!q.scope || row.InterfaceIndex == q.scope) return true;
        // rt_lookup_common keeps a non-gateway loopback match across scopes.
        return row.Loopback && std::any_of(interfaces.begin(), interfaces.end(), [&](const auto& i) {
            return i.index == row.InterfaceIndex && (i.flags & 8);
        });
    };
    for (ULONG i = 0; i < table.NumEntries; ++i) {
        const auto& row = table.Table[i];
        const auto prefix = row.DestinationPrefix.PrefixLength;
        if (!eligible(row) || prefix > width * 8) continue;
        const auto* dst = q.destination.data() + offset;
        if (std::memcmp(dst, key(row), prefix / 8)) continue;
        if (prefix % 8 && ((dst[prefix/8] ^ key(row)[prefix/8]) >> (8 - prefix%8))) continue;
        consider(row, best, cost);
        if (!prefix) consider(row, fallback, default_cost);
    }
    if (!best || q.mask.empty()) return best;
    const Row* exact = nullptr;
    for (ULONG i = 0; i < table.NumEntries; ++i) {
        const auto& row = table.Table[i];
        const auto prefix = row.DestinationPrefix.PrefixLength;
        if (!eligible(row) || prefix == width * 8 || std::memcmp(key(row), key(*best), width)) continue;
        bool same = true;
        for (size_t j = 0; j < width; ++j) {
            const int bits = std::clamp(int(prefix) - int(j * 8), 0, 8);
            if (uint8_t(0xff << (8 - bits)) != (offset+j < q.mask.size() ? q.mask[offset+j] : 0)) same = false;
        }
        if (same) consider(row, exact, cost);
    }
    // rt_lookup_common's final node_lookup_default on the selected scope.
    return exact ? exact : fallback;
}

// The mask of a route as rt_msg2 copies it: no longer than its last byte that is not zero.
static std::vector<uint8_t> route_mask(const std::vector<uint8_t>& dst, uint8_t prefix) {
    const size_t offset = dst[1] == 30 ? 8 : 4;
    auto mask = netmask({dst, prefix});
    const size_t len = prefix ? offset + (prefix + 7) / 8 : 0;
    mask.resize(std::max<size_t>(4, len)); // ROUNDUP32(0) occupies four zero bytes
    std::fill_n(mask.begin(), std::min(offset, mask.size()), uint8_t(0));
    mask[0] = uint8_t(len);
    return mask;
}

// The routes that XNU 10002.81.5 itself adds for lo0, the only ifnet of a device without a network, in the order of
// rnh_walktree. The table is never empty: ICE's _reliableSysctl (21D61 0x1f85ab5c0) asks for it again, with another
// malloc each time, for as long as it is.
static std::vector<uint8_t> loopback_route_list(int family, bool gateways_only, bool extended, const NetworkRouteQuery* query) {
    if (gateways_only) return {}; // none has RTF_GATEWAY
    enum : uint32_t { Up = 1, Host = 4, Cloning = 0x100, PrCloning = 0x10000, Local = 0x200000, Multicast = 0x800000, Scoped = 0x1000000 };
    struct Route { std::vector<uint8_t> dst, gateway; uint8_t prefix; uint32_t flags; };
    const auto lo = attached_interfaces(false).front();
    const auto& v4 = lo.addresses[0].bytes; // 127.0.0.1, ::1 and fe80::1
    const auto& v6 = lo.addresses[1].bytes;
    auto link = lo.addresses[2].bytes;
    put<uint32_t>(link, 24, 0); // route.c rtm_scrub
    auto prefix = [](uint8_t first, uint8_t second) {
        auto a = default_address(30);
        a[8] = first; a[9] = second;
        return a;
    };
    const Route routes[] = {
        {v4, v4, 32, Up | Host | Local},                                    // in.c in_ifinit, in_rmx.c in_addroute
        {v6, v6, 128, Up | Host | Local},                                   // in6.c in6_ifinit, in6_rmx.c in6_addroute
        {prefix(0xfe, 0x80), link, 64, Up | PrCloning | Scoped},            // nd6_rtr.c nd6_prefix_onlink_common
        {prefix(0xff, 0), v6, 8, Up | Cloning | Multicast | Scoped},        // in6.c in6_update_ifa: these three
        {prefix(0xff, 1), v6, 32, Up | Cloning | Multicast | Scoped},
        {prefix(0xff, 2), v6, 32, Up | Cloning | Multicast | Scoped},
    };
    const Route* match = nullptr;
    if (query) {
        // route.c rt_lookup_common/node_lookup: the longest prefix; an explicit mask has to be that of the route.
        const auto matches = [&](const Route& r) {
            if (r.dst[1] != query->destination[1]) return false;
            const uint8_t* a = r.dst.data() + (r.dst[1] == 30 ? 8 : 4);
            const uint8_t* b = query->destination.data() + (r.dst[1] == 30 ? 8 : 4);
            const int bytes = r.prefix / 8;
            return !std::memcmp(a, b, bytes);
        };
        if (query->scope <= lo.index)
            for (const auto& r : routes)
                if (matches(r) && (!match || r.prefix > match->prefix)) match = &r;
        if (match && !query->mask.empty()) {
            auto mask = route_mask(match->dst, match->prefix);
            const size_t offset = match->dst[1] == 30 ? 8 : 4;
            for (size_t i = offset; i < match->dst.size() && match; ++i)
                if ((i < mask.size() ? mask[i] : 0) != (i < query->mask.size() ? query->mask[i] : 0)) match = nullptr;
        }
        if (!match) return {};
    }
    std::vector<uint8_t> out;
    for (const auto& r : routes) {
        if (match ? &r != match : family && family != r.dst[1]) continue;
        std::vector<uint8_t> row(92);
        row[2] = 5; row[3] = extended ? 0x14 : 4;
        put<uint16_t>(row, 4, uint16_t(lo.index));
        put<uint32_t>(row, 8, r.flags);
        uint32_t addrs = 3;
        append_address(row, r.dst);
        append_address(row, r.gateway);
        if (!(r.flags & Host)) { addrs |= 4; append_address(row, route_mask(r.dst, r.prefix)); }
        if (query && query->interface_addresses) { addrs |= 0x10; append_address(row, link_address(lo)); }
        if (!query || query->interface_addresses) { addrs |= 0x20; append_address(row, r.gateway); } // rt_ifa's own address
        put<uint32_t>(row, 40, lo.mtu);
        put<uint32_t>(row, 12, addrs);
        put<uint16_t>(row, 0, uint16_t(row.size()));
        out.insert(out.end(), row.begin(), row.end());
    }
    return out;
}

std::vector<uint8_t> network_route_list(int family, bool gateways_only, bool extended, bool network, const NetworkRouteQuery* query) {
    if (!network) return loopback_route_list(family, gateways_only, extended, query);
    // XNU 10002.81.5 rtsock.c::sysctl_dumpentry / rt_msg2. NET_RT_FLAGS
    // with RTF_GATEWAY walks only routes whose next hop is another host.
    const ADDRESS_FAMILY af = family == 2 ? AF_INET : family == 30 ? AF_INET6 : AF_UNSPEC;
    MIB_IPFORWARD_TABLE2* table = nullptr;
    DWORD status = GetIpForwardTable2(af, &table);
    if (status == ERROR_NOT_FOUND) return {};
    if (status) throw std::runtime_error("GetIpForwardTable2 " + std::to_string(status));
    std::unique_ptr<MIB_IPFORWARD_TABLE2, decltype(&FreeMibTable)> owner(table, FreeMibTable);
    auto interfaces = network_interfaces();
    std::vector<uint8_t> out;
    const auto* match = query ? lookup_route(*table, interfaces, *query) : nullptr;
    if (query && !match) return {};
    for (ULONG i = 0; i < table->NumEntries; ++i) {
        if (match && &table->Table[i] != match) continue;
        const auto& route = table->Table[i];
        auto gateway = address(reinterpret_cast<const SOCKADDR*>(&route.NextHop));
        if (gateway.empty() || !route.ValidLifetime) continue;
        const bool ipv6 = gateway[1] == 30;
        const size_t offset = ipv6 ? 8 : 4, address_size = ipv6 ? 16 : 4;
        const bool direct = route.Loopback || std::all_of(gateway.begin() + offset,
            gateway.begin() + offset + address_size, [](uint8_t b) { return b == 0; });
        if (direct && gateways_only) continue;
        auto dst = address(reinterpret_cast<const SOCKADDR*>(&route.DestinationPrefix.Prefix));
        if (dst.size() != gateway.size() || route.InterfaceIndex > UINT16_MAX)
            throw std::runtime_error("route exceeds Darwin RTM_GET address or index range");
        if (ipv6) put<uint32_t>(dst, 24, 0); // route.c::rtm_scrub clears the destination scope
        const auto prefix = route.DestinationPrefix.PrefixLength;
        const bool host = prefix == address_size * 8;
        std::vector<uint8_t> row(92); // Darwin rt_msghdr, including its 56-byte rt_metrics
        // The guest routing table holds no extra references to a route and has
        // no cloned children. rt_msghdr2 uses the same offsets for use/metrics.
        row[2] = 5; row[3] = extended ? 0x14 : 4; // RTM_GET2 / RTM_GET
        put<uint16_t>(row, 4, uint16_t(route.InterfaceIndex));
        auto iface_entry = std::find_if(interfaces.begin(), interfaces.end(),
            [&](const NetworkInterface& item) { return item.index == route.InterfaceIndex; });
        uint32_t flags = 1 | (direct ? 0 : 2) | (host ? 4 : 0) | (route.Protocol == MIB_IPPROTO_NETMGMT ? 0x800 : 0);
        if (route.Loopback && host) flags |= 0x200000; // RTF_LOCAL
        if (ipv6 ? dst[offset] == 0xff : (dst[offset] & 0xf0) == 0xe0) flags |= 0x800000;
        put<uint32_t>(row, 8, flags);
        uint32_t addrs = 3; // RTAX_DST, RTAX_GATEWAY
        append_address(row, dst);
        if (direct) {
            std::vector<uint8_t> link(20); // directly attached prefix, sockaddr_dl
            link[0] = 20; link[1] = 18;
            put<uint16_t>(link, 2, uint16_t(route.InterfaceIndex));
            if (iface_entry != interfaces.end()) link[4] = iface_entry->type;
            append_address(row, link);
        } else {
            append_address(row, gateway);
        }
        if (!host) {
            addrs |= 4;
            append_address(row, route_mask(dst, prefix));
        }
        // rtsock.c route_output: either RTA_IFP or RTA_IFA asks for both.
        if (query && query->interface_addresses) {
            if (iface_entry == interfaces.end()) throw std::runtime_error("RTM_GET missing ifnet");
            addrs |= 0x10;
            append_address(row, link_address(*iface_entry));
        }
        if (!query || query->interface_addresses) {
            MIB_IPFORWARD_ROW2 best{};
            SOCKADDR_INET source{};
            const auto* target = direct ? &route.DestinationPrefix.Prefix : &route.NextHop;
            if (!GetBestRoute2(nullptr, route.InterfaceIndex, nullptr, target, 0, &best, &source)) {
                auto ifa = address(reinterpret_cast<const SOCKADDR*>(&source));
                if (!ifa.empty()) { addrs |= 0x20; append_address(row, ifa); }
            }
            if (query && !(addrs & 0x20)) throw std::runtime_error("RTM_GET missing rt_ifa");
        }
        MIB_IPINTERFACE_ROW iface{};
        iface.Family = route.NextHop.si_family;
        iface.InterfaceLuid = route.InterfaceLuid;
        if (!GetIpInterfaceEntry(&iface)) put<uint32_t>(row, 40, iface.NlMtu);
        put<uint32_t>(row, 12, addrs);
        put<uint16_t>(row, 0, uint16_t(row.size()));
        out.insert(out.end(), row.begin(), row.end());
    }
    return out;
}

static std::vector<uint8_t> link_address(const NetworkInterface& iface) {
    std::vector<uint8_t> link(std::max<size_t>(20, 8 + iface.name.size() + iface.hardware.size()));
    link[0] = uint8_t(link.size()); link[1] = 18; // AF_LINK, sockaddr_dl
    put<uint16_t>(link, 2, uint16_t(iface.index)); link[4] = iface.type;
    link[5] = uint8_t(iface.name.size()); link[6] = uint8_t(iface.hardware.size());
    std::memcpy(link.data()+8, iface.name.data(), iface.name.size());
    std::copy(iface.hardware.begin(), iface.hardware.end(), link.begin()+8+iface.name.size());
    return link;
}
std::vector<uint8_t> interface_link_address(uint32_t index, bool network) {
    for (const auto& i : attached_interfaces(network)) if (i.index == index) return link_address(i);
    return {8, 18, 0, 0, 0, 0, 0, 0}; // ip_savecontrol makedummy
}

// xnu-10002.81.5 bsd/net/if.c ifconf: the loop requires strictly more
// than sizeof(ifreq) bytes. Long sockaddrs are not rounded up for routing.
std::vector<uint8_t> network_ifconf(size_t capacity, bool network) {
    std::vector<uint8_t> out;
    if (capacity <= 32) return out;
    for (const auto& iface : attached_interfaces(network)) {
        auto append = [&](const std::vector<uint8_t>& sa) {
            const size_t bytes = 16 + std::max<size_t>(16, sa.size()); // IFNAMSIZ + sockaddr
            const size_t at = out.size();
            if (capacity - at <= 32 || bytes > capacity - at) return false;
            out.resize(at + bytes);
            std::memcpy(out.data()+at, iface.name.data(), iface.name.size());
            std::memcpy(out.data()+at+16, sa.data(), sa.size());
            return true;
        };
        if (iface.name.size() >= 16) throw std::runtime_error("SIOCGIFCONF interface name exceeds IFNAMSIZ");
        auto link = link_address(iface);
        // No app grant for net.link.addr. Use the guarded link address per
        // net/kpi_interface.c and dlil.c dlil_ifaddr_bytes, not the host MAC.
        if (link[6]) {
            auto first = link.begin()+8+link[5];
            std::fill_n(first, link[6], uint8_t(0));
            *first = 2;
        }
        if (!append(link)) continue;
        for (const auto& addr : iface.addresses) if (!append(addr.bytes)) break;
    }
    return out;
}

std::vector<uint8_t> network_interface_list(int family, uint32_t index, bool extended, bool network) {
    std::vector<uint8_t> out;
    for (const auto& iface : attached_interfaces(network)) {
        if (index && index != iface.index) continue;
        // xnu bsd/net/if.h if_msghdr(112), if_msghdr2(160); if_var.h
        // if_data/if_data64 are packed at 4 bytes, with 32-bit timeval fields.
        std::vector<uint8_t> row(extended ? 160 : 112);
        row[2] = 5; row[3] = extended ? 0x12 : 0x0e; // RTM_VERSION / RTM_IFINFO[2]
        put<uint32_t>(row, 4, 0x10); // RTA_IFP
        put<uint32_t>(row, 8, iface.flags); put<uint16_t>(row, 12, uint16_t(iface.index));
        const size_t data = extended ? 32 : 16;
        row[data] = iface.type; row[data+3] = uint8_t(iface.hardware.size());
        row[data+4] = iface.type == 6 ? 14 : 0; // Ethernet header; no invented hardware framing for tunnels
        put<uint32_t>(row, data+8, iface.mtu);
        if (extended) {
            put<uint64_t>(row, data+16, iface.speed);
            for (size_t i = 0; i < 11; ++i) put<uint64_t>(row, data+24+i*8, iface.counters[i]);
        } else {
            put<uint32_t>(row, data+16, uint32_t(std::min<uint64_t>(iface.speed, UINT32_MAX)));
            for (size_t i = 0; i < 11; ++i) put<uint32_t>(row, data+20+i*4, uint32_t(iface.counters[i]));
        }
        auto link = link_address(iface);
        append_address(row, link); put<uint16_t>(row, 0, uint16_t(row.size()));
        out.insert(out.end(), row.begin(), row.end());
        for (const auto& addr : iface.addresses) {
            if (family && family != addr.bytes[1]) continue;
            row.assign(20, 0); row[2] = 5; row[3] = 0x0c; // RTM_NEWADDR
            const bool broadcast = (iface.flags & 2) && addr.bytes[1] == 2;
            put<uint32_t>(row, 4, 0x24 | (broadcast ? 0x80 : 0)); // NETMASK, IFA, BRD
            put<uint16_t>(row, 12, uint16_t(iface.index));
            auto mask = netmask(addr); append_address(row, mask); append_address(row, addr.bytes);
            if (broadcast) {
                auto b = addr.bytes;
                for (size_t i = 4; i < 8; ++i) b[i] |= ~mask[i];
                append_address(row, b);
            }
            put<uint16_t>(row, 0, uint16_t(row.size())); out.insert(out.end(), row.begin(), row.end());
        }
    }
    return out;
}

std::vector<uint8_t> network_interface_details(uint32_t index, bool network) {
    // necp.h necp_interface_details: IFXNAMSIZ=24, two 21-byte signatures,
    // padding to 4, netmask/broadcast, three offload words and two radio bytes.
    std::vector<uint8_t> out(116);
    for (const auto& iface : attached_interfaces(network)) if (iface.index == index) {
        std::memcpy(out.data(), iface.name.data(), std::min<size_t>(23, iface.name.size()));
        put<uint32_t>(out, 24, index); put<uint32_t>(out, 28, iface.generation);
        put<uint32_t>(out, 32, iface.functional_type); put<uint32_t>(out, 44, iface.mtu);
        uint32_t flags = (iface.flags & 0x8000 ? 0x200 : 0);
        // The dnssd_ipc service uses the host's configured DNS resolver.
        if (iface.has_dns) flags |= 0x0400;
        if (network && network_route(default_address(2), index)) flags |= 0x1000;
        if (network && network_route(default_address(30), index)) flags |= 0x2000;
        for (const auto& addr : iface.addresses) if (addr.bytes[1] == 2) {
            auto mask = netmask(addr); std::memcpy(out.data()+92, mask.data()+4, 4); flags |= 0x80;
            if (iface.flags & 2) {
                for (size_t i = 0; i < 4; ++i) out[96+i] = addr.bytes[4+i] | ~mask[4+i];
                flags |= 0x100;
            }
        }
        put<uint32_t>(out, 40, flags); break;
    }
    return out; // XNU copy_interface returns a zeroed struct for an unknown nonzero index.
}

static std::optional<bool> metered(DWORD cost) {
    if (cost == NLM_CONNECTION_COST_UNKNOWN) return {};
    return (cost & (NLM_CONNECTION_COST_FIXED | NLM_CONNECTION_COST_VARIABLE | NLM_CONNECTION_COST_ROAMING)) != 0;
}

std::optional<bool> network_interface_expensive(const NetworkInterface& iface) {
    // Loopback doesn't use a network connection. For physical interfaces
    // ask about the named adapter, which needn't be the default route.
    if (iface.flags & 8) return false;
    NET_LUID luid{};
    GUID adapter{};
    if (ConvertInterfaceIndexToLuid(iface.index, &luid) || ConvertInterfaceLuidToGuid(&luid, &adapter)) return {};
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    INetworkListManager* manager = nullptr;
    std::optional<bool> result;
    if (SUCCEEDED(CoCreateInstance(__uuidof(NetworkListManager), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&manager)))) {
        IEnumNetworkConnections* connections = nullptr;
        if (SUCCEEDED(manager->GetNetworkConnections(&connections))) {
            INetworkConnection* connection = nullptr;
            ULONG fetched = 0;
            while (!result && connections->Next(1, &connection, &fetched) == S_OK) {
                GUID id{};
                INetworkConnectionCost* policy = nullptr;
                if (SUCCEEDED(connection->GetAdapterId(&id)) && IsEqualGUID(id, adapter) &&
                    SUCCEEDED(connection->QueryInterface(IID_PPV_ARGS(&policy)))) {
                    DWORD cost = 0;
                    if (SUCCEEDED(policy->GetCost(&cost))) result = metered(cost);
                    policy->Release();
                }
                connection->Release();
            }
            connections->Release();
        }
        manager->Release();
    }
    if (SUCCEEDED(initialized)) CoUninitialize();
    return result;
}

std::optional<bool> network_is_expensive(std::span<const uint8_t> destination) {
    // Windows Network Cost Manager queries policy only; it sends no traffic.
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    INetworkCostManager* manager = nullptr;
    auto hr = CoCreateInstance(__uuidof(NetworkListManager), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&manager));
    std::optional<bool> result;
    if (SUCCEEDED(hr)) {
        NLM_SOCKADDR target{};
        const bool valid = destination.size() >= 2 && (destination[1] == 2 || destination[1] == 30);
        if (valid) {
            std::memcpy(target.data, destination.data(), std::min(destination.size(), sizeof target.data));
            reinterpret_cast<SOCKADDR*>(target.data)->sa_family = destination[1] == 2 ? AF_INET : AF_INET6;
        }
        DWORD cost = 0;
        hr = manager->GetCost(&cost, valid ? &target : nullptr);
        if (SUCCEEDED(hr)) result = metered(cost);
        manager->Release();
    }
    if (SUCCEEDED(initialized)) CoUninitialize();
    return result;
}

std::vector<uint8_t> network_information_state() {
    // Layout as 21D61 libsystem_configuration reads it (nwi_state_copy checks
    // the version; nwi_state_get_first_ifstate, nwi_state_get_ifstate,
    // nwi_ifstate_get_next/_flags/_generation/_reachability_flags/_vpn_server/
    // _signature and nwi_state_get_interface_names read the fields):
    //   0x00 version  0x04 max_if_count  0x08 ipv4_count  0x0c ipv6_count
    //   0x10 if_list_count  0x14 reference count (the client's)  0x18/0x1c
    //   reachability flags v4/v6  0x20 generation  0x28 2 * max_if_count
    //   ifstates of 0x70 bytes (IPv4 slots, then IPv6), then if_list_count
    //   int32 ifstate indices, one per interface.
    // ifstate: 0x00 name  0x10 flags (4 DNS; 8 not in the list; 0x1000 the
    //   last of its list, where nwi_ifstate_get_next stops)  0x18 relative
    //   index of the same interface's other family  0x1c rank  0x20 family
    //   0x24 address  0x34 interface generation  0x3c reachability flags
    //   0x40 VPN server sockaddr  0x5c signature (flag 0x10 when present).
    // Like IPMonitor, only interfaces that carry a default route are listed,
    // in route preference order (route metric plus interface metric).
    constexpr uint32_t kVersion = 0x20170601, kReachable = 2; // kSCNetworkReachabilityFlagsReachable
    constexpr size_t kHeader = 0x28, kState = 0x70;
    const auto interfaces = network_interfaces();
    struct Entry { const NetworkInterface* iface; std::vector<uint8_t> address; uint64_t metric; };
    auto list = [&](ADDRESS_FAMILY af) {
        std::vector<Entry> out;
        MIB_IPFORWARD_TABLE2* table = nullptr;
        const DWORD status = GetIpForwardTable2(af, &table);
        if (status == ERROR_NOT_FOUND) return out;
        if (status) throw std::runtime_error("GetIpForwardTable2 " + std::to_string(status));
        std::unique_ptr<MIB_IPFORWARD_TABLE2, decltype(&FreeMibTable)> owner(table, FreeMibTable);
        for (ULONG i = 0; i < table->NumEntries; ++i) {
            const auto& route = table->Table[i];
            if (route.DestinationPrefix.PrefixLength || !route.ValidLifetime) continue;
            const auto found = std::find_if(interfaces.begin(), interfaces.end(),
                [&](const NetworkInterface& item) { return item.index == route.InterfaceIndex; });
            if (found == interfaces.end() || !(found->flags & 1) || (found->flags & 8)) continue; // down or loopback
            const auto usable = std::find_if(found->addresses.begin(), found->addresses.end(), [&](const NetworkAddress& a) {
                if (af == AF_INET) return a.bytes[1] == 2 && !(a.bytes[4] == 169 && a.bytes[5] == 254);
                return a.bytes[1] == 30 && !(a.bytes[8] == 0xfe && (a.bytes[9] & 0xc0) == 0x80);
            });
            if (usable == found->addresses.end()) continue;
            uint64_t metric = route.Metric;
            MIB_IPINTERFACE_ROW row{}; row.Family = af; row.InterfaceLuid = route.InterfaceLuid;
            if (!GetIpInterfaceEntry(&row)) metric += row.Metric;
            auto same = std::find_if(out.begin(), out.end(), [&](const Entry& e) { return e.iface == &*found; });
            if (same != out.end()) { same->metric = std::min(same->metric, metric); continue; }
            const size_t offset = af == AF_INET ? 4 : 8, length = af == AF_INET ? 4 : 16;
            out.push_back({&*found, std::vector<uint8_t>(usable->bytes.begin() + offset, usable->bytes.begin() + offset + length), metric});
        }
        std::stable_sort(out.begin(), out.end(), [](const Entry& a, const Entry& b) { return a.metric < b.metric; });
        return out;
    };
    const auto v4 = list(AF_INET), v6 = list(AF_INET6);
    const size_t max = std::max(v4.size(), v6.size());
    std::vector<const NetworkInterface*> names;
    for (const auto* family : {&v4, &v6})
        for (const auto& e : *family)
            if (std::find(names.begin(), names.end(), e.iface) == names.end()) names.push_back(e.iface);
    std::vector<uint8_t> out(kHeader + 2 * max * kState + 4 * names.size());
    put<uint32_t>(out, 0, kVersion);
    put<int32_t>(out, 4, int32_t(max));
    put<int32_t>(out, 8, int32_t(v4.size()));
    put<int32_t>(out, 12, int32_t(v6.size()));
    put<int32_t>(out, 16, int32_t(names.size()));
    put<uint32_t>(out, 0x18, v4.empty() ? 0 : kReachable);
    put<uint32_t>(out, 0x1c, v6.empty() ? 0 : kReachable);
    auto slot = [&](size_t index) { return kHeader + index * kState; };
    auto find = [&](const std::vector<Entry>& family, const NetworkInterface* iface) -> std::ptrdiff_t {
        for (size_t i = 0; i < family.size(); ++i) if (family[i].iface == iface) return std::ptrdiff_t(i);
        return -1;
    };
    for (int f = 0; f < 2; ++f) {
        const auto& family = f ? v6 : v4;
        const auto& other = f ? v4 : v6;
        for (size_t i = 0; i < max; ++i) {
            const size_t at = slot(f * max + i);
            if (i >= family.size()) { put<uint64_t>(out, at + 0x10, 8); continue; }
            const auto& e = family[i];
            std::memcpy(out.data() + at, e.iface->name.data(), std::min<size_t>(15, e.iface->name.size()));
            put<uint64_t>(out, at + 0x10, (e.iface->has_dns ? 4u : 0u) | (i + 1 == family.size() ? 0x1000u : 0u));
            if (const auto j = find(other, e.iface); j >= 0)
                put<int32_t>(out, at + 0x18, int32_t((f ? 0 : max) + size_t(j)) - int32_t(f * max + i));
            put<uint32_t>(out, at + 0x1c, uint32_t(std::find(names.begin(), names.end(), e.iface) - names.begin()));
            out[at + 0x20] = f ? 30 : 2;
            std::memcpy(out.data() + at + 0x24, e.address.data(), e.address.size());
            put<uint64_t>(out, at + 0x34, e.iface->generation);
            put<uint32_t>(out, at + 0x3c, kReachable);
        }
    }
    for (size_t n = 0; n < names.size(); ++n) {
        std::ptrdiff_t index = find(v4, names[n]);
        if (index < 0) index = std::ptrdiff_t(max) + find(v6, names[n]);
        put<int32_t>(out, kHeader + 2 * max * kState + 4 * n, int32_t(index));
    }
    // A new generation whenever the content changes, as IPMonitor publishes.
    static std::mutex mutex;
    static std::vector<uint8_t> last;
    static uint64_t generation = 0;
    std::lock_guard lock(mutex);
    if (out != last || !generation) { last = out; ++generation; }
    put<uint64_t>(out, 0x20, generation);
    return out;
}
}
#endif
