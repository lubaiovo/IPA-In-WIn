// xnu-10002.81.5 bsd/netinet/mptcp_{usrreq,subr}.c. The host transport
// cannot negotiate MP_CAPABLE. Only its initial, ordinary TCP flow can live.
#include "multipath.h"
#include "code_signature.h"
#include "network_interfaces.h"
#include <algorithm>
#include <cstring>
#include <random>
#include <utility>

namespace ipa {
void Multipath::start(std::shared_ptr<HostSocket> socket, uint32_t index) {
    // mptcp_subflow_add, mptcp_init_local_parms, mptcp_generate_idsn.
    // mptcp.c mptcp_preferred_version: v1 on a cold destination cache.
    version_one = std::chrono::steady_clock::now() >= *retry;
    std::random_device random;
    const uint32_t key[2] = {random(), random()};
    const std::span bytes(reinterpret_cast<const uint8_t*>(key), sizeof key);
    auto last_word = [](const auto& digest) {
        uint32_t word = 0;
        for (size_t i = digest.size()-4; i < digest.size(); ++i) word = (word << 8) | digest[i];
        return word;
    };
    send_sequence = version_one ? last_word(sha256(bytes)) : last_word(sha1(bytes));
    ++send_sequence; // SYN consumes one byte; TCP_INFO exposes the low word
    flow_attributes = attributes; // mptcp_subflow_socreate: domain, account, owner, tracker
    flow_attributes.erase(13);
    flow = std::move(socket);
    interface_index = index;
    if (index) for (const auto& i : network_interfaces()) if (i.index == index) functional_type = i.functional_type;
    connection = ++last_id;
    subflags = initial;
}

// necp_client.c necp_set_socket_attributes: first match per type. A lone
// DOMAIN_CONTEXT TLV leaves the other attributes in place.
void Multipath::set_attributes(std::span<const uint8_t> tlvs) {
    std::map<uint8_t, std::string> next;
    while (tlvs.size() >= 5) {
        uint32_t size;
        std::memcpy(&size, tlvs.data() + 1, 4);
        if (size > tlvs.size() - 5) break;
        const auto type = tlvs[0]; // necp.h NECP_TLV_ATTRIBUTE_*
        if (type == 13 && tlvs.size() == size + 5 && next.empty()) {
            if (!size || size > 253) attributes.erase(type);
            else attributes[type].assign(reinterpret_cast<const char*>(tlvs.data()+5), size);
            return;
        }
        if (type == 7 || type == 8 || type == 11 || type == 12 || type == 13)
            next.try_emplace(type, reinterpret_cast<const char*>(tlvs.data()+5), size <= 253 ? size : 0);
        tlvs = tlvs.subspan(5 + size);
    }
    std::erase_if(next, [](const auto& item) { return item.second.empty(); });
    attributes = std::move(next);
}

HostSocket::State Multipath::state() {
    if (!flow) return {};
    auto s = flow->state();
    // mptcp_subflow_connected_ev, mptcp_subflow_mptcpstatus_ev. Do not
    // publish the association or degradation on EINPROGRESS or refusal.
    if (phase == closed && s.connected) {
        association = connection;
        phase = established;
        subflags |= active | degraded;
        flags |= fallback;
        // tcp_cache_update_mptcp_version(FALSE): v1 failure selects v0
        // for this destination until the 24*60 minute retry deadline.
        const auto now = std::chrono::steady_clock::now();
        if (*retry <= now) *retry = now + std::chrono::hours(24);
    }
    if (phase != terminate && s.disconnected) {
        // mptcp_subflow_disconnected_ev -> mptcp_drop. A Winsock provider
        // may keep reporting the same error after the subflow was removed.
        pending_error = s.error;
        phase = terminate;
        subflags = connection = 0; // mptcp_subflow_del
    }
    if (phase == terminate) {
        s.error = pending_error;
        s.connected = s.connecting = false;
        s.disconnected = s.read_closed = s.write_closed = s.eof = s.readable = s.writable = true;
    } else if (s.eof && phase == established) phase = close_wait;
    return s;
}

int Multipath::take_error() {
    state();
    return std::exchange(pending_error, 0); // uipc_socket.c sogetoptlock SO_ERROR
}

// socket.h, tcp.h, tcp_private.h. mptcp_usr_socheckopt runs before the
// SOL_SOCKET handler; options outside this list never reach Winsock.
int Multipath::check_option(int level, int name, uint32_t size, bool set) const {
    if (level == 0xffff) {
        switch (name) {
        case 0x80: case 0x1080: case 0x1008: case 0x1020: case 0x1024: case 0x1007:
        case 0x1001: case 0x1002: case 0x1003: case 0x1004: case 0x1005: case 0x1006:
        case 0x1021: case 0x1022: case 0x1023: case 0x1010: case 0x1011: case 0x1091:
        case 0x1100: case 0x1101: case 0x1088: case 0x1107: case 0x1108: case 0x1109:
        case 0x1111: case 0x1122: return 0;
        case 1: case 8: case 0x40: case 0x1082: case 0x1086: case 0x1087: case 0x1090:
        case 0x1104: case 0x1081: case 0x1103: case 0x10000: case 0x20000: case 0x1115:
        case 0x1132: case 0x1125: case 0x1126: case 0x1129: case 0x1130:
            return size == 4 ? 0 : 22;
        default: return 42; // ENOPROTOOPT
        }
    }
    if (level != 6) return 22; // mptcp_ctloutput
    switch (name) {
    case 0x200: return set ? 42 : 0;
    case 1: case 0x201: case 0x213: case 0x216: return 0;
    case 0x10: case 0x101: case 0x102: case 0x100: case 0x20: case 0x80:
    case 0x40: case 0x205: case 0x207: case 0x218:
    case 0x217: case 0x21a: case 0x219: return -1;
    default: return 42;
    }
}

int Multipath::option(int level, int name, int32_t& value, bool set) {
    // mptcp_set_notsent_lowat, mptcp_notsent_lowat_check: no data
    // queues on this parent that has not been handed to TCP (sb_cc -
    // outstanding == 0), so the extra write readiness test always holds.
    if (level == 6 && name == 0x201) {
        if (set && value < 0) return 22;
        if (set) notsent_lowat = value;
        else value = notsent_lowat;
        return 0;
    }
    // mptcp_setopt/getopt: these two fields are not replayed on a subflow.
    if (level == 6 && (name == 0x213 || name == 0x216)) {
        auto& field = name == 0x213 ? service : alternate_port;
        if (!set) value = field;
        else {
            if (value < 0 || value > (name == 0x213 ? 4 : 65535)) return 22;
            if (name == 0x213) {
                // mptcp_entitlement_check; 21D61 0xfffffff028185990..9a4.
                if (value == 2) return first_party ? -1 : 13;
                checked = true;
            }
            field = value;
        }
        return 0;
    }
    // uipc_socket.c sosetoptlock/sogetoptlock. APN and wakeup are
    // so_options bits, not Winsock options; this flow shares the flags.
    if (level == 0xffff && name != 8) {
        auto key = std::make_pair(level, name);
        if (name == 0x20000 || name == 0x10000 || name == 1 || name == 0x40) { // with SO_DEBUG, SO_USELOOPBACK
            if (set) options[key] = value ? name : 0;
        } else if (name == 0x1086) {
            // SO_TRAFFIC_CLASS: in_tclass.c so_set_net_service_type for values from SO_TC_NET_SERVICE_OFFSET,
            // so_set_traffic_class, which renames the old 1, 2 and 3. No packet is marked, as for TCP sockets.
            static constexpr int by_service[] = {0, 200, 700, 700, 800, 600, 500, 400, 300}, old[] = {0, 200, 700, 800};
            if (set) {
                int tc = value;
                if (tc >= 10000) {
                    if (tc - 10000 > 8) return 22;
                    tc = by_service[tc - 10000];
                } else if (tc >= 1 && tc <= 3) tc = old[tc];
                else if (tc < 0 || tc > 900 || tc % 100) return 22; // SO_VALID_TC
                options[key] = tc;
            }
        } else if (name == 0x1087) { // SO_RECV_TRAFFIC_CLASS: SOF_RECV_TRAFFIC_CLASS, of use to datagrams alone
            if (set) options[key] = value ? 0x4000 : 0;
        } else if (name == 0x1130) {
            if (set && (value < 0 || value > 4)) return 22;
            if (set) options[key] = value;
        } else if (name == 0x1125 || name == 0x1126 || name == 0x1129) {
            if (set && value < 0) return 22;
            if (set) options[key] = value != 0;
        } else return -1;
        if (!set) value = options.contains(key) ? options.at(key) : 0;
        return 0;
    }
    // mptcp_setopt_apply: retain the original integer even before connectx.
    const auto key = std::make_pair(level, name);
    if (set) {
        if (flow && connection) {
            if (int error = flow->option(true, level, name, value)) return error;
        }
        options[key] = value;
    } else {
        value = options.contains(key) ? options.at(key) : 0;
        if (level == 0xffff && value) value = name; // sogetoptlock: SO_KEEPALIVE mask
    }
    return 0;
}
int Multipath::replay(HostSocket& host) {
    for (auto [key, value] : options) {
        // mptcp_subflow_socreate explicitly skips SO_KEEPALIVE during
        // initial replay. Other supported SOL_SOCKET flags are guest-only.
        if (key.first == 0xffff) continue;
        if (int e = host.option(true, key.first, key.second, value)) return e;
    }
    return 0;
}

std::vector<uint8_t> Multipath::information(bool global) {
    // tcp_private.h: conninfo_multipathtcp (4 x 72-byte mptcp_itf_stats,
    // natural alignment) vs tcp_info (#pragma pack(4)).
    const auto t = flow ? flow->tcp() : HostSocket::Tcp{};
    std::vector<uint8_t> out(global ? 336 : 352);
    auto put = [&](size_t at, uint32_t v) { std::memcpy(&out[at], &v, 4); };
    auto put64 = [&](size_t at, uint64_t v) { std::memcpy(&out[at], &v, 8); };
    const auto type = functional_type;
    // mptcp_subflow_del transfers counters to mpte_itfstats. Preserve
    // application bytes even if Winsock already discarded the closed TCB.
    const uint64_t tx = std::max(sent, t.sent), rx = std::max(received, t.received);
    if (global) {
        // mptcp_getconninfo(ALL), mptcpstats_update: no switches.
        put(0, connection != 0); put(8, connection);
        put64(24, rx); put64(32, tx);
        put(40, interface_index); put64(48, tx); put64(56, rx);
        if (type == 3) { put64(64, tx); put64(72, rx); }
        if (type == 2) { put64(80, tx); put64(88, rx); }
        put(328, first_party);
    } else {
        // mptcp_fill_info[_bytestats]: never inherit TCP state, MSS, cwnd
        // or option bits. No remote key/IDSN on the degraded receive path.
        out[0] = phase;
        if (subflags & active) {
            put(20, t.rtt / 1000); put(24, t.rtt / 1000); put(32, t.best_rtt / 1000);
            put(48, t.send_window); put(60, interface_index);
        }
        put(52, send_sequence); put(56, uint32_t(rx));
        put64(76, tx); put64(108, rx);
        if (type == 3) { put64(184, rx); put64(200, tx); }
        if (type == 2) { put64(216, rx); put64(232, tx); }
    }
    return out;
}
}
