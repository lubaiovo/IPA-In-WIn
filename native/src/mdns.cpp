// RFC 6762 (multicast DNS), RFC 6763 (DNS-SD). IPC bodies follow
// mDNSResponder-2200.80.16 mDNSShared/uds_daemon.c.
#include "mdns.h"
#include "dns_wire.h"
#include "network_interfaces.h"
#include <chrono>
#include <tuple>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <unistd.h>
#endif
#include <cstdlib>
#include <map>
#include <random>
#include <set>
#include <utility>

namespace ipa {
namespace {
using namespace dns_wire;
using Bytes = Mdns::Bytes;
// mDNSResponder-2200.80.16 dns_sd.h: interface, errors and DNSServiceRegister flags.
constexpr uint32_t local_index = UINT32_MAX;
constexpr int bad_param = -65540, name_conflict = -65548;
constexpr uint32_t no_rename = 8, known_unique = 0x800;

uint64_t milliseconds() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
void append(Bytes& dest, const Bytes& bytes) { dest.insert(dest.end(), bytes.begin(), bytes.end()); }
void put_string(Bytes& dest, const std::string& s) {
    dest.insert(dest.end(), s.begin(), s.end());
    dest.push_back(0);
}
// DNSServiceBrowse gives the instance as one literal label. Only domain
// strings (including the fullname from Resolve) use DNS presentation escapes.
Bytes label(const std::string& s) {
    if (s.empty() || s.size() > 63) throw std::out_of_range("DNS label");
    Bytes out{uint8_t(s.size())};
    out.insert(out.end(), s.begin(), s.end());
    return out;
}
Bytes encode(const std::string& s) {
    Bytes out;
    for (size_t i = 0; i < s.size();) {
        std::string part;
        while (i < s.size() && s[i] != '.') {
            if (s[i] == '\\' && ++i < s.size() && i+2 < s.size() &&
                s.find_first_not_of("0123456789", i) >= i+3) {
                const int n = 100*(s[i]-'0') + 10*(s[i+1]-'0') + s[i+2]-'0';
                if (n > 255) throw std::out_of_range("DNS escape");
                part += char(n);
                i += 3;
            } else part += s.at(i++);
        }
        append(out, label(part));
        ++i;
    }
    if (out.empty() || out.size() >= 255) throw std::out_of_range("DNS name");
    out.push_back(0);
    return out;
}
Bytes ntd(const std::string& name, const Mdns::Request& r) {
    Bytes body;
    put_string(body, name);
    put_string(body, r.kind);
    put_string(body, r.domain);
    return body;
}

struct Link {
    uint32_t generation;
    std::vector<Bytes> addresses;
    bool operator==(const Link&) const = default;
    bool supports(bool six) const {
        return std::any_of(addresses.begin(), addresses.end(), [&](auto& a){ return a.size() == (six ? 16 : 4); });
    }
};
using Links = std::map<uint32_t, Link>;

#ifdef IPA_TEST_MDNS_LOOPBACK
#include "../../tests/mdns_loopback.h"
#else
// One shared wildcard socket per family, not one wildcard socket per NIC.
// IP_PKTINFO gives the receiving ifindex even with overlapping subnets.
// Use QM questions: unicast replies may go to a different owner of 5353
// (RFC 6762 section 15). Never try to change the host firewall.
struct Transport {
    bool six;
    SOCKET fd = INVALID_SOCKET;
    LPFN_WSARECVMSG receive = nullptr;
    std::set<uint32_t> joined;
    bool warned = false;
    explicit Transport(bool ipv6) : six(ipv6) {}
    ~Transport() { close(); }
    void close() {
        if (fd != INVALID_SOCKET) closesocket(std::exchange(fd, INVALID_SOCKET));
        joined.clear();
    }
    void problem(const char* what) {
        if (!warned) std::fprintf(stderr, "[mdns] IPv%d %s failed (%d), UDP 5353 unavailable or filtered\n",
                                  six ? 6 : 4, what, WSAGetLastError());
        warned = true;
    }
    bool option(int level, int key, const auto& value) {
        return !setsockopt(fd, level, key, reinterpret_cast<const char*>(&value), sizeof(value));
    }
    static in6_addr group6() {
        in6_addr addr{};
        addr.u.Byte[0] = 0xff; addr.u.Byte[1] = 2; addr.u.Byte[15] = 0xfb;
        return addr;
    }
    void open(const Links& links) {
        close();
        if (std::none_of(links.begin(), links.end(), [&](auto& i){ return i.second.supports(six); })) return;
        fd = socket(six ? AF_INET6 : AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        SOCKADDR_INET any{};
        any.si_family = six ? AF_INET6 : AF_INET;
        if (six) any.Ipv6.sin6_port = htons(5353);
        else any.Ipv4.sin_port = htons(5353);
        GUID id = WSAID_WSARECVMSG;
        DWORD n = 0;
        u_long nonblock = 1;
        if (fd == INVALID_SOCKET || !option(SOL_SOCKET, SO_REUSEADDR, 1) ||
            !(six ? option(IPPROTO_IPV6, IPV6_V6ONLY, 1) && option(IPPROTO_IPV6, IPV6_PKTINFO, 1)
                    && option(IPPROTO_IPV6, IPV6_MULTICAST_HOPS, 255)
                  : option(IPPROTO_IP, IP_PKTINFO, 1) && option(IPPROTO_IP, IP_MULTICAST_TTL, 255)) ||
            bind(fd, reinterpret_cast<sockaddr*>(&any), six ? sizeof(sockaddr_in6) : sizeof(sockaddr_in)) ||
            ioctlsocket(fd, FIONBIO, &nonblock) ||
            WSAIoctl(fd, SIO_GET_EXTENSION_FUNCTION_POINTER, &id, sizeof id, &receive, sizeof receive, &n, nullptr, nullptr)) {
            problem("open");
            close();
            return;
        }
        for (auto& [index, link] : links) if (link.supports(six)) {
            ipv6_mreq v6{group6(), index};
            ip_mreq v4{};
            v4.imr_multiaddr.s_addr = htonl(0xe00000fb);
            v4.imr_interface.s_addr = htonl(index); // Winsock: 0.x.x.x denotes an interface
            if (six ? option(IPPROTO_IPV6, IPV6_JOIN_GROUP, v6) : option(IPPROTO_IP, IP_ADD_MEMBERSHIP, v4))
                joined.insert(index);
            else problem("join");
        }
        if (joined.empty()) close();
    }
    void send(uint32_t index, const Bytes& data) {
        if (!joined.contains(index)) return;
        SOCKADDR_INET dst{};
        if (six) {
            dst.Ipv6.sin6_family = AF_INET6;
            dst.Ipv6.sin6_port = htons(5353);
            dst.Ipv6.sin6_addr = group6();
            dst.Ipv6.sin6_scope_id = index;
        } else {
            dst.Ipv4.sin_family = AF_INET;
            dst.Ipv4.sin_port = htons(5353);
            dst.Ipv4.sin_addr.s_addr = htonl(0xe00000fb);
        }
        if (!(six ? option(IPPROTO_IPV6, IPV6_MULTICAST_IF, index) : option(IPPROTO_IP, IP_MULTICAST_IF, htonl(index))) ||
            sendto(fd, reinterpret_cast<const char*>(data.data()), int(data.size()), 0,
                   reinterpret_cast<sockaddr*>(&dst), six ? sizeof(sockaddr_in6) : sizeof(sockaddr_in)) < 0) problem("send");
    }
    void drain(auto&& packet) {
        if (fd == INVALID_SOCKET) return;
        for (int left = 32; left; --left) {
            char raw[max_packet];
            alignas(WSACMSGHDR) char control[128];
            WSABUF buffer{sizeof raw, raw};
            SOCKADDR_INET src{};
            WSAMSG msg{reinterpret_cast<sockaddr*>(&src), sizeof src, &buffer, 1, {sizeof control, control}, 0};
            DWORD n = 0;
            if (receive(fd, &msg, &n, nullptr, nullptr)) {
                const auto e = WSAGetLastError();
                if (e == WSAEMSGSIZE) continue;
                if (e != WSAEWOULDBLOCK) problem("receive");
                break;
            }
            if (n < 12 || n > sizeof raw || src.si_family != (six ? AF_INET6 : AF_INET) ||
                (six ? src.Ipv6.sin6_port : src.Ipv4.sin_port) != htons(5353) || (msg.dwFlags & (MSG_TRUNC | MSG_CTRUNC))) continue;
            uint32_t index = 0;
            for (auto* h = WSA_CMSG_FIRSTHDR(&msg); h; h = WSA_CMSG_NXTHDR(&msg, h)) {
                if (!six && h->cmsg_level == IPPROTO_IP && h->cmsg_type == IP_PKTINFO &&
                    h->cmsg_len >= WSA_CMSG_LEN(sizeof(IN_PKTINFO))) {
                    auto* info = reinterpret_cast<IN_PKTINFO*>(WSA_CMSG_DATA(h));
                    if (info->ipi_addr.s_addr == htonl(0xe00000fb)) index = info->ipi_ifindex;
                }
                if (six && h->cmsg_level == IPPROTO_IPV6 && h->cmsg_type == IPV6_PKTINFO &&
                    h->cmsg_len >= WSA_CMSG_LEN(sizeof(IN6_PKTINFO))) {
                    auto* info = reinterpret_cast<IN6_PKTINFO*>(WSA_CMSG_DATA(h));
                    const auto group = group6();
                    if (IN6_ADDR_EQUAL(&info->ipi6_addr, &group)) index = info->ipi6_ifindex;
                }
            }
            if (joined.contains(index)) packet(index, Packet{Bytes(raw, raw+n)});
        }
    }
};

#endif

struct Key {
    uint32_t index;
    std::string name;
    uint16_t type;
    Bytes data;
    bool operator<(const Key& other) const {
        return std::tie(index,name,type,data) < std::tie(other.index,other.name,other.type,other.data);
    }
};
struct Lifetime {
    uint32_t ttl;
    uint64_t seen = 0, expires = 0;
};
using Records = std::map<Key, Lifetime>;
// RFC 6762 sec. 6.1: an NSEC with the same next name and a window
// zero bitmap can establish the absence of a type (notably TXT).
bool absent(const Key& k, uint16_t type) {
    if (k.type != 47 || type > 255) return false;
    auto& data = k.data;
    size_t i = 0;
    while (i < data.size() && data[i]) i += 1+data[i];
    if (i+3 >= data.size() || data[i+1] || data[i+2] > 32 || i+3+data[i+2] != data.size()) return false;
    if (lower(text_name(std::span(data).first(i+1))) != lower(k.name)) return false;
    return type/8 >= data[i+2] || !(data[i+3+type/8] & (0x80 >> (type%8)));
}
void put_record(Bytes& packet, const Key& k, uint32_t ttl, bool flush) {
    append(packet, encode(k.name));
    put16(packet, k.type);
    put16(packet, flush && k.type != 12 ? 0x8001 : 1);
    put32(packet, ttl);
    put16(packet, uint16_t(k.data.size()));
    append(packet, k.data);
}
} // namespace

struct Mdns::Task {
    Request r;
    Deliver deliver;
    std::vector<Question> questions;
    std::vector<std::string> ptrs;
    std::string base, fullname, suffix;
    Bytes srv;
    uint32_t txt_ttl = 4500;
    uint64_t next = 0, started = milliseconds(), delay = 1000;
    std::set<uint32_t> verified; // registration has probed these links
    unsigned probes = 0, serial = 1;
    bool lost_probe = false;
    bool registered = false, finished = false, reported = false;
    // For browse and resolve, the payload itself identifies a result. For
    // query/getaddrinfo, TTL is not part of the identity (RFC 6762 sec. 10).
    using Results = std::map<std::pair<uint32_t,Bytes>, uint32_t>;
    Results previous;

    bool on(uint32_t index) const { return !r.index || index == r.index; }
    void set_name() {
        auto bytes = label(r.name);
        append(bytes, encode(suffix));
        if (bytes.size() > 255) throw std::out_of_range("service name");
        fullname = text_name(bytes);
    }
    void prepare(const std::string& hostname) {
        if (r.op == 8 || r.op == 15) {
            if (r.types.empty()) throw std::out_of_range("missing record type");
            r.name = text_name(encode(r.name));
            for (auto type : r.types) questions.push_back({r.name, type});
            return;
        }
        r.domain = r.domain.empty() ? "local." : text_name(encode(r.domain));
        const auto comma = r.kind.find(',');
        const std::string sub = comma == std::string::npos ? "" : r.kind.substr(comma+1);
        r.kind = text_name(encode(r.kind.substr(0, comma)));
        const auto dot = r.kind.find('.');
        const auto proto = lower(r.kind.substr(dot+1));
        if (r.kind[0] != '_' || dot < 2 || (proto != "_tcp" && proto != "_udp" && lower(r.kind) != "_services._dns-sd"))
            throw std::out_of_range("service type");
        suffix = r.kind + r.domain;
        encode(suffix);
        if (r.op == 5 || comma == std::string::npos) ptrs.push_back(suffix);
        if (comma != std::string::npos) {
            if (r.op == 7 || sub.empty() || sub.back() == ',') throw std::out_of_range("service subtype");
            for (size_t at = 0; at < sub.size();) {
                const auto end = sub.find(',', at);
                auto part = label(sub.substr(at, end-at));
                append(part, encode("_sub." + suffix));
                if (part.size() > 255) throw std::out_of_range("subtype");
                ptrs.push_back(text_name(part));
                if (end == std::string::npos) break;
                at = end+1;
            }
        }
        if (r.op == 6) {
            if (ptrs.size() != 1) throw std::out_of_range("browse subtypes");
            questions.push_back({ptrs.front(), 12});
            return;
        }
        if (r.op == 5 && r.name.empty()) r.name = "iPhone";
        // handle_regservice_request truncates long auto-renamable
        // instance labels at a UTF-8 character boundary.
        if (r.op == 5 && !(r.flags & no_rename) && r.name.size() > 63) {
            size_t end = 63;
            while (end && (r.name[end] & 0xc0) == 0x80) --end;
            r.name.resize(end);
        }
        set_name();
        if (r.op == 7) {
            questions = {{fullname, 33}, {fullname, 16}};
            return;
        }
        encode("_services._dns-sd._udp." + r.domain);
        base = r.name;
        srv.resize(4);
        put16(srv, r.port);
        append(srv, encode(r.host.empty() ? hostname : r.host));
        if (r.txt.empty()) r.txt.push_back(0);
        // A probe includes both the question and two uncompressed owners.
        if (!fits_probe(r.txt.size()))
            throw std::out_of_range("mDNS probe");
        if (r.index == local_index || (r.flags & known_unique)) probes = 3;
        else next = started + std::random_device{}() % 251;
    }

    // RFC 6763 sections 4, 6, 7, 9. The default target is our own name,
    // never publish our addresses as those of a caller-supplied host.
    Records records(uint32_t index, const Link& link, const std::string& hostname) const {
        Records result;
        if (!on(index)) return result;
        for (auto& ptr : ptrs) result[{index, ptr, 12, encode(fullname)}] = {4500};
        result[{index, "_services._dns-sd._udp." + r.domain, 12, encode(suffix)}] = {4500};
        result[{index, fullname, 33, srv}] = {120};
        result[{index, fullname, 16, r.txt}] = {txt_ttl};
        if (r.host.empty()) for (auto& addr : link.addresses)
            result[{index, hostname, uint16_t(addr.size() == 4 ? 1 : 28), addr}] = {120};
        return result;
    }
    void result(Results& current, const Key& k, uint32_t ttl, const Records& all) const {
        Bytes body;
        if (r.op == 6) {
            const auto& data = k.data;
            if (data.empty()) return;
            const size_t n = data.front();
            if (!n || n+1 >= data.size() || std::find(data.begin()+1, data.begin()+1+n, 0) != data.begin()+1+n) return;
            auto tail = std::span(data).subspan(n+1);
            auto instance = std::string(data.begin()+1, data.begin()+1+n);
            if (lower(r.kind) == "_services._dns-sd") {
                if (!tail.front() || tail.front() >= tail.size() ||
                    std::find(tail.begin()+1, tail.begin()+1+tail.front(), 0) != tail.begin()+1+tail.front()) return;
                put_string(body, instance);
                put_string(body, std::string(tail.begin()+1, tail.begin()+1+tail.front()) + ".");
                put_string(body, text_name(tail.subspan(1+tail.front())));
            } else {
                if (lower(text_name(tail)) != lower(suffix)) return;
                body = ntd(instance, r);
            }
        } else if (r.op == 7) {
            if (k.type != 33) return;
            // uds_daemon.c resolve_result_callback: never combine answers
            // from two links, even if the instance labels happen to match.
            const auto txt = std::find_if(all.begin(), all.end(), [&](auto& item){
                return k.index == item.first.index && questions[1].matches(item.first);
            });
            if (txt == all.end() && std::none_of(all.begin(), all.end(), [&](auto& item){
                const auto& rr = item.first;
                return rr.index == k.index && absent(rr,16) && lower(rr.name) == lower(k.name);
            })) return;
            put_string(body, k.name);
            put_string(body, text_name(std::span(k.data).subspan(6)));
            put16(body, be16(k.data.data()+4));
            if (txt == all.end()) put16(body, 0);
            else {
                put16(body, uint16_t(txt->first.data.size()));
                append(body, txt->first.data);
            }
        } else {
            put_string(body, k.name);
            put16(body, k.type);
            put16(body, 1);
            put16(body, uint16_t(k.data.size()));
            append(body, k.data);
        }
        current[{k.index, std::move(body)}] = ttl;
    }
    void notify(const Records& all) {
        Results current;
        for (auto& [k, life] : all) if (r.index == local_index || on(k.index)) {
            for (auto& q : questions) if (q.matches(k)) result(current, k, life.ttl, all);
        }
        // uds_daemon.c: a removed record has a zero TTL. Resolve reports
        // complete results only, without the Add flag.
        auto send = [&](const Results& from, const Results& to, bool add) {
            for (auto& [id, ttl] : from) if (!to.contains(id)) {
                auto body = id.second;
                if (r.op == 8 || r.op == 15) put32(body, add ? ttl : 0);
                deliver(add && r.op != 7 ? 2 : 0, id.first, 0, body);
            }
        };
        if (r.op != 7) send(previous, current, false);
        send(current, previous, true);
        if (!current.empty()) reported = true;
        previous.swap(current);
    }
    bool fits_probe(size_t txt_size) const {
        // RFC 6762 sec. 8.1: header, ANY question, SRV and TXT.
        return 12 + 4 + 2*10 + 3*encode(fullname).size() + srv.size() + txt_size <= max_packet;
    }
    void negative(int error) {
        for (auto& q : questions) {
            Bytes body;
            put_string(body, q.name);
            put16(body, q.type);
            put16(body, 1);
            put16(body, 0);
            put32(body, 0);
            deliver(2, r.index, error, body);
        }
        reported = true;
    }
};

struct Mdns::Impl {
    bool trace;
    Transport v4{false}, v6{true};
    std::vector<std::weak_ptr<Task>> tasks;
    Links links;
    Records cache, ours;
    std::string hostname;
    uint64_t refresh = 0, changes = 0;
    bool dirty = true;
    std::map<std::pair<uint32_t, Bytes>, uint64_t> sent;
    std::map<Key, uint64_t> last_answer;
    explicit Impl(bool log) : trace(log) {
        // Do not publish the Windows computer name.
        hostname = "iphone-" + std::to_string(std::random_device{}()) + ".local.";
    }

    void interfaces(uint64_t now, const std::vector<Handle>& active) {
        // The same change counter as network_addresses(). Read the full
        // projection only on a notification, scope change or periodic retry.
        changes = network_changes();
        Links found;
        std::set<uint32_t> retired;
#ifdef IPA_TEST_MDNS_LOOPBACK
        auto adapters = test_interfaces();
#else
        std::vector<NetworkInterface> adapters;
        try { adapters = network_interfaces(); }
        catch (const std::runtime_error& e) {
            // No usable snapshot: retire old memberships and retry below.
            if (trace) std::fprintf(stderr, "[mdns] %s\n", e.what());
        }
#endif
        for (auto& i : adapters) {
            // xnu-10002.81.5 bsd/net/if.h: UP and MULTICAST, neither
            // LOOPBACK nor POINTOPOINT. Never join outside the requested scope.
            if ((i.flags & 0x8019) != 0x8001) continue;
            Link link{i.generation};
            for (auto& a : i.addresses) {
                // bsd/netinet6/in6_var.h: IN6_IFF_NOTREADY | IN6_IFF_DEPRECATED.
                if ((a.flags & 0x16) || a.bytes.size() < 2) continue;
                const bool six = a.bytes[1] == 30;
                if (six ? a.bytes.size() != 28 : a.bytes[1] != 2 || a.bytes.size() != 16) continue;
                auto first = a.bytes.begin() + (six ? 8 : 4);
                link.addresses.emplace_back(first, first + (six ? 16 : 4));
            }
            if (link.addresses.empty()) continue;
            if (std::any_of(active.begin(), active.end(), [&](auto& t){ return t->on(i.index); }))
                found.emplace(i.index, std::move(link));
            else if (links.contains(i.index) && links.at(i.index) == link) retired.insert(i.index);
        }
        refresh = now + 5000;
        const bool changed = found != links;
        auto missing = [&](const Transport& v) {
            return std::any_of(found.begin(), found.end(), [&](auto& item) {
                return item.second.supports(v.six) && !v.joined.contains(item.first);
            });
        };
        const bool retry4 = missing(v4), retry6 = missing(v6);
        if (!changed && !retry4 && !retry6) return;
        if (trace) std::fprintf(stderr, "[mdns] %zu multicast links\n", found.size());
        auto replaced = [&](uint32_t index) {
            return index != local_index && (!found.contains(index) || !links.contains(index) || links.at(index) != found.at(index));
        };
        // An index can now refer to an entirely different network. Do
        // not send the old interface's goodbye on its replacement.
        if (!retired.empty()) {
            Records gone;
            for (auto& [k, life] : ours) if (retired.contains(k.index)) gone.emplace(k, life);
            announce(gone, true);
        }
        std::erase_if(cache, [&](auto& item){ return replaced(item.first.index); });
        std::erase_if(ours, [&](auto& item){ return replaced(item.first.index); });
        std::erase_if(sent, [&](auto& item){ return replaced(item.first.first); });
        std::erase_if(last_answer, [&](auto& item){ return replaced(item.first.index); });
        for (auto& t : active) if (t->r.index != local_index) {
            if (t->r.op == 5) {
                // Do not restart a probe on every IPC wake if a join failed.
                if (!changed) continue;
                std::erase_if(t->verified, replaced);
                if (!(t->r.flags & known_unique) && std::any_of(found.begin(), found.end(), [&](auto& i){
                    return t->on(i.first) && !t->verified.contains(i.first);
                })) {
                    t->probes = 0;
                    t->next = now + std::random_device{}() % 251;
                } else t->next = 0;
            } else t->next = 0;
            t->delay = 1000;
        }
        links.swap(found);
        if (changed || retry4) v4.open(links);
        if (changed || retry6) v6.open(links);
        dirty = true;
    }
    void multicast(uint32_t index, const Bytes& data) {
        if (!links.contains(index) || data.size() > max_packet || network_changes() != changes) return;
        v4.send(index, data);
        v6.send(index, data);
        // Reflected announcements must not outlive their owner in the
        // cache. Leave multicast loopback enabled for other local peers.
        if ((data[2] & 0x80) && sent.size() < 256) sent[{index,data}] = milliseconds()+2000;
    }
    void announce(const Records& records, bool goodbye = false) {
        // Group answers by interface and split below the normal link MTU.
        Bytes packet;
        uint32_t index = 0;
        auto flush = [&]{ if (!packet.empty()) multicast(index, packet); };
        for (auto& [k, life] : records) {
            if (!links.contains(k.index)) continue;
            Bytes rr;
            put_record(rr, k, goodbye ? 0 : life.ttl, true);
            if (packet.empty() || index != k.index || packet.size()+rr.size() > 1400) {
                flush();
                index = k.index;
                packet.assign(12, 0);
                packet[2] = 0x84;
            }
            ++packet[7];
            append(packet, rr);
        }
        flush();
    }
    void ask(uint32_t index, const std::vector<Question>& questions, const Task* probe = nullptr) {
        Bytes packet(12);
        for (auto& q : questions) {
            append(packet, encode(q.name));
            put16(packet, q.type);
            put16(packet, 1);
            ++packet[5];
        }
        if (probe) {
            put_record(packet, {index, probe->fullname, 33, probe->srv}, 120, false);
            put_record(packet, {index, probe->fullname, 16, probe->r.txt}, probe->txt_ttl, false);
            packet[9] = 2;
        }
        for (auto& [nic, link] : links) if (!index || nic == index) multicast(nic, packet);
    }

    // RFC 6762 sections 10.1/10.2: a goodbye or cache flush leaves a
    // one-second rescue interval. Keep all members of a split RRset.
    void remember(uint32_t index, Record r, bool flush, uint64_t now) {
        Key k{index, std::move(r.name), r.type, std::move(r.data)};
        if (ours.contains(k)) return;
        if (!r.ttl) {
            if (auto it = cache.find(k); it != cache.end()) it->second.expires = std::min(it->second.expires, now+1000);
            return;
        }
        const auto it = cache.find(k);
        if (it == cache.end() && cache.size() >= 1024) return;
        if (flush) for (auto& [other, life] : cache) {
            if (other.index == index && other.type == k.type && life.seen+1000 < now && lower(k.name) == lower(other.name))
                life.expires = std::min(life.expires, now+1000);
        }
        if (it == cache.end() || it->second.ttl != r.ttl) dirty = true;
        // Refresh a watched RR before expiration, even if a long-running
        // browse has backed off to one question per hour (RFC 6762 sec. 5.2).
        for (auto& ref : tasks) if (auto t = ref.lock(); t && t->on(index)) {
            for (auto& q : t->questions) if (q.matches(k))
                t->next = std::min<uint64_t>(t->next, now + 800ULL*r.ttl);
        }
        cache[std::move(k)] = {r.ttl, now, now+1000ULL*r.ttl};
    }
    void packet(uint32_t index, const Packet& p, uint64_t now) {
        if (sent.contains({index,p.bytes})) return;
        auto message = read_message(p);
        auto& questions = message.questions;
        auto& incoming = message.records;
        auto& authority = message.authority;
        if (message.answer) {
            for (auto& [r, flush] : incoming) remember(index, std::move(r), flush, now);
            return;
        }
        // RFC 6762 sec. 8.2: break simultaneous service probes by the
        // sorted class/type/RDATA lists. All records here are class IN.
        if (!authority.empty()) for (auto& ref : tasks) {
            auto t = ref.lock();
            if (!t || t->finished || t->r.op != 5 || !t->on(index) || t->verified.contains(index)) continue;
            using Proposal = std::vector<std::pair<uint16_t,Bytes>>;
            Proposal peer;
            for (auto& r : authority) if (lower(r.name) == lower(t->fullname) && (r.type == 16 || r.type == 33))
                peer.emplace_back(r.type, r.data);
            std::sort(peer.begin(), peer.end());
            if (peer > Proposal{{16,t->r.txt},{33,t->srv}}) {
                t->lost_probe = true;
                dirty = true;
            }
        }
        Records reply;
        for (auto& [k, life] : ours) if (k.index == index) {
            if (std::none_of(questions.begin(), questions.end(), [&](auto& q){ return q.matches(k); })) continue;
            if (std::any_of(incoming.begin(), incoming.end(), [&](auto& item){
                auto& r = item.first;
                return r.type == k.type && r.data == k.data && lower(r.name) == lower(k.name) && r.ttl >= life.ttl/2;
            })) continue;
            if (last_answer[k]+1000 > now) continue;
            last_answer[k] = now;
            reply.emplace(k, life);
        }
        // Include this instance's SRV/TXT and address records with PTR
        // replies (RFC 6763 sec. 12). Do not mix records from other links.
        std::set<std::string> instances, hosts;
        for (auto& [k, life] : reply) {
            if (k.type == 12) instances.insert(lower(text_name(k.data)));
            if (k.type == 33) hosts.insert(lower(text_name(std::span(k.data).subspan(6))));
        }
        for (auto& [k, life] : ours) if (k.index == index && instances.contains(lower(k.name))) {
            if (k.type == 33) hosts.insert(lower(text_name(std::span(k.data).subspan(6))));
            if (k.type == 33 || k.type == 16) reply.emplace(k, life);
        }
        for (auto& [k, life] : ours) if (k.index == index && (k.type == 1 || k.type == 28) && hosts.contains(lower(k.name)))
            reply.emplace(k, life);
        announce(reply);
    }
    void publish(Task& t, Records& next, uint64_t now) {
        auto conflict = [&](const Records& records) {
            return std::any_of(records.begin(), records.end(), [&](auto& item){
                const auto& k = item.first;
                return k.type == 33 && t.on(k.index) && lower(k.name) == lower(t.fullname);
            });
        };
        if (conflict(next) || conflict(cache)) {
            if ((t.r.flags & no_rename) || ++t.serial > 100) {
                t.deliver(2, t.r.index, name_conflict, ntd(t.r.name, t.r));
                t.finished = true;
                return;
            }
            auto number = " (" + std::to_string(t.serial) + ")";
            auto base = t.base;
            const auto limit = std::min<size_t>(63, 254-encode(t.suffix).size());
            if (limit <= number.size()) {
                t.deliver(2, t.r.index, name_conflict, ntd(t.r.name, t.r));
                t.finished = true;
                return;
            }
            if (base.size()+number.size() > limit) base.resize(limit-number.size());
            while (!base.empty() && base.size() < t.base.size() && (t.base[base.size()] & 0xc0) == 0x80) base.pop_back();
            t.r.name = base + number;
            t.set_name();
            if (!t.fits_probe(t.r.txt.size())) {
                t.deliver(2, t.r.index, name_conflict, ntd(t.r.name, t.r));
                t.finished = true;
                return;
            }
            t.registered = t.lost_probe = false;
            t.verified.clear();
            t.delay = 1000;
            t.probes = t.r.index == local_index || (t.r.flags & known_unique) ? 3 : 0;
            t.next = now+250;
            return;
        }
        if (std::exchange(t.lost_probe, false)) {
            // RFC 6762 sec. 8.2: defer to the winner for one second.
            t.probes = 0;
            t.next = now+1000;
        }
        if (now >= t.next && t.probes < 3) {
            for (auto& [nic, link] : links) if (t.on(nic) && !t.verified.contains(nic))
                ask(nic, {{t.fullname,255}}, &t);
            ++t.probes;
            t.next = now+250;
        }
        const bool ready = t.probes == 3 && now >= t.next;
        if (!t.registered && !ready) return;
        Records records;
        if (t.r.index == local_index || (links.empty() && !t.r.index)) {
            Link loop{0,{{127,0,0,1},Bytes(16)}};
            loop.addresses.back().back() = 1;
            records = t.records(local_index, loop, hostname);
        } else {
            for (auto& [nic, link] : links) if (t.on(nic)) {
                if (ready) t.verified.insert(nic);
                if (t.verified.contains(nic)) records.merge(t.records(nic, link, hostname));
            }
        }
        if (records.empty()) {
            // A scoped registration can wait for an interface to return.
            if (ready) t.next = now+5000;
            return;
        }
        if (!t.registered) {
            t.deliver(2, t.r.index, 0, ntd(t.r.name, t.r));
            t.registered = true;
            dirty = true;
        }
        if (ready) {
            announce(records);
            // RFC 6762 sec. 8.3: announce twice, then only on demand.
            t.next = t.delay ? now+1000 : UINT64_MAX;
            t.delay = 0;
        }
        next.merge(records);
    }

    bool poll() {
        const auto now = milliseconds();
        if (std::erase_if(tasks, [](auto& ref){ auto t = ref.lock(); return !t || t->finished; })) {
            dirty = true;
            refresh = 0;
        }
        std::vector<Handle> active;
        bool wire = false;
        for (auto& ref : tasks) if (auto t = ref.lock(); t && !t->finished) {
            wire |= t->r.index != local_index;
            active.push_back(t);
        }
        if (wire && (now >= refresh || changes != network_changes())) interfaces(now, active);
        std::erase_if(sent, [&](auto& item){ return item.second <= now; });
        std::erase_if(last_answer, [&](auto& item){ return item.second+1000 <= now; });
        auto receive = [&](uint32_t index, const Packet& p) {
            try { packet(index, p, now); }
            catch (const std::out_of_range&) {} // malformed multicast data
        };
        if (wire && changes == network_changes()) {
            v4.drain(receive);
            v6.drain(receive);
        }
        if (std::erase_if(cache, [&](auto& item){ return item.second.expires <= now; })) dirty = true;
        // The same worker wakes on every IPC read or write. Do not rebuild
        // the authoritative sets (including binary TXT) on those wakes.
        const bool publishing = std::any_of(active.begin(), active.end(), [&](auto& t){
            return t->r.op == 5 && now >= t->next;
        });
        if (dirty || publishing) {
            Records next;
            // Keep existing owners first even when an older request on
            // the same name is still probing or waiting for its interface.
            std::vector<Task*> pending;
            for (auto& t : active) if (t->r.op == 5) {
                if (t->registered) publish(*t, next, now);
                else pending.push_back(t.get());
            }
            for (auto* t : pending) publish(*t, next, now);
            Records gone;
            for (auto& [k, life] : ours) if (!next.contains(k)) gone.emplace(k, life);
            announce(gone, true);
            ours.swap(next);
            auto all = ours;
            all.insert(cache.begin(), cache.end());
            for (auto& t : active) if (t->r.op != 5) {
                t->notify(t->r.index == local_index ? ours : all);
            }
            dirty = false;
        }
        for (auto& t : active) if (t->r.op != 5) {
            if (t->r.index != local_index && now >= t->next) {
                ask(t->r.index, t->questions);
                t->next = now+t->delay;
                t->delay = std::min<uint64_t>(3600000, t->delay*2);
            }
            // dns_sd.h kDNSServiceFlagsTimeout: terminal even after a
            // positive answer. The timeout interval is system policy.
            if (t->r.op >= 8 && (t->r.flags & 0x10000) && t->started+5000 <= now) {
                t->negative(-65568);
                t->finished = true;
            }
            if (t->reported) continue;
            if (t->r.index == local_index) {
                if (t->r.op >= 8 && (t->r.flags & 0x1000)) t->negative(-65554);
            } else if (t->started+3000 <= now) {
                std::fprintf(stderr, "[mdns] no answer for %s on UDP 5353 (no matching peer or multicast filtered by network/firewall)\n",
                             t->questions.front().name.c_str());
                t->reported = true;
            }
        }
        if (!wire) {
            v4.close();
            v6.close();
            cache.clear();
            sent.clear();
            last_answer.clear();
            links.clear();
            refresh = 0;
        }
        return !active.empty();
    }
};

Mdns::Mdns(bool trace) : impl_(std::make_unique<Impl>(trace)) {}
Mdns::~Mdns() { impl_->announce(impl_->ours, true); }
int Mdns::start(Request request, Deliver deliver, Handle& handle) {
    // dns_sd.h: P2P maps to Any only on Register and Resolve. Never
    // broaden an exclusively P2P question onto an ordinary LAN.
    if (request.index == UINT32_MAX-2 && (request.op == 5 || request.op == 7)) request.index = 0;
    if (request.index > UINT16_MAX && request.index != local_index) return -65552;
    if (request.txt.size() > 8192) return bad_param;
    auto t = std::make_shared<Task>();
    t->r = std::move(request);
    t->deliver = std::move(deliver);
    try { t->prepare(impl_->hostname); }
    catch (const std::out_of_range&) { return bad_param; }
    if (impl_->trace) std::fprintf(stderr, "[mdns] op=%u interface=%u name=%s\n", t->r.op, t->r.index,
                                   t->r.op == 5 ? t->fullname.c_str() : t->questions.front().name.c_str());
    impl_->dirty = true;
    if (t->r.index != local_index && (!t->r.index || !impl_->links.contains(t->r.index))) impl_->refresh = 0;
    impl_->tasks.emplace_back(t);
    handle = std::move(t);
    return 0;
}
int Mdns::update(const Handle& handle, Bytes txt, uint32_t ttl) {
    if (!handle || handle->r.op != 5 || handle->finished) return -65541;
    if (txt.size() > 8192 || !handle->fits_probe(txt.size()))
        return bad_param;
    if (txt.empty()) txt.push_back(0);
    handle->r.txt = std::move(txt);
    if (ttl) handle->txt_ttl = ttl;
    handle->next = 0;
    handle->delay = 1000;
    impl_->dirty = true;
    return 0;
}
bool Mdns::poll() { return impl_->poll(); }
} // namespace ipa
