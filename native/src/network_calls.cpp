// Guest socket ABI: xnu-10002.81.5 bsd/kern/uipc_syscalls.c,
// uipc_socket.c, sys_generic.c and bsd/sys/socket.h. No guest pointers or
// Darwin structures are passed directly to Winsock.
#include "kernel_files.h"
#include "multipath.h"
#include "guest_process.h"
#include "network_interfaces.h"
#include <algorithm>
#include <chrono>
#include <cstring>
#include <cstdio>
#include <set>

namespace ipa {
void KernelFiles::ensure_network(Process& process) {
    if (network_) return;
    network_ = std::make_unique<HostNetwork>([this, &process](const std::string& failure) {
        if (!failure.empty()) {
            process.record_fault({"network event service: " + failure, 0, 0});
            process.request_exit(134); return;
        }
        {
            std::lock_guard guard(mutex_);
            ++readiness_generation_; file_locks_changed_.notify_all();
        }
        process.kernel.network_events_changed();
    });
}
// Stop callbacks before Process tears down its kernel. Keep Winsock and the
// event handle alive until descriptors (declared after network_) are destroyed.
void KernelFiles::stop_network() { if (dns_) dns_->stop(); if (network_) network_->stop(); }

int KernelFiles::get_socket_token(const Process& process, uint64_t fd, std::shared_ptr<uint8_t>& token,
                                  std::shared_ptr<uint8_t>* new_read_note) {
    std::lock_guard lock(mutex_);
    if (fd >= max_files_per_process) return 9;
    auto it = descriptors_.find(int(fd));
    if (it == descriptors_.end()) return 9;
    token = it->second.socket_token;
    if (token) it->second.file->socket->update_owner(process); // soo_kqfilter
    if (token && new_read_note && it->second.file->socket->control) {
        // filt_srattach/filt_srdetach: the note and this fd must both be live.
        *new_read_note = std::make_shared<uint8_t>();
        it->second.file->socket->control->watch(1, token, *new_read_note);
    }
    if (token && it->second.file->socket->domain == 17) route_watch_ = true;
    return token ? 0 : -1;
}
std::optional<HostSocket::State> KernelFiles::socket_state(uint64_t fd, const std::shared_ptr<uint8_t>& token) {
    std::lock_guard lock(mutex_);
    auto it = descriptors_.find(int(fd));
    if (!token || it == descriptors_.end() || it->second.socket_token != token) return {};
    const auto& socket = *it->second.file->socket;
    if (socket.mp) return socket.mp->state();
    if (!socket.host) return {};
    return socket.host->state();
}
std::optional<KernelFiles::SocketEvent> KernelFiles::socket_event(uint64_t fd,
        const std::shared_ptr<uint8_t>& token, bool writing, int64_t watermark) {
    std::lock_guard lock(mutex_);
    auto it = descriptors_.find(int(fd));
    if (!token || it == descriptors_.end() || it->second.socket_token != token) return {};
    const auto& socket = *it->second.file->socket;
    if (socket.domain == 17) {
        // uipc_socket.c filt_soread_common excludes the source addresses;
        // filt_sowrite_common sees the unused raw send buffer.
        const int64_t bytes = writing ? socket.buffer_bytes[0] : socket.route_bytes;
        const int64_t low = std::clamp<int64_t>(watermark, 1, socket.buffer_bytes[!writing]);
        // Readiness includes MT_SONAME even though kevent.data excludes it.
        const int64_t available = bytes + (writing ? 0 : int64_t(2 * socket.control_replies.size()));
        return SocketEvent{bytes, false, available >= low, writing ? 0 : socket.control_sequence, 0};
    }
    if (socket.domain == 32) {
        if (writing) return {};
        const auto bytes = socket.control->queued_bytes;
        const auto low = std::clamp<int64_t>(watermark, 1, std::max(1, socket.buffer_bytes[1]));
        return SocketEvent{int64_t(bytes), false, bytes >= low, socket.control_sequence, 0};
    }
    if (socket.local) {
        auto s = socket.local->state();
        bool ready = writing ? s.broken || s.space >= size_t(std::max<int64_t>(1, watermark)) :
            s.eof || s.error || s.queued_bytes >= size_t(std::max<int64_t>(1, watermark));
        return SocketEvent{int64_t(writing ? s.space : s.bytes), writing ? s.broken : s.eof,
            ready, writing ? s.write_sequence : s.read_sequence, s.error};
    }
    // filt_soread_common: a NOTE_LOWAT can raise, never lower, sb_lowat.
    if (!writing && socket.protocol == 6)
        watermark = std::clamp<int64_t>(watermark, socket.tcp_low[1], socket.buffer_bytes[1]);
    const auto state = socket.mp ? socket.mp->state() :
        socket.host->state(!writing && socket.protocol == 6 ? int32_t(watermark) : 1);
    if (writing) {
        if (socket.protocol == 6 && socket.tcp_low[0] != std::min(2048, socket.buffer_bytes[0]))
            return {}; // caller reports explicit unsupported write-readiness
        // uipc_socket.c filt_sowrite_common reports the free send-buffer space.
        // Winsock only tells that there is some, so the event gives the size of
        // the buffer: an upper bound. A larger write is cut short or gets EAGAIN.
        int32_t capacity = 0;
        if (socket.mp) capacity = socket.buffer_bytes[0];
        else if (socket.host->option(false, 0xffff, 0x1001, capacity)) return {};
        return SocketEvent{state.writable ? capacity : 0, state.write_closed, state.writable, state.write_sequence, state.write_closed ? state.error : 0};
    }
    // uipc_socket.c filt_soread_common checks SO_ACCEPTCONN before low-water.
    if (state.queued_connections >= 0)
        return SocketEvent{state.queued_connections, false, state.readable, state.read_sequence, state.error};
    // uipc_socket.c filt_soread_common: zero length UDP packets are readable;
    // EOF/error bypass the low-water threshold.
    int32_t capacity = 0;
    if (socket.mp || socket.protocol == 6) capacity = socket.buffer_bytes[1];
    else if (socket.host->option(false, 0xffff, 0x1002, capacity)) return {};
    watermark = std::clamp(watermark, int64_t(1), int64_t(std::max(1, capacity)));
    const int64_t bytes = state.bytes;
    const bool ready = state.readable &&
        (state.read_closed || state.error || watermark <= 1 || state.bytes >= watermark);
    return SocketEvent{bytes, state.eof, ready, state.read_sequence, state.error};
}

// tcp_usrreq.c tcp_fill_info (`full`, tcp_private.h, packed to four bytes) and
// tcp_connection_fill_info. Windows counts bytes, not packets.
static std::vector<uint8_t> tcp_information(HostSocket& host, bool full) {
    const auto info = host.tcp();
    std::vector<uint8_t> out(full ? 352 : 112, 0);
    const auto put = [&](size_t at, uint32_t v) { std::memcpy(&out[at], &v, 4); };
    const auto put64 = [&](size_t at, uint64_t v) { std::memcpy(&out[at], &v, 8); };
    out[0] = uint8_t(info.state);
    if (full) {
        out[1] = info.timestamps;
        put(12, info.segment); put(16, info.segment);
        put(20, info.rtt / 1000); put(24, info.rtt / 1000); put(32, info.best_rtt / 1000);
        put(40, info.congestion); put(44, info.receive_window); put(48, info.send_window); put(64, info.in_flight);
        put64(76, info.sent); put64(84, info.retransmitted); put64(92, info.in_flight);
        put64(108, info.received); put64(124, info.reordered);
        out[140] = uint8_t(std::min(info.syn_retransmitted, 255u));
        std::vector<uint8_t> peer_address;
        if (!host.name(true, peer_address))
            if (const auto route = network_route(peer_address)) put(60, route->index);
    } else {
        put(4, info.timestamps);
        put(16, info.segment); put(24, info.congestion); put(28, info.send_window); put(32, info.in_flight); put(36, info.receive_window);
        put(40, info.rtt / 1000); put(44, info.rtt / 1000);
        put64(64, info.sent); put64(72, info.retransmitted); put64(88, info.received); put64(96, info.reordered);
    }
    return out;
}

bool KernelFiles::network_call(Cpu& c, int64_t syscall, std::unique_lock<std::mutex>& lock,
                               std::optional<uint32_t> accept_capacity) {
    const auto found = descriptors_.find(int(c.x(0)));
    if (found == descriptors_.end() || !found->second.file->socket || (!found->second.file->socket->host && !found->second.file->socket->mp)) return false;
    // Keep the open-file description alive across a concurrent close, like
    // file_socket's retained fileproc. A reused descriptor cannot replace it.
    auto file = found->second.file;
    auto& socket = *file->socket;
    auto* mp = socket.mp.get();
    auto host = mp ? mp->flow : socket.host;
    auto fail = [&](int error) { c.set_x(0, error); c.set_pstate(c.pstate() | (1u << 29)); return true; };
    auto done = [&](uint64_t value = 0) { c.set_x(0, value); c.set_pstate(c.pstate() & ~(1u << 29)); return true; };
    auto unsupported = [&](const std::string& detail) {
        c.fault("network " + detail + " is not implemented", c.pc() - 4, 0); return true;
    };
    auto& memory = c.proc.mem;
    auto address = [&](uint64_t pointer, uint32_t length, std::vector<uint8_t>& out) {
        if (length > 255) return 63;
        if (length < 2) return 22;
        out.resize(length);
        return memory.read(pointer, out.data(), length) ? 0 : 14;
    };
    auto copy_address = [&](uint64_t pointer, uint64_t length_pointer, const std::vector<uint8_t>& out,
                            std::optional<uint32_t> capacity = {}) {
        if (!capacity) capacity = memory.load<uint32_t>(length_pointer);
        if (!capacity) return 14;
        if (*capacity && !memory.write(pointer, out.data(), std::min<size_t>(*capacity, out.size()))) return 14;
        return memory.store<uint32_t>(length_pointer, uint32_t(out.size())) ? 0 : 14;
    };
    const auto stop = file_wait_stop_.get_token();
    // The Windows event service wakes this condition; no sleeping/polling in
    // a blocking socket operation, and the fd-table lock is released to wait.
    auto wait = [&](const auto& ready, std::chrono::steady_clock::time_point deadline) {
        while (!ready()) {
            if (stop.stop_requested()) return 4;
            const auto generation = readiness_generation_;
            bool woke = file_locks_changed_.wait_until(lock, stop, deadline,
                [&] { return generation != readiness_generation_; });
            if (stop.stop_requested()) return 4;
            if (!woke) return 35;
        }
        return 0;
    };
    auto deadline = [&](bool writing) {
        auto [seconds, micros] = socket.timeouts[writing ? 0 : 1];
        if (!seconds && !micros) return std::chrono::steady_clock::time_point::max();
        auto now = std::chrono::steady_clock::now();
        const auto max_seconds = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::time_point::max() - now).count() - 1;
        return now + std::chrono::seconds(std::min(seconds, max_seconds)) + std::chrono::microseconds(micros);
    };
    auto check_multipath_service = [&] {
        // mptcp_entitlement_check, 21D61 0xfffffff028185908.
        const auto& sig = c.proc.executable_signature;
        const auto extended = sig ? signed_boolean_entitlement(*sig, "com.apple.developer.networking.multipath_extended")
                                  : std::optional<bool>(false);
        if (!extended || socket.delegate) return false;
        mp->first_party = *extended;
        return true;
    };
    if (mp) {
        // mptcp_usrreqs has no bind, listen or plain connect (uipc_socket2.c
        // pru_*_notsupp); these never address the internal TCP socket.
        if (syscall == 104 || syscall == 98 || syscall == 409) {
            if (syscall == 104 && !c.x(1)) return fail(39);
            std::vector<uint8_t> ignored;
            if (int e = address(c.x(1), uint32_t(c.x(2)), ignored)) return fail(e);
            if (syscall != 104) { // connectit and soconnectlock (PR_CONNREQUIRED)
                const auto s = mp->state();
                if (s.connecting && (file->flags & 4)) return fail(37);
                if (s.connecting || s.connected) return fail(56);
            }
            return fail(102);
        }
        if (syscall == 106) return fail(102);
        if (syscall == 30 || syscall == 404) return fail(22);
        if (!host) {
            if (syscall == 31) return fail(57);
            if (syscall == 32) { // mp_pcb.c mp_getsockaddr defaults to IPv4
                std::vector<uint8_t> any(16); any[0] = 16; any[1] = 2;
                int e = copy_address(c.x(1), c.x(2), any);
                return e ? fail(e) : done();
            }
            if (syscall == 134) return fail(uint32_t(c.x(1)) > 2 ? 22 : 57);
        }
    }
    if (syscall == 106) {
        socket.update_owner(c.proc);
        int error = host->listen(int32_t(c.x(1)));
        if (!error) socket.bound = true;
        return error ? fail(error) : done();
    }
    if (syscall == 30 || syscall == 404) {
        // uipc_syscalls.c::accept_nocancel: file_socket, SO_ACCEPTCONN,
        // wait for a completed connection, inherit listener file flags.
        if (!host->listening()) return fail(socket.type == 1 ? 22 : 102);
        std::vector<uint8_t> peer;
        int error = 0;
        std::shared_ptr<HostSocket> accepted;
        while (!(accepted = host->accept(peer, error))) {
            if (error != 35 || (file->flags & 4)) return fail(error);
            // XNU waits on so_timeo with no timeout, even with SO_RCVTIMEO.
            error = wait([&] { return host->state().readable; },
                         std::chrono::steady_clock::time_point::max());
            if (error) return fail(error);
        }
        auto child = std::make_shared<OpenFile>();
        child->flags = file->flags;
        // uipc_socket2.c::sonewconn inherits the listening socket's credentials.
        // sonewconn copies the listener's persona and delegation. soacceptlock
        // records the accepting process as the child's last owner.
        child->socket.emplace(socket.domain, socket.type, c.proc);
        child->socket->uid = socket.uid;
        child->socket->gid = socket.gid;
        child->socket->protocol = socket.protocol;
        // sonewconn reserves the listener's high waters, then initializes
        // the child's own low waters. Explicit thresholds are not inherited.
        child->socket->buffer_bytes = socket.buffer_bytes;
        child->socket->tcp_user_size = socket.tcp_user_size;
        child->socket->tcp_low[0] = std::min(2048, socket.buffer_bytes[0]);
        child->socket->persona = socket.persona;
        child->socket->delegate = socket.delegate;
        child->socket->host = accepted;
        child->socket->bound = true;
        // uipc_socket2.c::sonewconn inherits SOF_NOSIGPIPE and SOF_NODEFUNCT.
        child->socket->no_sigpipe = socket.no_sigpipe;
        child->socket->defunct_ok = socket.defunct_ok;
        int fd = allocate_fd({child, 0});
        if (fd < 0) return fail(24);
        if (c.x(1) && (error = copy_address(c.x(1), c.x(2), peer, accept_capacity))) {
            descriptors_.erase(fd); return fail(error);
        }
        return done(fd);
    }
    if (syscall == 448) {
        // uipc_syscalls.c disconnectx: SAE_ASSOCID_ANY/ALL and SAE_CONNID_ANY/ALL
        // name the only connection of an ordinary socket.
        if (uint32_t(c.x(1)) + 1 > 1 || uint32_t(c.x(2)) + 1 > 1) return fail(22);
        if (mp) {
            const auto s = mp->state();
            if (!s.connected && !s.connecting) return fail(57);
            if (s.connecting) return unsupported("MPTCP disconnectx during connect");
        }
        const int error = host->shutdown(2);
        ++readiness_generation_; file_locks_changed_.notify_all();
        lock.unlock(); c.proc.kernel.network_events_changed();
        return error ? fail(error) : done();
    }
    if (syscall == 98 || syscall == 409 || syscall == 447 || syscall == 104) {
        if (syscall == 104 && !c.x(1)) return fail(39);
        std::vector<uint8_t> bytes;
        uint64_t target = c.x(1);
        uint32_t target_size = uint32_t(c.x(2));
        if (syscall == 447) {
            // uipc_syscalls.c connectx, user64_sa_endpoints. The flags say how
            // data of the same call may be repeated (TCP Fast Open).
            struct Endpoints { uint32_t interface_index; uint64_t source; uint32_t source_size; uint64_t target; uint32_t target_size; };
            if (!c.x(1)) return fail(22);
            const auto endpoints = memory.load<Endpoints>(c.x(1));
            if (!endpoints) return fail(14);
            if (mp && c.proc.opts.trace_network)
                std::fprintf(stderr,"[mp] connectx fd=%llu if=%u src=%llx/%u dst=%llx/%u aid=%u flags=%x iov=%llx/%u len=%llx cid=%llx\n",
                    c.x(0), endpoints->interface_index, endpoints->source, endpoints->source_size, endpoints->target,
                    endpoints->target_size, unsigned(c.x(2)), unsigned(c.x(3)), c.x(4), unsigned(c.x(5)), c.x(6), c.x(7));
            if (!endpoints->target || (!mp && uint32_t(c.x(2)) + 1 > 1)) return fail(22);
            if (mp && c.x(4) && (!c.x(6) || uint32_t(c.x(5)) - 1 >= 1024)) return fail(22); // UIO_MAXIOV
            if (mp && (c.x(3) & 1)) return unsupported("MPTCP CONNECT_RESUME_ON_READ_WRITE");
            if (c.x(4) || (c.x(3) & ~6ull)) return unsupported("connectx with data");
            target = endpoints->target, target_size = endpoints->target_size;
            if (mp) {
                // connectitx, mptcp_usr_connectx, mptcp_subflow_add. On
                // protocol errors connectx still copies SAE_CONNID_ANY out.
                std::vector<uint8_t> source;
                if (endpoints->source)
                    if (int e = address(endpoints->source, endpoints->source_size, source)) return fail(e);
                if (int e = address(target, target_size, bytes)) return fail(e);
                auto reject = [&](int e) {
                    if (c.x(6)) memory.store<uint64_t>(c.x(6), 0);
                    if (c.x(7)) memory.store<uint32_t>(c.x(7), 0);
                    return fail(e);
                };
                if (mp->state().connecting && (file->flags & 4)) return reject(37);
                if (mp->flags & Multipath::fallback) return reject(22);
                auto validate = [](const auto& a) {
                    if (a[1] != 2 && a[1] != 30) return 47;
                    return a.size() == (a[1] == 2 ? 16 : 28) ? 0 : 22;
                };
                if (int e = validate(bytes)) return reject(e);
                bytes[0] = uint8_t(bytes.size()); // getsockaddr_s
                if (!source.empty()) {
                    if (int e = validate(source)) return reject(e);
                    source[0] = uint8_t(source.size());
                }
                if (mp->phase >= Multipath::close_wait) return reject(57);
                if (host) return unsupported("MPTCP additional subflow");
                if (mp->service != 0 && mp->service != 4) return unsupported("MPTCP service " + std::to_string(mp->service));
                if (!mp->checked) { // default handover: record first-party status even without setsockopt
                    if (!check_multipath_service()) return unsupported("MPTCP delegated or undecodable entitlement");
                    mp->checked = true;
                }
                // tcp_usr_connect_common, in_pcbladdr/in6_pcbladdr.
                if ((bytes[1] == 30 && bytes[8] == 0xff) || (bytes[1] == 2 &&
                    ((bytes[4] & 0xf0) == 0xe0 || std::all_of(bytes.begin()+4, bytes.begin()+8, [](auto b) { return b == 255; }))))
                    return reject(47);
                if (!bytes[2] && !bytes[3]) return reject(49);
                if (!c.proc.opts.network) return reject(49); // in_pcbbind without an interface
                const auto route = network_route(bytes);
                if (endpoints->interface_index) {
                    uint32_t last = 0;
                    for (const auto& i : network_interfaces()) last = std::max(last, i.index);
                    if (endpoints->interface_index > last) return reject(6);
                    if (!route || route->index != endpoints->interface_index) return unsupported("MPTCP interface handover");
                }
                ensure_network(c.proc);
                int error = 0;
                host = network_->open(bytes[1], 1, error);
                if (error) return reject(error);
                if (int e = mp->replay(*host)) return e < 0 ? unsupported("MPTCP option replay") : reject(e);
                if (!source.empty()) {
                    if (source[1] != bytes[1]) return unsupported("MPTCP mixed-family source bind");
                    if (int e = host->bind(source)) return e < 0 ? unsupported("MPTCP source bind") : reject(e);
                    socket.bound = true;
                }
                if (mp->registration != NecpDescriptor::Id{}) {
                    auto owner = mp->owner.lock();
                    if (!owner || !owner->attach_socket(mp->registration, &socket)) return reject(2);
                    socket.necp.reset(new NecpSocketFlow{owner, &socket, mp->registration});
                }
                const auto first = bytes.begin() + (bytes[1] == 2 ? 4 : 8);
                auto& retry = namespace_->mp_retry[{first, first + (bytes[1] == 2 ? 4 : 16)}];
                if (!retry) retry = std::make_shared<std::chrono::steady_clock::time_point>();
                mp->retry = retry;
                // in.c in_getconninfo: explicit interface, local IP and port are independent.
                mp->bound_flags = endpoints->interface_index ? 0x10 : 0;
                if (!source.empty()) {
                    if (source[2] || source[3]) mp->bound_flags |= 0x40;
                    if (std::any_of(source.begin() + (source[1] == 2 ? 4 : 8), source.begin() + (source[1] == 2 ? 8 : 24),
                                    [](uint8_t b) { return b != 0; })) mp->bound_flags |= 0x20;
                }
                mp->start(host, route ? route->index : 0);
            } else if (endpoints->source) {
                std::vector<uint8_t> source;
                if (int e = address(endpoints->source, endpoints->source_size, source)) return fail(e);
                if (int e = host->bind(source))
                    return e < 0 ? unsupported("SO_REUSEPORT shared binding") : fail(e);
                socket.bound = true;
            }
            if (!mp && endpoints->interface_index) {
                std::vector<uint8_t> probe;
                if (int e = address(target, target_size, probe)) return fail(e);
                const auto route = network_route(probe);
                if (!route) return fail(65);
                if (route->index != endpoints->interface_index) return unsupported("connectx through a secondary interface");
            }
            if (!mp && c.x(6) && !memory.store<uint64_t>(c.x(6), 0)) return fail(14); // nothing written
            if (!mp && c.x(7) && !memory.store<uint32_t>(c.x(7), 0)) return fail(14); // SAE_CONNID_ANY
        }
        if (!mp) {
            if (int e = address(target, target_size, bytes)) return fail(e);
        }
        socket.update_owner(c.proc);
        int error = syscall == 104 ? host->bind(bytes) : host->connect(bytes);
        if (error < 0) return unsupported("SO_REUSEPORT shared binding");
        if (syscall == 104 && !error) socket.bound = true;
        if (c.proc.opts.trace_network) {
            std::string address;
            const size_t start=bytes[1]==2?4:8, end=bytes[1]==2?8:24;
            for(size_t i=start;i<std::min(bytes.size(),end);++i) address+=(i==start?"":".")+std::to_string(bytes[i]);
            std::fprintf(stderr,"[network] %s fd=%llu family=%u address=%s port=%u initial=%d\n",
                syscall==104?"bind":"connect",(unsigned long long)c.x(0),bytes[1],address.c_str(),
                bytes.size()>=4?(unsigned(bytes[2])<<8)|bytes[3]:0,error);
        }
        if ((!error || error == 36) && syscall != 104 && socket.necp) {
            // tcp_usr_connect, udp_connect: necp_client_assign_from_socket.
            std::vector<uint8_t> remote = bytes, local;
            if (!remote[1]) remote[1] = 2;
            const auto route = network_route(remote);
            const size_t begin = remote[1] == 2 ? 4 : 8, end = remote[1] == 2 ? 8 : 24;
            if (!host->name(false, local) && local.size() >= end && route && route->source.size() >= end &&
                std::all_of(local.begin() + begin, local.begin() + end, [](uint8_t b) { return !b; }))
                std::copy(route->source.begin() + begin, route->source.begin() + end, local.begin() + begin); // chosen, not yet visible
            if (auto owner = socket.necp->owner.lock(); owner && owner->connect_socket(&socket, local, remote, route ? route->index : 0))
                network_->wake();
        }
        const auto cid = mp && (!error || error == 36) ? mp->connection : 0;
        if (error == 36 && !(file->flags & 4)) {
            error = wait([&] { return !host->state().connecting; }, deadline(true));
            if (!error) error = mp ? mp->take_error() : host->take_error();
        }
        if (mp) {
            if (!cid) { mp->connection = mp->subflags = 0; mp->flow.reset(); socket.necp.reset(); }
            if (c.x(6) && !memory.store<uint64_t>(c.x(6), 0) && !error) error = 14;
            if (c.x(7) && !memory.store<uint32_t>(c.x(7), cid) && !error) error = 14;
        }
        if (c.proc.opts.trace_network) std::fprintf(stderr,"[network] connect-result fd=%llu flags=%x error=%d\n",
            (unsigned long long)c.x(0),unsigned(file->flags),error);
        return error ? fail(error) : done();
    }
    if (syscall == 31 || syscall == 32) {
        std::vector<uint8_t> bytes;
        int error = host->name(syscall == 31, bytes);
        if (!error) error = copy_address(c.x(1), c.x(2), bytes);
        return error ? fail(error) : done();
    }
    if (syscall == 134) {
        if (mp && uint32_t(c.x(1)) <= 2 && mp->state().disconnected) return fail(57);
        int error = host->shutdown(int32_t(c.x(1)));
        if (mp && !error && c.x(1)) // mptcp_close_fsm(MPCE_CLOSE)
            mp->phase = mp->phase == Multipath::close_wait ? Multipath::last_ack : Multipath::fin_wait;
        // Local half-close also changes readiness (no network event required).
        ++readiness_generation_; file_locks_changed_.notify_all();
        lock.unlock(); c.proc.kernel.network_events_changed();
        return error ? fail(error) : done();
    }
    if (syscall == 54 && c.x(1) == 0x4004667f) { // sys/filio.h FIONREAD
        return memory.store<int32_t>(c.x(2), host ? int32_t(host->state().bytes) : 0) ? done() : fail(14);
    }
    if (syscall == 54 && (c.x(1) == 0xc0107396 || c.x(1) == 0xc0107397)) { // SIOCGASSOCIDS, SIOCGCONNIDS
        // in_getassocids, in_getconnids: one association and one connection once there is a peer.
        struct Request { uint32_t association, count; uint64_t identifiers; };
        auto request = memory.load<Request>(c.x(2));
        if (!request) return fail(14);
        const bool connections = c.x(1) == 0xc0107397;
        if (mp) { // mptcp_getassocids / mptcp_getconnids copy even for input count zero
            mp->state();
            if (connections && request->association + 1 > 1 && request->association != mp->association) return fail(22);
            const uint32_t id = connections ? mp->connection : mp->association;
            (connections ? request->count : request->association) = id != 0;
            if (request->identifiers && (!connections || id) && !memory.store(request->identifiers, id)) return fail(14);
            return memory.store(c.x(2), *request) ? done() : fail(14);
        }
        if (connections && request->association + 1 > 2) return fail(22);
        std::vector<uint8_t> remote;
        uint32_t& count = connections ? request->count : request->association;
        const uint32_t existing = host->name(true, remote) ? 0 : 1;
        if (request->identifiers && count && existing && !memory.store<uint32_t>(request->identifiers, 1)) return fail(14);
        count = existing;
        return memory.store(c.x(2), *request) ? done() : fail(14);
    }
    if (syscall == 54 && c.x(1) == 0xc0407398) { // SIOCGCONNINFO, in.c in_getconninfo
        struct Request {
            uint32_t connection, flags, interface_index; int32_t error; uint64_t source; uint32_t source_size;
            uint64_t target; uint32_t target_size, type; uint64_t extra; uint32_t extra_size;
        };
        static_assert(sizeof(Request) == 64);
        auto request = memory.load<Request>(c.x(2));
        if (!request) return fail(14);
        if (!mp && request->connection + 1 > 2) return fail(22); // ANY, ALL or 1
        const auto state = mp ? mp->state() : host->state();
        if (mp) {
            // mptcp_getconninfo: ALL is global. ANY names the first
            // subflow, other values select an interface, NOT a connid.
            const auto id = request->connection;
            if (c.proc.opts.trace_network) std::fprintf(stderr,"[mp] conninfo cid=%u src=%u dst=%u aux=%u\n",
                id, request->source_size, request->target_size, request->extra_size);
            if (id == UINT32_MAX) {
                auto out = mp->information(true);
                if (request->extra_size && request->extra_size != out.size()) return fail(22);
                request->flags = (state.connecting ? 1 : 0) | (state.connected ? 2 : 0) | (state.disconnected ? 8 : 0) |
                    (mp->flags & Multipath::fallback ? 0x400 : 0x100) | (mp->version_one ? 0x1000 : 0);
                request->source_size = request->target_size = request->interface_index = request->error = 0;
                request->type = 2; request->extra_size = uint32_t(out.size());
                if (request->extra && !memory.write(request->extra, out.data(), out.size())) return fail(14);
                return memory.store(c.x(2), *request) ? done() : fail(14);
            }
            if (!id && !mp->connection) return fail(6);
            if (id > UINT16_MAX) return fail(22);
            if (id && (!mp->connection || id != mp->interface_index)) {
                if (request->extra_size && request->extra) {
                    if (id != mp->interface_index) return fail(22);
                    // mptcp_getconninfo interface_info without a live flow:
                    // retain only the counters accumulated on that interface.
                    auto out = mp->information(false);
                    std::fill_n(out.begin(), 60, 0);
                    std::memcpy(&out[60], &id, 4);
                    request->extra_size = std::min(request->extra_size, uint32_t(out.size()));
                    if (!memory.write(request->extra, out.data(), request->extra_size)) return fail(14);
                }
                request->type = 1; request->flags = request->interface_index = request->error = 0;
                if (!request->extra_size) request->extra_size = 352;
                return memory.store(c.x(2), *request) ? done() : fail(14);
            }
        }
        std::vector<uint8_t> local, remote;
        if (const int e = host->name(false, local)) return fail(e);
        if (host->name(true, remote)) {
            remote.assign(local.size(), 0);
            remote[0] = local[0], remote[1] = local[1];
        }
        const auto route = !mp && state.connected ? network_route(remote) : std::nullopt;
        request->interface_index = mp ? mp->interface_index : route ? route->index : 0;
        request->error = state.error;
        request->flags = (state.connected ? 0x82 : 0) | (socket.bound ? 0x60 : 0); // CONNECTED, PREFERRED; BOUND_IP, BOUND_PORT
        if (mp) request->flags = (state.connected ? 0x82 : 0) | mp->bound_flags | (mp->subflags & Multipath::degraded ? 0x400 : 0) |
            (mp->subflags & Multipath::active ? 0x800 : 0) | (mp->version_one ? 0x1000 : 0);
        request->type = socket.type == 1; // CIAUX_TCP
        const auto copy = [&](uint64_t pointer, uint32_t& size, const std::vector<uint8_t>& bytes) {
            if (!size) size = uint32_t(bytes.size());
            else if (pointer) {
                size = std::min<uint32_t>(size, uint32_t(bytes.size()));
                return memory.write(pointer, bytes.data(), size);
            }
            return true;
        };
        if (!copy(request->source, request->source_size, local) || !copy(request->target, request->target_size, remote)) return fail(14);
        if (!request->type) request->extra_size = 0;
        else if (!copy(request->extra, request->extra_size, tcp_information(*host, true))) return fail(14);
        return memory.store(c.x(2), *request) ? done() : fail(14);
    }
    if (syscall == 105 || syscall == 118) {
        const bool set = syscall == 105;
        const int level = int(c.x(1)), name = int(c.x(2));
        if (socket.protocol == 6 && level == 0xffff && name >= 0x1001 && name <= 0x1004)
            return false; // shared TCP sockbuf policy for online and offline sockets
        if (mp) {
            const auto size = set ? std::optional<uint32_t>(uint32_t(c.x(4))) : memory.load<uint32_t>(c.x(4));
            if (!size || (set && !c.x(3) && *size)) return fail(14);
            if (c.proc.opts.trace_network) std::fprintf(stderr,"[mp] fd=%llu %s level=%x name=%x len=%u value=%x\n",
                c.x(0), set ? "set" : "get", level, name, *size, set && *size >= 4 ? memory.load<unsigned>(c.x(3)).value_or(0) : 0);
            if (int e = mp->check_option(level, name, *size, set))
                return e < 0 ? unsupported("MPTCP TCP option " + std::to_string(name)) : fail(e);
            if (level == 0xffff && (name == 0x1001 || name == 0x1002)) {
                // uipc_socket2.c sbreserve, socketvar.h SB_MAX_ADJUST,
                // arm/param.h MCLBYTES. Use the guest default mbuf budget.
                if (set && *size >= 4 && memory.load<int32_t>(c.x(3)).value_or(0) > (8192LL*1024*2048)/(256+2048)) return fail(55);
                return false; // common parent buffer accounting
            }
            if (level == 0xffff && set && (name == 0x1008 || name == 0x1007 || name == 0x1020 || name == 0x1024))
                return fail(42); // sosetoptlock default: get-only options
            if (level == 0xffff && name == 0x1109 && set) {
                // necp_client.c necp_set_socket_attributes ignores oversized input.
                if (!*size || *size > (5 + 253) * 4) return done();
                std::vector<uint8_t> bytes(*size);
                // sosetoptlock: after the SOL_SOCKET handler the return of
                // pr_ctloutput is discarded (also for CLIENTUUID below).
                if (memory.read(c.x(3), bytes.data(), *size)) mp->set_attributes(bytes);
                return done();
            }
            if (level == 0xffff && name == 0x1111 && !set) { // sogetoptlock SO_NECP_CLIENTUUID
                const auto count = std::min(*size, 16u);
                if (c.x(3) && count && !memory.write(c.x(3), mp->client_id.data(), count)) return fail(14);
                return memory.store(c.x(4), count) ? done() : fail(14);
            }
            if (level == 0xffff && (name == 0x80 || name == 0x1080 || name == 0x1109))
                return unsupported("MPTCP SOL_SOCKET option " + std::to_string(name));
            if (level == 6 && name == 0x213 && set && !check_multipath_service())
                return unsupported("MPTCP delegated or undecodable entitlement");
        }
        if (level == 0xffff && (name == 0x1005 || name == 0x1006 || name == 0x1022 ||
                               name == 0x1100 || name == 0x1101 || name == 0x1008)) return false;
        if (level == 0xffff && name == 0x1111 && set) { // SO_NECP_CLIENTUUID
            NecpDescriptor::Id id;
            if (uint32_t(c.x(4)) < id.size()) return mp ? done() : fail(22);
            if (!memory.read(c.x(3), id.data(), id.size())) return mp ? done() : fail(14);
            if (mp) {
                // mptcp_setopt rejects replacement; sosetoptlock ignores
                // that inner error. A missing registration fails at socreate.
                if (mp->registration != NecpDescriptor::Id{}) return done();
                mp->client_id = mp->registration = id;
                for (auto& [fd, descriptor] : descriptors_) {
                    const auto& owner = descriptor.file->necp;
                    if (!owner) continue;
                    const int e = owner->register_multipath(mp->registration, socket.mp);
                    if (e < 0) return unsupported("MPTCP sharing a NECP flow registration");
                    if (e) continue;
                    mp->owner = owner;
                    break;
                }
                return done();
            }
            socket.necp.reset();
            if (id == NecpDescriptor::Id{}) return fail(22);
            for (auto& [fd, descriptor] : descriptors_) {
                const auto& owner = descriptor.file->necp;
                if (!owner || !owner->attach_socket(id, &socket)) continue;
                socket.necp.reset(new NecpSocketFlow{owner, &socket, id});
                return done();
            }
            return fail(2);
        }
        // SO_NECP_ATTRIBUTES: domain and account names, inputs of NECP rules. There are none.
        if (level == 0xffff && name == 0x1109 && set) return done();
        if (level == 0xffff && (name == 0x80 || name == 0x1080)) { // SO_LINGER, SO_LINGER_SEC
            const int32_t unit = name == 0x80 ? 100 : 1; // sogetoptlock: ticks of hz
            std::array<int32_t, 2> value{};
            if (set) {
                if (uint32_t(c.x(4)) < sizeof value) return fail(22);
                const auto input = memory.load<std::array<int32_t, 2>>(c.x(3));
                if (!input) return fail(14);
                if ((*input)[1] < 0 || (*input)[1] > 0x7fff) return fail(33);
                value = {(*input)[0], (*input)[1] / unit};
                const int error = host->linger(true, value[0], value[1]);
                return error ? fail(error) : done();
            }
            if (const int error = host->linger(false, value[0], value[1])) return fail(error);
            if (value[0]) value[0] = 0x80;
            value[1] *= unit;
            const auto size = memory.load<uint32_t>(c.x(4));
            if (!size) return fail(14);
            const uint32_t copied = std::min<uint32_t>(*size, sizeof value);
            if (copied && !memory.write(c.x(3), value.data(), copied)) return fail(14);
            return memory.store<uint32_t>(c.x(4), copied) ? done() : fail(14);
        }
        if (level == 6 && !set && (name == 0x200 || name == 0x106) && socket.type == 1) {
            if (mp) mp->state();
            const auto out = mp ? mp->information(false) : tcp_information(*host, name == 0x200);
            const auto size = memory.load<uint32_t>(c.x(4)); // sooptcopyout
            if (!size) return fail(14);
            const uint32_t copied = std::min<uint32_t>(*size, uint32_t(out.size()));
            if (c.x(3) && copied && !memory.write(c.x(3), out.data(), copied)) return fail(14);
            return memory.store<uint32_t>(c.x(4), copied) ? done() : fail(14);
        }
        int32_t value = 0;
        uint32_t capacity = 0;
        if (set) {
            if (!c.x(3) && c.x(4)) return fail(14);
            if (uint32_t(c.x(4)) < 4) return fail(22);
            auto input = memory.load<int32_t>(c.x(3));
            if (!input) return fail(14);
            value = *input;
        } else if (c.x(3)) {
            auto size = memory.load<uint32_t>(c.x(4));
            if (!size) return fail(14);
            capacity = std::min(*size, 4u);
        }
        int error = 0;
        if (!set && level == 0xffff && name == 0x1007) {
            value = mp ? mp->take_error() : host->take_error();
            if (c.proc.opts.trace_network) std::fprintf(stderr,"[network] SO_ERROR fd=%llu value=%d\n",
                (unsigned long long)c.x(0),value);
        }
        else if (!set && level == 0xffff && name == 0x1020) value = host ? int32_t(host->state().bytes) : 0; // SO_NREAD
        else if (!set && level == 0xffff && name == 0x1024) value = host ? int32_t(host->tcp().in_flight) : 0; // SO_NWRITE
        else if (mp) {
            error = mp->option(level, name, value, set);
            if (error < 0 && name == 0x213 && value == 2) return unsupported("MPTCP aggregate");
            if (error < 0) return unsupported("MPTCP option " + std::to_string(level) + "/" + std::to_string(name));
        } else error = host->option(set, level, name, value);
        // Traffic classes, radio and power hints, and tuning of TCP timers.
        // Windows has no counterpart. They do not change what is transferred.
        static const std::set<std::pair<int, int>> hints = {
            {0xffff, 0x1023}, {0xffff, 0x1082}, {0xffff, 0x1086}, {0xffff, 0x1087}, {0xffff, 0x1102}, {0xffff, 0x1104}, {0xffff, 0x1105},
            {0xffff, 0x1114}, {0xffff, 0x1116}, {0xffff, 0x1117}, {0xffff, 0x1118}, {0xffff, 0x1124}, {0xffff, 0x1125}, {0xffff, 0x1126},
            {0xffff, 0x1129}, {0xffff, 0x1130}, {0xffff, 0x10000}, {0xffff, 0x20000}, {0xffff, 0x1081}, {0xffff, 0x1115}, {0xffff, 0x1123},
            {0xffff, 0x1127}, {0xffff, 0x1131}, {0xffff, 0x1132}, {0xffff, 0x1003}, {0xffff, 0x1004}, {0xffff, 0x1025},
            {6, 0x20}, {6, 0x40}, {6, 0x80}, {6, 0x100}, {6, 0x103}, {6, 0x104}, {6, 0x201}, {6, 0x204}, {6, 0x213}, {6, 0x214}, {6, 0x215}, {6, 0x216},
            {41, 36}};
        if (error < 0 && hints.contains({level, name})) {
            auto& kept = socket.other_options[{level, name}];
            if (set) kept = value;
            else value = kept;
            error = 0;
        }
        if (error < 0) return unsupported(std::string(set ? "setsockopt" : "getsockopt") +
            " level/name " + std::to_string(level) + "/" + std::to_string(name));
        if (error) return fail(error);
        if (set) return done();
        if (capacity && !memory.write(c.x(3), &value, capacity)) return fail(14);
        return memory.store<uint32_t>(c.x(4), capacity) ? done() : fail(14);
    }
    // sys/socket.h user64_msghdr of sendmsg and recvmsg.
    struct Message { uint64_t name; uint32_t name_size; uint64_t vectors; int32_t vector_count; uint64_t control; uint32_t control_size; int32_t flags; };
    static_assert(sizeof(Message) == 48);
    const bool sendmsg = syscall == 28 || syscall == 402, recvmsg = syscall == 27 || syscall == 401;
    std::optional<Message> message;
    if (sendmsg || recvmsg) {
        message = memory.load<Message>(c.x(1));
        if (!message) return fail(14);
        if (message->vector_count <= 0 || message->vector_count > 1024) return fail(40);
    }
    const bool send = syscall == 133 || syscall == 413 || sendmsg;
    const bool receive = syscall == 29 || syscall == 403 || recvmsg;
    const bool writev = syscall == 121 || syscall == 412;
    const bool readv = syscall == 120 || syscall == 411;
    const bool write = syscall == 4 || syscall == 397 || writev;
    const bool read = syscall == 3 || syscall == 396 || readv;
    if (!(send || receive || write || read)) return false;
    const bool writing = send || write;
    if (writing && socket.protocol == 6 && socket.tcp_low[0] != std::min(2048, socket.buffer_bytes[0]))
        return unsupported("TCP send admission with a nondefault SO_SNDLOWAT");
    // sys_generic.c readv_uio/writev_uio, user64_iovec: copy the vector
    // descriptors once; one UDP vector list is still one datagram.
    struct IoVec { uint64_t address, size; };
    std::vector<IoVec> vectors;
    if (writev || readv || message) {
        const int32_t n = message ? message->vector_count : int32_t(c.x(2));
        if (n <= 0 || n > 1024) return fail(22);
        vectors.resize(n);
        if (!memory.read(message ? message->vectors : c.x(1), vectors.data(), vectors.size() * sizeof(IoVec))) return fail(14);
    } else vectors.push_back({c.x(1), c.x(2)});
    uint64_t count = 0;
    for (auto v : vectors) {
        if (v.size > INT32_MAX - count) return fail(22);
        count += v.size;
        if (!memory.check(v.address, v.size, writing ? kProtRead : kProtWrite)) return fail(14);
    }
    const int flags = message ? int(c.x(2)) : send || receive ? int(c.x(3)) : 0;
    const uint64_t name = message ? message->name : c.x(4);
    if (mp && writing && ((flags & 8) || (sendmsg && message->control && message->control_size)))
        return fail(22); // mptcp_usr_sosend: MSG_EOR or ancillary data
    if (sendmsg && message->control && message->control_size) {
        // Ancillary data that only marks the packets: SO_TRAFFIC_CLASS, SO_NET_SERVICE_TYPE, IP_TOS, IPV6_TCLASS.
        std::vector<uint8_t> control(std::min(message->control_size, 4096u));
        if (!memory.read(message->control, control.data(), control.size())) return fail(14);
        for (size_t at = 0; at + 12 <= control.size();) {
            std::array<uint32_t, 3> head;
            std::memcpy(head.data(), &control[at], 12);
            const bool mark = (head[1] == 0xffff && (head[2] == 0x1086 || head[2] == 0x1116)) || (head[1] == 0 && head[2] == 3) || (head[1] == 41 && head[2] == 36);
            if (!mark) return unsupported("ancillary data " + std::to_string(head[1]) + "/" + std::to_string(head[2]));
            if (head[0] < 12) break;
            at += (size_t(head[0]) + 3) & ~size_t(3);
        }
    }
    // XNU uipc_syscalls.c::sendit/sendto: MSG_NOSIGNAL is a per-call
    // SIGPIPE policy. It is not a Winsock wire or transport flag.
    constexpr int no_signal = 0x80000;
    if (flags & ~(writing ? (0x85 | no_signal) : 0x83)) return unsupported("send/receive flags " + std::to_string(flags));
    if (mp) {
        if (writing && (flags & 5)) return fail(102); // mptcp_usr_sosend
        if (!host) return fail(57);
        const auto state = mp->state();
        if (writing && state.write_closed) // sosendcheck: SS_CANTSENDMORE before so_error
            return socket.no_sigpipe || (flags & no_signal) ? fail(32) : broken_pipe(c, lock);
        if (state.error) return fail(mp->take_error());
        if (writing && state.connecting) return fail(57); // mptcp_usr_send
        if (!writing && state.disconnected && !state.bytes) return done();
    }
    if (writing && (found->second.guard_flags & 16)) return unsupported("guarded socket write");
    std::vector<uint8_t> peer;
    if (send && name) {
        if (int e = address(name, message ? message->name_size : uint32_t(c.x(5)), peer)) return fail(e);
    }
    if (receive && !message && name && !memory.load<uint32_t>(c.x(5))) return fail(14);
    // Copy input once: another guest may unmap/change the original buffer while
    // this call sleeps. Receive storage likewise never holds a guest pointer.
    std::vector<uint8_t> data(size_t(count), 0);
    size_t offset = 0;
    if (writing) for (auto v : vectors) {
        if (v.size && !memory.read(v.address, data.data() + offset, v.size)) return fail(14);
        offset += v.size;
    }
    socket.update_owner(c.proc);
    const auto until = deadline(writing);
    size_t transferred = 0;
    int error = 0;
    bool truncated = false;
    std::vector<uint8_t> control;
    auto read_target = [&]() -> int32_t {
        // uipc_socket.c so_should_wait: MSG_DONTWAIT bypasses the low-water
        // wait, O_NONBLOCK reports EWOULDBLOCK instead of sleeping.
        if (writing || socket.protocol != 6 || (flags & 0x81) || !count) return 1;
        return std::min(int32_t(count), socket.tcp_low[1]);
    };
    for (;;) {
        const auto target = read_target();
        if (target > 1) {
            const auto state = host->state(target);
            if (state.connected && !state.readable) {
                if (file->flags & 4) return fail(35);
                error = wait([&] { return host->state(read_target()).readable; }, until);
                if (error) return fail(error);
                continue;
            }
        }
        error = writing ? host->send(data, flags & ~no_signal, peer, transferred)
                        : host->receive(data, flags, peer, transferred, &truncated, recvmsg ? &control : nullptr);
        if (error != 35 || (file->flags & 4) || (flags & 0x80)) break;
        error = wait([&] { auto state = host->state(read_target()); return writing ? state.writable : state.readable; }, until);
        if (error) break;
    }
    if (error < 0) return unsupported("send/receive flags " + std::to_string(flags));
    if (c.proc.opts.trace_network) std::fprintf(stderr,"[network] %s fd=%llu requested=%llu bytes=%zu error=%d\n",
        writing?"send":"receive",(unsigned long long)c.x(0),(unsigned long long)count,transferred,error);
    if (mp && !error) {
        if (writing) { mp->send_sequence += uint32_t(transferred); mp->sent += transferred; }
        else if (!(flags & 2)) mp->received += transferred; // exclude MSG_PEEK
    }
    if (error == 32 && !socket.no_sigpipe && !(flags & no_signal)) return broken_pipe(c, lock);
    if (error) return fail(error);
    if (!writing) {
        size_t copied = 0;
        for (auto v : vectors) {
            const size_t bytes = std::min<size_t>(v.size, transferred - copied);
            if (bytes && !memory.write(v.address, data.data() + copied, bytes)) return fail(14);
            copied += bytes;
        }
    }
    if (recvmsg) {
        // recvit: the address is cut to the buffer. copyout_control copies the
        // control records that fit and sets MSG_CTRUNC (0x20) when one does not.
        if (message->name && message->name_size) {
            message->name_size = std::min<uint32_t>(message->name_size, uint32_t(peer.size()));
            if (!memory.write(message->name, peer.data(), message->name_size)) return fail(14);
        } else message->name_size = 0;
        const uint32_t room = message->control ? message->control_size : 0;
        const uint32_t copied = std::min<uint32_t>(room, uint32_t(control.size()));
        if (copied && !memory.write(message->control, control.data(), copied)) return fail(14);
        message->control_size = copied;
        message->flags = (truncated ? 0x10 : 0) | (copied < control.size() ? 0x20 : 0); // MSG_TRUNC, MSG_CTRUNC
        if (!memory.store(c.x(1), *message)) return fail(14);
    } else if (receive && name) if (int e = copy_address(name, c.x(5), peer)) return fail(e);
    return done(transferred);
}
}
