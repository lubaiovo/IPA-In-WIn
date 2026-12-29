// Guest socket ABI: xnu-10002.81.5 bsd/kern/uipc_syscalls.c,
// uipc_socket.c, sys_generic.c and bsd/sys/socket.h. No guest pointers or
// Darwin structures are passed directly to Winsock.
#include "kernel_files.h"
#include "multipath.h"
#include "guest_process.h"
#include "network_interfaces.h"
#include "socket_options.h"
#include <algorithm>
#include <chrono>
#include <cstring>
#include <cstdio>
#include <set>

namespace ipa {
void KernelFiles::ensure_network(Process& process) {
    if (network_) return;
    network_ = std::make_shared<HostNetwork>([this, &process](const std::string& failure) {
        std::optional<IpcMutex::Scope> tag;
        if (IpcMutex::tracing) tag.emplace(IpcMutex::Context{IpcMutex::Kind::Network, process.pid});
        if (!failure.empty()) {
            process.record_fault({"network event service: " + failure, 0, 0});
            process.request_exit(134); return;
        }
        const bool pipes = namespace_->pipe_events.exchange(false);
        {
            std::lock_guard guard(mutex_);
            finish_retired(); // see ~PassedFile
            ++readiness_generation_; file_locks_changed_.notify_all();
        }
        if (pipes) process.kernel.peer_files_closed();
        else process.kernel.network_events_changed();
    }, !process.opts.network, process.opts.local_network, process.kernel.domain().local_ports, process.opts.trace_network);
}
// The main tasks leave via _Exit, without running ~Process. Withdraw
// registrations as at descriptor teardown (kern_exit.c proc_exit ->
// fdt_invalidate). Never join a worker under the file table lock.
void KernelFiles::stop_dns() {
    DnsService* dns;
    { std::lock_guard lock(mutex_); dns = dns_.get(); }
    if (dns) dns->stop();
}

// Stop callbacks before Process tears down its kernel. Keep Winsock and the
// event handle alive until descriptors (declared after network_) are destroyed.
void KernelFiles::stop_network() { if (dns_) dns_->stop(); if (network_) network_->stop(); }

int KernelFiles::get_socket_token(const Process& process, uint64_t fd, std::shared_ptr<uint8_t>& token,
                                  SocketWatch& watch, SocketWatch::Filter filter,
                                  std::shared_ptr<uint8_t>* new_note) {
    std::lock_guard lock(mutex_);
    if (fd >= max_files_per_process) return 9;
    auto it = descriptors_.find(int(fd));
    if (it == descriptors_.end()) return 9;
    token = it->second.socket_token;
    // Non-socket descriptors have no Socket object. Let change_note try
    // pipe, nested kqueue and NECP filters without dereferencing nullopt.
    if (!token) return -1;
    auto& socket = *it->second.file->socket;
    socket.update_owner(process); // soo_kqfilter
    if (filter == SocketWatch::Filter::Status) {
        // xnu-10002.81.5 uipc_socket.c filt_sockattach registers on
        // so_klist, independent of send/receive buffer knotes. Multipath
        // state still belongs to the session under the file table lock.
        if (!socket.mp) {
            if (!socket.host) return -1; // token is set, unsupported socket family
            watch.transport = socket.host;
        }
        return 0;
    }
    const size_t side = filter == SocketWatch::Filter::Read;
    if (socket.local) {
        // uipc_socket.c filt_sorattach/filt_sowattach. The shared local
        // channel serializes both ends, including changes made via dup.
        watch.local = socket.local;
    } else if (socket.host && !socket.mp && (socket.protocol == 6 || socket.protocol == 17)) {
        watch.udp = socket.protocol == 17;
        if (!watch.udp && side) socket.host->tcp_read_limits(socket.tcp_low[1], socket.buffer_bytes[1]);
        if (!watch.udp && !side) socket.host->usual_send_low(socket.tcp_low[0] == std::min(2048, socket.buffer_bytes[0]));
        watch.transport = socket.host;
    }
    if (new_note && socket.control && side == 1) {
        // filt_srattach/filt_srdetach: the note and this fd must both be live.
        *new_note = std::make_shared<uint8_t>();
        socket.control->watch(1, token, *new_note);
    } else if (new_note && socket.pcb_object) {
        // filt_sorattach / filt_sowattach set SB_KNOTE while a knote is attached.
        *new_note = std::make_shared<uint8_t>();
        std::erase_if(socket.knotes[side], ControlEndpoint::expired);
        socket.knotes[side].push_back({token, *new_note});
    }
    if (socket.domain == 17) route_watch_ = true;
    return 0;
}
std::optional<HostSocket::State> KernelFiles::socket_state(const Kqueue::Note& note) {
    if (note.socket_token->expired()) return {};
    if (auto host = note.socket_watch.transport.lock()) {
        // uipc_socket.c filt_sockprocess locks the attached socket.
        // kern_event.c knote_fdclose retires this fd even if another fd
        // keeps that socket alive. Never pin the fd across the sample.
        const auto state = host->state();
        if (note.socket_token->expired()) return {};
        return state;
    }
    IpcMutex::DescriptorLock lock(mutex_);
    const auto token = note.socket_token->lock();
    auto it = descriptors_.find(int(note.event.ident));
    if (!token || it == descriptors_.end() || it->second.socket_token != token) return {};
    const auto& socket = *it->second.file->socket;
    if (socket.mp) return socket.mp->state();
    if (!socket.host) return {};
    return socket.host->state();
}
static KernelFiles::SocketEvent local_note(const LocalStream& stream, bool writing, int64_t watermark) {
    // XNU 10002.81.5 uipc_socket.c filt_soread_common and filt_sowrite_common.
    // Count control bytes for readiness, excluding them from event.data.
    const auto s = stream.state();
    if (writing) {
        // uipc_usrreq.c uipc_send/uipc_rcvd adjust the sender's high
        // water as the peer queue changes. Only the filter takes MIN
        // with peer receive space; send admission still uses the sender.
        const size_t space = s.broken || s.error ? s.space : std::min(s.space, s.peer_space);
        const size_t low = watermark > int64_t(s.space) ? s.space : std::max<int64_t>(s.send_low, watermark);
        return {int64_t(space), s.broken, s.broken || s.error || (space && space >= low),
                s.write_sequence, s.broken ? s.error : 0};
    }
    const auto low = std::clamp<int64_t>(watermark, 1, s.receive_high);
    return {int64_t(s.bytes), s.eof, s.eof || s.error || int64_t(s.queued_bytes) >= low,
            s.read_sequence, s.eof ? s.error : 0};
}
std::optional<KernelFiles::SocketEvent> KernelFiles::socket_event(const Kqueue::Note& note, bool writing) {
    if (note.socket_token->expired()) return {};
    if (auto local = note.socket_watch.local.lock()) {
        auto event = local_note(*local, writing, note.socket_watermark);
        if (note.socket_token->expired()) return {};
        return event;
    }
    if (auto host = note.socket_watch.transport.lock()) {
        // kern_event.c knote_fdclose. The descriptor alone owns its token
        // between registrations/scans (serialized by the IPC mutex). Do not
        // pin that identity while polling: dup2 may replace it even when a
        // different fd still owns this same transport.
        if (writing) {
            // As below, without the file table's lock: the thread that has it may be opening a file, and this one has
            // the kernel's.
            if (!note.socket_watch.udp && !host->usual_send_low()) return {};
            const auto s = host->state();
            int32_t capacity = 0;
            if (host->option(false, 0xffff, 0x1001, capacity) || note.socket_token->expired()) return {};
            return SocketEvent{s.writable ? capacity : 0, s.write_closed, s.writable, s.write_sequence, s.write_closed ? s.error : 0};
        }
        if (note.socket_watch.udp) {
            // filt_soread_common: an empty record wakes the default reader.
            // Keep option changes serialized with the receive high-water
            // query when the filter actually needs that upper bound.
            const bool edge = note.event.flags & 0x20; // EV_CLEAR, sys/event.h
            if (note.socket_watermark > 1)
                return socket_event(note.event.ident, note.socket_token->lock(), false, note.socket_watermark, edge);
            const auto s = host->state(1, edge ? HostSocket::Interest::ReadEdge : HostSocket::Interest::Read);
            if (note.socket_token->expired()) return {};
            return SocketEvent{s.bytes, s.read_closed, s.readable, s.read_sequence, s.read_closed ? s.error : 0};
        }
        const auto s = host->tcp_read_note(note.socket_watermark);
        if (note.socket_token->expired()) return {};
        if (s.queued_connections >= 0)
            return SocketEvent{s.queued_connections, false, s.readable, s.read_sequence, s.error};
        // filt_soread_common tests SS_CANTRCVMORE (including a local
        // SHUT_RD), not just a FIN from the peer.
        return SocketEvent{s.bytes, s.read_closed, s.readable, s.read_sequence, s.read_closed ? s.error : 0};
    }
    return socket_event(note.event.ident, note.socket_token->lock(), writing, note.socket_watermark);
}
std::optional<KernelFiles::SocketEvent> KernelFiles::socket_event(uint64_t fd,
        const std::shared_ptr<uint8_t>& token, bool writing, int64_t watermark, bool edge) {
    IpcMutex::DescriptorLock lock(mutex_);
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
    if (socket.local) return local_note(*socket.local, writing, watermark);
    if (socket.name) { // filt_soread_common of SO_ACCEPTCONN; filt_sowrite_common wants a connection
        const auto count = int64_t(socket.name->queue.size());
        return SocketEvent{writing ? socket.buffer_bytes[0] : count, false, !writing && count, socket.name->sequence, 0};
    }
    // filt_soread_common: a NOTE_LOWAT can raise, never lower, sb_lowat.
    if (!writing && socket.protocol == 6)
        watermark = std::clamp<int64_t>(watermark, socket.tcp_low[1], socket.buffer_bytes[1]);
    const auto state = socket.mp ? socket.mp->state() :
        socket.host->state(!writing && socket.protocol == 6 ? int32_t(watermark) : 1,
                           writing ? HostSocket::Interest::Both :
                           edge ? HostSocket::Interest::ReadEdge : HostSocket::Interest::Read);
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
    return SocketEvent{bytes, state.read_closed, ready, state.read_sequence, state.read_closed ? state.error : 0};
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

std::optional<int> KernelFiles::interface_option_call(Cpu& c, Socket& socket, HostSocket* host, bool set) {
    auto& memory = c.proc.mem;
    SocketOption call{socket.domain, socket.type, set, int(c.x(1)), int(c.x(2)), uint32_t(c.x(4)), {}, {}};
    if (call.set) {
        if (!c.x(3) && call.size) return 14; // setsockopt
        call.read = [&](void* to, size_t size) { return memory.read(c.x(3), to, size); };
    } else {
        call.size = 0; // getsockopt
        if (c.x(3)) {
            const auto size = memory.load<uint32_t>(c.x(4));
            if (!size) return 14;
            call.size = *size;
        }
    }
    const int error = interface_option(socket.interface_options, call, host, c.proc.opts.network);
    if (error == kOtherOption) return std::nullopt;
    if (error || call.set) return error;
    const uint32_t copied = std::min(call.size, uint32_t(call.out.size())); // sooptcopyout
    if (copied && !memory.write(c.x(3), call.out.data(), copied)) return 14;
    return memory.store<uint32_t>(c.x(4), copied) ? 0 : 14;
}

bool KernelFiles::network_call(Cpu& c, int64_t syscall, std::unique_lock<std::mutex>& lock,
                               std::optional<uint32_t> accept_capacity, bool message_batch, const SocketWrite* input) {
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
    // The Windows event service wakes this condition; no sleeping/polling in
    // a blocking socket operation, and the fd-table lock is released to wait.
    std::shared_ptr<uint8_t> active_wait;
    auto wait = [&](const auto& ready, std::chrono::steady_clock::time_point deadline) {
        // xnu-10002.81.5 sys_socket.c soo_drain wakes both sockbufs and
        // so_timeo. uipc_socket2.c sbwait reports EBADF, whereas accept
        // and connectit[x] in uipc_syscalls.c report ECONNABORTED.
        const int drained = syscall == 30 || syscall == 404 || syscall == 98 || syscall == 409 || syscall == 447 ? 53 : 9;
        while (!ready()) {
            if (socket.draining) return drained;
            const auto generation = readiness_generation_;
            if (!active_wait) active_wait = register_socket_wait(found->second);
            const int slept = sleep(c, file_locks_changed_, lock, deadline,
                                    [&] { return socket.draining || generation != readiness_generation_; });
            if (socket.draining) return drained;
            if (slept) return slept;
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
        // sonewconn: the protocol attach of the new socket allocates its PCBs.
        attach_internet_pcb(*child->socket);
        child->socket->options = socket.options & ~0x2u; // sonewconn copies so_options without SO_ACCEPTCONN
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
        std::vector<uint8_t> first_write;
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
            if (mp && (c.x(4) || (c.x(3) & ~6ull))) return unsupported("connectx with data");
            if (!mp && c.x(4) && (!c.x(6) || uint32_t(c.x(5)) - 1 >= 1024)) return fail(22);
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
                const auto route = attached_route(bytes, 0, c.proc.opts.network);
                // in_pcbladdr / in6_pcbladdr without a network: only lo0 has a route.
                if (!c.proc.opts.network && !route) return reject(bytes[1] == 2 ? 51 : 65);
                if (endpoints->interface_index) {
                    uint32_t last = 0;
                    for (const auto& i : attached_interfaces(c.proc.opts.network)) last = std::max(last, i.index);
                    if (endpoints->interface_index > last) return reject(6);
                    if (!route || route->index != endpoints->interface_index) return unsupported("MPTCP interface handover");
                }
                ensure_network(c.proc);
                int error = 0;
                host = network_->open(bytes[1], 1, error, c.proc.euid());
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
                const auto route = attached_route(probe, 0, c.proc.opts.network);
                if (!route) return fail(65);
                if (route->index != endpoints->interface_index) return unsupported("connectx through a secondary interface");
            }
            if (!mp && c.x(4)) {
                std::vector<GuestIoVec> vectors(uint32_t(c.x(5)));
                if (!memory.read(c.x(4), vectors.data(), vectors.size() * sizeof(GuestIoVec))) return fail(14);
                for (const auto& v : vectors) {
                    if (v.size > uint64_t(INT32_MAX) - first_write.size()) return fail(22);
                    const size_t at = first_write.size();
                    first_write.resize(at + size_t(v.size));
                    if (v.size && !memory.read(v.address, &first_write[at], size_t(v.size))) return fail(14);
                }
            }
        }
        // uipc_socket.c soconnectxlocked, PR_PRECONN_WRITE: with CONNECT_RESUME_ON_READ_WRITE
        // or data, connectx returns before the handshake and the first write goes with it.
        // Here the handshake starts at once and the data follows it.
        const bool early = syscall == 447 && !mp && socket.protocol == 6 && ((c.x(3) & 1) || !first_write.empty());
        if (!mp) {
            if (int e = address(target, target_size, bytes)) return fail(e);
        }
        socket.update_owner(c.proc);
        if (syscall != 104 && socket.protocol == 6 && !mp)
            if (const auto limit = socket.other_options.find({6, 0x20}); limit != socket.other_options.end() && limit->second > 0)
                host->connection_timeout(limit->second);
        int error = syscall == 104 ? host->bind(bytes) : host->connect(bytes, early);
        size_t written = 0;
        if (!error && !first_write.empty()) {
            error = host->send(first_write, 0, {}, written);
            if (!error && early && host->state().connecting) error = 36; // connectitx: the data has triggered the connection
        }
        const bool named = !error || error == 36;
        if (error < 0) return unsupported("SO_REUSEPORT shared binding");
        if (syscall == 104 && !error) {
            socket.bound = true;
            // in_pcbbind / in6_pcbbind: a zero port is chosen for the user.
            socket.anonymous_port = bytes.size() >= 4 && !bytes[2] && !bytes[3];
            const size_t begin = bytes[1] == 30 ? 8 : 4, end = bytes[1] == 30 ? 24 : 8;
            socket.any_local_address = bytes.size() < end || std::all_of(bytes.begin() + begin, bytes.begin() + end,
                                                                         [](uint8_t v) { return !v; });
        }
        if (syscall != 104 && (!error || error == 36) && (socket.protocol == 6 || socket.protocol == 17) && !mp) {
            // tcp_connect / udp_connect: in_pcbconnect binds an unbound PCB
            // to an anonymous port first and marks an unspecified local
            // address INP_INADDR_ANY. in6_pcbconnect (a non-mapped IPv6
            // peer) binds through in6_pcbsetport and sets no INADDR_ANY.
            const bool mapped = bytes.size() >= 24 && bytes[1] == 30 &&
                std::all_of(bytes.begin() + 8, bytes.begin() + 18, [](uint8_t v) { return !v; }) &&
                bytes[18] == 0xff && bytes[19] == 0xff;
            if (!socket.bound) socket.anonymous_port = true;
            if ((bytes[1] == 2 || mapped) && (!socket.bound || socket.any_local_address)) socket.unspecified_local = true;
            socket.foreign = bytes;
        }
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
            const auto route = attached_route(remote, 0, c.proc.opts.network);
            const size_t begin = remote[1] == 2 ? 4 : 8, end = remote[1] == 2 ? 8 : 24;
            if (!host->name(false, local) && local.size() >= end && route && route->source.size() >= end &&
                std::all_of(local.begin() + begin, local.begin() + end, [](uint8_t b) { return !b; }))
                std::copy(route->source.begin() + begin, route->source.begin() + end, local.begin() + begin); // chosen, not yet visible
            if (auto owner = socket.necp->owner.lock(); owner && owner->connect_socket(&socket, local, remote, route ? route->index : 0))
                network_->wake();
        }
        const auto cid = mp && (!error || error == 36) ? mp->connection : 0;
        if (error == 36 && !(file->flags & 4)) {
            // connectit sleeps without a limit: SO_SNDTIMEO is not looked at.
            error = wait([&] { return !host->state().connecting; }, std::chrono::steady_clock::time_point::max());
            if (error == wait_aborted) error = 4; // connect_nocancel, connectx_nocancel: never again by itself
            if (!error) error = mp ? mp->take_error() : host->take_error();
        }
        if (mp) {
            if (!cid) { mp->connection = mp->subflags = 0; mp->flow.reset(); socket.necp.reset(); }
            if (c.x(6) && !memory.store<uint64_t>(c.x(6), 0) && !error) error = 14;
            if (c.x(7) && !memory.store<uint32_t>(c.x(7), cid) && !error) error = 14;
        }
        if (!mp && syscall == 447) {
            // connectx copies both out on errors too. tcp_usr_connectx_common and udp_connectx
            // call the one connection 1 once it is under way, else it stays SAE_CONNID_ANY.
            if (c.x(6) && !memory.store<uint64_t>(c.x(6), written) && !error) error = 14;
            if (c.x(7) && !memory.store<uint32_t>(c.x(7), named ? 1u : 0u) && !error) error = 14;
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
        const auto interest = socket.protocol == 17 ? HostSocket::Interest::Read : HostSocket::Interest::Both;
        return memory.store<int32_t>(c.x(2), host ? int32_t(host->state(1, interest).bytes) : 0) ? done() : fail(14);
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
        const auto route = !mp && state.connected ? attached_route(remote, 0, c.proc.opts.network) : std::nullopt;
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
        if (level == 58 && socket.protocol == 58) { // icmp6_dgram_ctloutput: ICMP6_FILTER alone
            if (name != 18) return fail(1);
            auto filter = host->icmp6_filter();
            if (set) {
                const auto size = uint32_t(c.x(4));
                if (size && size != sizeof filter) return fail(40);
                if (!size) filter.fill(~0u);
                else if (!memory.read(c.x(3), filter.data(), sizeof filter)) return fail(14);
                host->icmp6_filter(filter);
                return done();
            }
            const auto size = memory.load<uint32_t>(c.x(4));
            if (!size) return fail(14);
            const uint32_t copied = std::min<uint32_t>(*size, sizeof filter);
            if (copied && !memory.write(c.x(3), filter.data(), copied)) return fail(14);
            return memory.store<uint32_t>(c.x(4), copied) ? done() : fail(14);
        }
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
        if (!mp)
            if (const auto result = interface_option_call(c, socket, host.get(), set)) {
                if (*result < 0) return unsupported(std::string(set ? "setsockopt" : "getsockopt") + " level/name " +
                                                    std::to_string(level) + "/" + std::to_string(name));
                return *result ? fail(*result) : done();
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
        else if (!set && level == 0xffff && name == 0x1020) {
            value = 0;
            if (host) error = host->next_read_size(value);
        }
        else if (!set && level == 0xffff && name == 0x1024) value = host ? int32_t(host->tcp().in_flight) : 0; // SO_NWRITE
        else if (mp) {
            error = mp->option(level, name, value, set);
            if (error < 0 && name == 0x213 && value == 2) return unsupported("MPTCP aggregate");
            if (error < 0) return unsupported("MPTCP option " + std::to_string(level) + "/" + std::to_string(name));
        } else if (set && socket.protocol == 17 && level == 0xffff && (name == 0x1001 || name == 0x1002) &&
                   (value < 1 || value > socket_abi::max_reservation)) {
            error = value < 1 ? 22 : 55; // sosetoptlock EINVAL, sbreserve ENOBUFS
        } else if (level == 0xffff && (name == 1 || name == 0x40 || name == 0x100 || name == 0x2000 || name == 0x4000 || name == 0x8000 ||
                                       name == 0x400 || name == 0x800 || name == 0x40000 || (name == 8 && socket.protocol != 6) ||
                                       (name == 0x20 && socket.protocol == 6))) {
            // Bits of so_options for every kind of socket: SO_DEBUG, SO_USELOOPBACK,
            // SO_OOBINLINE, SO_DONTTRUNC, SO_WANTMORE, SO_WANTOOBFLAG and the
            // SO_TIMESTAMP kinds (recvmsg below); Winsock refuses SO_KEEPALIVE for a
            // datagram and SO_BROADCAST for a stream.
            if (!set) value = int32_t(socket.options & uint32_t(name));
            else {
                if (name == 0x100 && socket.protocol == 6) error = host->inline_urgent(value != 0);
                if (!error) socket.options = value ? socket.options | uint32_t(name) : socket.options & ~uint32_t(name);
            }
        } else if (level == 6 && name == 0x105 && socket.protocol == 6) {
            // tcp_ctloutput TCP_FASTOPEN: for a listening socket alone. Windows negotiates
            // fast open for a listener by itself, or not; the client falls back to a plain handshake.
            const bool listening = host->listening();
            if (set) error = value < 0 || value > 1 || !listening ? 22 : 0;
            else error = listening ? 0 : 45;
            if (!error) {
                auto& kept = socket.other_options[{level, name}];
                if (set) kept = value;
                else value = kept;
            }
        } else error = host->option(set, level, name, value);
        if (socket.protocol == 17 && level == 0xffff && (name == 0x1001 || name == 0x1002)) {
            // sosetoptlock / sogetoptlock SO_SNDBUF / SO_RCVBUF: the guest
            // sockbuf (sbreserve, SB_USRSIZE) is what the guest reads back.
            const size_t side = name == 0x1002;
            if (set && !error) {
                socket.buffer_bytes[side] = value;
                socket.tcp_user_size[side] = true;
            }
            if (!set && !error) value = socket.buffer_bytes[side];
        }
        if (!error && set) {
            // What the guest PCB keeps (socketinfo reads it): so_options bits,
            // TF_NODELAY, inp_ip_ttl / inp_ip_tos, IPV6_V6ONLY, IPV6_UNICAST_HOPS
            // and TCP_KEEPALIVE.
            if (level == 0xffff && (name == 4 || name == 8 || name == 0x10 || name == 0x20 || name == 0x200))
                socket.options = value ? socket.options | uint32_t(name) : socket.options & ~uint32_t(name);
            if (level == 6 && name == 1) socket.no_delay = value != 0;
            if (level == 0 && name == 4) socket.ttl = uint8_t(value);
            if (level == 0 && name == 3) socket.tos = uint8_t(value);
            if (level == 0 && name == 28) socket.dont_fragment = value != 0;
            if ((level == 41 && (name == 27 || name == 4)) || (level == 6 && name == 0x10))
                socket.other_options[{level, name}] = value;
        }
        // ip_ctloutput reads the PCB fields: Windows does not return them as set.
        if (!error && !set && level == 0 && socket.domain == 2) {
            if (name == 3) value = socket.tos;
            if (name == 4) value = socket.ttl;
            if (name == 28) value = socket.dont_fragment;
        }
        if (error < 0 && hint_socket_option(level, name)) {
            auto& kept = socket.other_options[{level, name}];
            if (set) kept = value;
            else value = kept;
            error = 0;
        }
        if (error < 0) error = missing_socket_option(set, socket.domain, socket.protocol, level, name);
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
    const bool readv = syscall == 120 || syscall == 411;
    const bool read = syscall == 3 || syscall == 396 || readv;
    if (!(send || receive || input || read)) return false;
    const bool writing = send || input;
    if (writing && socket.protocol == 6 && socket.tcp_low[0] != std::min(2048, socket.buffer_bytes[0]))
        return unsupported("TCP send admission with a nondefault SO_SNDLOWAT");
    // sys_generic.c readv_uio/writev_uio, user64_iovec: copy the vector
    // descriptors once; one UDP vector list is still one datagram.
    std::vector<GuestIoVec> vectors;
    if (readv || message) {
        const int32_t n = message ? message->vector_count : int32_t(c.x(2));
        if (n <= 0 || n > 1024) return fail(22);
        vectors.resize(n);
        if (!memory.read(message ? message->vectors : c.x(1), vectors.data(), vectors.size() * sizeof(GuestIoVec))) return fail(14);
    } else if (!input) vectors.push_back({c.x(1), c.x(2)});
    uint64_t count = input ? input->size : 0;
    for (auto v : vectors) {
        if (v.size > INT32_MAX - count) return fail(22);
        count += v.size;
        if (!memory.check(v.address, v.size, writing ? kProtRead : kProtWrite)) return fail(14);
    }
    const int flags = message ? int(c.x(2)) : send || receive ? int(c.x(3)) : 0;
    const uint64_t name = message ? message->name : c.x(4);
    if (mp && writing && ((flags & 8) || (sendmsg && message->control && message->control_size)))
        return fail(22); // mptcp_usr_sosend: MSG_EOR or ancillary data
    if (sendmsg && message->control) {
        // xnu-10002.81.5 uipc_syscalls.c sendit/sockargs: LP64 reserves
        // twice the payload plus one cmsghdr in a single MCLBYTES cluster.
        // sendit_x skips empty controls on connected atomic datagrams.
        constexpr uint32_t max_control = 12 + (socket_abi::cluster_bytes - 12) / 2;
        if (message->control_size > max_control || (message->control_size < 12 &&
            !(message_batch && !message->control_size && socket.type == 2 && host->state().connected)))
            return fail(22);
    }
    if (sendmsg && message->control && message->control_size) {
        // Ancillary data that only marks the packets: SO_TRAFFIC_CLASS, SO_NET_SERVICE_TYPE, IP_TOS, IPV6_TCLASS.
        std::vector<uint8_t> control(message->control_size);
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
    // sendto, sendmsg, recvfrom, recvmsg: MSG_SKIPCFIL is not for applications. sosend:
    // MSG_OOB is for streams, MSG_EOR for records. Every other bit is not looked at.
    if (flags & 0x40000) return fail(1);
    if (writing && (flags & 1) && socket.type != 1) return fail(102);
    if (writing && (flags & 8) && socket.type == 1) return fail(22);
    const int transport_flags = flags & (writing ? 0x85 : 0x83);
    const bool at_once = (file->flags & 4) || (flags & 0x80) || (!writing && (flags & 0x20000)); // SS_NBIO, MSG_DONTWAIT, MSG_NBIO
    // soreceive: MSG_WAITALL and MSG_WAITSTREAM go on until the request is full.
    const bool wait_all = !writing && socket.protocol == 6 && (flags & 0x240) && !(flags & 0x83);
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
    std::vector<uint8_t> peer;
    if (send && name) {
        if (int e = address(name, message ? message->name_size : uint32_t(c.x(5)), peer)) return fail(e);
    }
    if (receive && !message && name && !memory.load<uint32_t>(c.x(5))) return fail(14);
    // xnu-10002.81.5 uipc_socket.c sosend calls sosendcheck before uiomove.
    // MPTCP has already checked the multipath endpoint above.
    if (input && !mp) {
        const int error = host->write_check();
        if (error == 32 && !socket.no_sigpipe) return broken_pipe(c, lock);
        if (error) return fail(error);
        if (socket.type == 2 && count > uint32_t(socket.buffer_bytes[0])) return fail(40);
    }
    if (input) for (auto v : input->vectors)
        if (v.size && !memory.check(v.address, v.size, kProtRead)) return fail(14);
    // Copy input once: another guest may unmap/change the original buffer while
    // this call sleeps. Receive storage likewise never holds a guest pointer.
    std::vector<uint8_t> data(size_t(count), 0);
    size_t offset = 0;
    if (input && !input->copy(c, data.data())) return fail(14);
    if (writing) for (auto v : vectors) {
        if (v.size && !memory.read(v.address, data.data() + offset, v.size)) return fail(14);
        offset += v.size;
    }
    socket.update_owner(c.proc);
    if (writing && socket.protocol == 17 && !peer.empty())
        choose_multicast_interface(socket.interface_options, socket.domain, peer, *host, c.proc.opts.network);
    const auto until = deadline(writing);
    size_t transferred = 0;
    int error = 0;
    bool truncated = false;
    std::vector<uint8_t> control;
    auto read_target = [&]() -> int32_t {
        // uipc_socket.c so_should_wait: MSG_DONTWAIT bypasses the low-water
        // wait, O_NONBLOCK reports EWOULDBLOCK instead of sleeping.
        if (writing || socket.protocol != 6 || (flags & 0x81) || !count) return 1;
        // MSG_WAITALL of what fits the receive buffer waits for all of it first.
        if ((flags & 0x40) && count - transferred <= uint64_t(socket.buffer_bytes[1])) return int32_t(count - transferred);
        return std::min(int32_t(count - transferred), socket.tcp_low[1]);
    };
    for (;;) {
        const auto target = read_target();
        if (target > 1) {
            const auto state = host->state(target);
            if (state.connected && !state.readable) {
                if (at_once) { if (transferred) break; return fail(35); }
                error = wait([&] { return host->state(read_target()).readable; }, until);
                if (error && !transferred) return fail(error);
                if (error) { error = 0; break; } // a signal or the time limit after some data: a short count
                continue;
            }
        }
        size_t part = 0;
        error = writing ? host->send(std::span(data).subspan(transferred), transport_flags, peer, part)
                        : host->receive(std::span(data).subspan(transferred), transport_flags, peer, part, &truncated,
                                        recvmsg && message->control && message->control_size ? &control : nullptr);
        if (!error) {
            transferred += part;
            // sosend of a blocking stream and MSG_WAITALL go on with the rest.
            const bool more = transferred < count && part && !at_once && (writing ? socket.protocol == 6 && !mp : wait_all);
            if (!more) break;
            continue;
        }
        if (!input && transferred && error > 0 && error != 35) { error = 0; break; } // reported by the next call
        if (error != 35) break;
        if (at_once) { if (transferred) error = 0; break; }
        error = wait([&] {
            const auto interest = !writing && socket.protocol == 17 ? HostSocket::Interest::Read : HostSocket::Interest::Both;
            const auto state = host->state(read_target(), interest);
            return writing ? state.writable : state.readable;
        }, until);
        if (error) {
            // sys_generic.c fp_writev: a drain (EBADF) is not a short write.
            if (transferred && (!input || error == 35 || error == 4 || error == wait_aborted)) error = 0;
            break;
        }
    }
    if (writing && !error && (flags & 0x100) && socket.protocol == 6 && !mp && transferred == count) host->shutdown(1); // MSG_EOF
    if (error < 0) return unsupported("send/receive flags " + std::to_string(flags));
    if (c.proc.opts.trace_network) std::fprintf(stderr,"[network] %s fd=%llu requested=%llu bytes=%zu error=%d\n",
        writing?"send":"receive",(unsigned long long)c.x(0),(unsigned long long)count,transferred,error);
    if (mp && !error) {
        if (writing) { mp->send_sequence += uint32_t(transferred); mp->sent += transferred; }
        else if (!(flags & 2)) mp->received += transferred; // exclude MSG_PEEK
    }
    if (error == 32 && !socket.no_sigpipe && !(flags & no_signal)) return broken_pipe(c, lock);
    if (error) return fail(error);
    if (writing && socket.protocol == 17 && !socket.bound && !socket.anonymous_port && !peer.empty()) {
        // udp_output to an address from an unbound PCB: in_pcbconnect for
        // that datagram (INP_ANONPORT, INP_INADDR_ANY), kept after the
        // disconnect; udp6_output: in6_pcbsetport (INP_ANONPORT).
        socket.anonymous_port = true;
        if (peer[1] == 2) socket.unspecified_local = true;
    }
    if (!writing) {
        size_t copied = 0;
        for (auto v : vectors) {
            const size_t bytes = std::min<size_t>(v.size, transferred - copied);
            if (bytes && !memory.write(v.address, data.data() + copied, bytes)) return fail(14);
            copied += bytes;
        }
    }
    if (recvmsg && message->control && message->control_size && socket.type == 2 && (socket.options & 0x40c00)) {
        // ip_savecontrol / ip6_savecontrol_v4 put the time first: SCM_TIMESTAMP (a user64
        // timeval), SCM_TIMESTAMP_MONOTONIC and SCM_TIMESTAMP_CONTINUOUS. The time is that of
        // this call; Windows does not keep that of the arrival.
        std::vector<uint8_t> stamps;
        const auto stamp = [&](uint32_t type, const void* value, uint32_t size) {
            const uint32_t head[3] = {12 + size, 0xffff, type};
            const auto* bytes = reinterpret_cast<const uint8_t*>(head);
            stamps.insert(stamps.end(), bytes, bytes + 12);
            stamps.insert(stamps.end(), static_cast<const uint8_t*>(value), static_cast<const uint8_t*>(value) + size);
        };
        if (socket.options & 0x400) {
            const auto now = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
            const int64_t time[2] = {now / 1000000, now % 1000000};
            stamp(2, time, sizeof time);
        }
        const uint64_t ticks = c.GetCNTPCT();
        if (socket.options & 0x800) stamp(4, &ticks, sizeof ticks);
        if (socket.options & 0x40000) stamp(7, &ticks, sizeof ticks);
        control.insert(control.begin(), stamps.begin(), stamps.end());
    }
    if (recvmsg) {
        // uipc_syscalls.c recvit/copyout_sa: truncate the copy, report
        // the full address length. A null msg_name skips copyout_sa.
        if (message->name && message->name_size) {
            const auto copied = std::min<size_t>(message->name_size, peer.size());
            if (copied && !memory.write(message->name, peer.data(), copied)) return fail(14);
            message->name_size = uint32_t(peer.size());
        }
        // recvmsg_nocancel seeds msg_flags with the call flags; soreceive
        // ORs in the result. The batch loop injects its own MSG_DONTWAIT.
        message->flags = (message_batch ? 0 : flags) | (truncated ? 0x10 : 0);
        // xnu-10002.81.5 bsd/kern/uipc_syscalls.c recvit skips
        // copyout_control (including its length update) for a null pointer.
        // The copy loop runs only while len > 0. MSG_CTRUNC is set when
        // a record is partially copied, including a cut inside its padding.
        if (message->control) {
            const uint32_t copied = std::min(message->control_size, uint32_t(control.size()));
            if (copied < control.size()) {
                // Only walk the host-generated CMSG_ALIGN records on short reads.
                for (uint32_t at = 0; at < copied;) {
                    uint32_t length;
                    std::memcpy(&length, control.data() + at, sizeof length);
                    at += (length + 3u) & ~3u;
                    if (at > copied) message->flags |= 0x20; // MSG_CTRUNC
                }
            }
            if (copied && !memory.write(message->control, control.data(), copied)) return fail(14);
            message->control_size = copied;
        }
        if (!memory.store(c.x(1), *message)) return fail(14);
    } else if (receive && name) if (int e = copy_address(name, c.x(5), peer)) return fail(e);
    return done(transferred);
}
}
