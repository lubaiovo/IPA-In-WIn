// xnu-10002.81.5 bsd/net/rtsock.c route_output, raw_usrreq.c raw_input.
#include "kernel_files.h"
#include "guest_process.h"
#include "network_interfaces.h"
#include <algorithm>
#include <cstring>
#include <optional>
#include <stdexcept>

namespace ipa {
namespace {
// net/route.h rt_msghdr (not rt_msghdr2); sys/errno.h below.
struct Header {
    uint16_t length;
    uint8_t version, type;
    uint16_t index, pad;
    uint32_t flags, addrs, pid, seq, error, use, inits, metrics[14];
};
static_assert(sizeof(Header) == 92);
using Bytes = std::vector<uint8_t>;

int route_output(Process& process, Header& h, Bytes& message, bool privileged, bool loop,
                 bool& silent, int& protocol) {
    if (h.version != 5) return 43; // EPROTONOSUPPORT
    if (h.type == 0x11) { // route_private.h RTM_GET_SILENT
        if (!loop) return 22;
        silent = true;
        h.type = 4;
    }
    // socreate_internal sets SS_PRIV at creation via suser, not at write.
    if (h.type != 4 && !privileged) return 1; // route_output: EPERM before stamping pid
    h.pid = process.pid;
    // rt_xaddrs: a zero length terminates *all* parsing with sa_zero,
    // unlike ROUNDUP32(0) in the output. Missing trailing slots are allowed.
    std::array<std::span<uint8_t>, 8> sa{};
    uint8_t zero[16]{16, 2};
    size_t at = sizeof h;
    for (unsigned i = 0; i < sa.size() && at < message.size(); ++i) {
        if (!(h.addrs & (1u << i))) continue;
        const size_t n = message[at];
        if (!n) { sa[i] = zero; break; }
        if (n < 2 || n > 128 || n > message.size() - at) return 22;
        sa[i] = std::span(message).subspan(at, n);
        at += (n + 3) & ~size_t(3);
    }
    auto dst = sa[0];
    if (dst.empty() || dst[1] >= 41 || (!sa[1].empty() && sa[1][1] >= 41)) return 22;
    for (auto a : {dst, sa[1]}) {
        if (a.empty()) continue;
        if ((a[1] == 2 && a.size() < 8) || (a[1] == 30 && a.size() < 28)) return 22;
        if (a.data() == dst.data() && a[1] == 2 && a.size() != 16) protocol = 2;
    }
    if (!sa[3].empty()) throw std::runtime_error("RTAX_GENMASK rn_addmask");
    if ((h.flags & 0x1000000) && dst[1] != 2 && dst[1] != 30) return 22;
    uint32_t scope = (h.flags & 0x1000000) ? h.index : 0; // RTF_IFSCOPE
    // No management or INTCOPROC interfaces are projected by this device.
    if (h.flags & 0x8000000) return 22; // RTF_PROXY
    for (auto a : {dst, sa[1]}) if (a.size() == 16 && a[1] == 2)
        std::fill_n(a.begin() + 8, 4, uint8_t(0)); // in_private.h sin_scope_id
    if (dst[1] == 30) {
        // netinet6/in6.h IN6_IS_SCOPE_EMBED, route.c sa_copy.
        uint32_t id;
        std::memcpy(&id, dst.data()+24, 4);
        const bool embedded = (dst[8] == 0xfe && (dst[9] & 0xc0) == 0x80) ||
            (dst[8] == 0xff && ((dst[9] & 15) == 1 || (dst[9] & 15) == 2) && (dst[9] & 0xf0) != 0x30);
        if (embedded && !id) {
            id = (dst[10] << 8) | dst[11];
            std::memcpy(dst.data()+24, &id, 4);
            dst[10] = dst[11] = 0;
        }
        if (!scope) scope = id;
    }
    if (h.type != 4) throw std::runtime_error("privileged route_output type " + std::to_string(h.type));
    if (dst[1] != 2 && dst[1] != 30) return 47; // no rt_tables[af]
    if (!process.opts.network) return 3; // ESRCH: same empty namespace as NET_RT_DUMP
    NetworkRouteQuery query{dst, sa[2], scope, (h.addrs & 0x30) != 0};
    auto row = network_route_list(dst[1], false, false, &query);
    if (row.empty()) return 3;
    protocol = dst[1];
    // route_output report/rt_msg2 copies the request header first. GET reads
    // rt_getmetrics (not rt_setmetrics); seq, use and inits remain the caller's.
    Header selected;
    std::memcpy(&selected, row.data(), sizeof selected);
    h.index = selected.index;
    h.flags = selected.flags | 0x40; // RTF_DONE
    h.addrs = selected.addrs;
    std::copy_n(selected.metrics, 14, h.metrics);
    for (unsigned i : {6u, 7u}) if (!sa[i].empty()) { // untouched AUTHOR/BRD
        h.addrs |= 1u << i;
        row.insert(row.end(), sa[i].begin(), sa[i].end());
        row.resize((row.size()+3) & ~size_t(3));
    }
    h.length = uint16_t(row.size());
    message = std::move(row);
    return 0;
}
}

bool KernelFiles::route_socket_call(Cpu& c, int64_t call, std::unique_lock<std::mutex>& lock) {
    const bool send = call == 133 || call == 413, recv = call == 29 || call == 403;
    const bool writing = send || call == 4 || call == 397;
    const bool recvmsg = call == 27 || call == 401;
    if (!writing && !recv && !recvmsg && call != 3 && call != 396 && call != 54) return false;
    const auto it = descriptors_.find(int(c.x(0)));
    if (it == descriptors_.end() || !it->second.file->socket || it->second.file->socket->domain != 17) return false;
    auto file = it->second.file;
    auto& socket = *file->socket;
    auto& mem = c.proc.mem;
    auto fail = [&](int e) { c.set_x(0,e); c.set_pstate(c.pstate() | (1u<<29)); return true; };
    auto done = [&](size_t n) { c.set_x(0,n); c.set_pstate(c.pstate() & ~(1u<<29)); return true; };
    auto missing = [&](const std::string& s) { c.fault("PF_ROUTE " + s, c.pc()-4, 0); return true; };
    const uint8_t src[] = {2,17}; // rtsock.c route_src
    auto queued = [&](const Socket& s) { return s.route_bytes + sizeof src * s.control_replies.size(); };
    if (call == 54) {
        if (c.x(1) != 0x4004667f) return false; // sys_socket.c FIONREAD includes MT_SONAME
        return mem.store<uint32_t>(c.x(2), uint32_t(queued(socket))) ? done(0) : fail(14);
    }
    // uipc_syscalls.c recvmsg_nocancel, sys/socket.h user64_msghdr.
    struct Message {
        uint64_t name; uint32_t length, pad; uint64_t iov; int32_t n; uint32_t pad2;
        uint64_t control; uint32_t control_length; int32_t flags;
    };
    static_assert(sizeof(Message) == 48);
    struct Vector { uint64_t base, length; };
    std::optional<Message> msg;
    std::vector<Vector> vectors;
    size_t count = c.x(2);
    if (recvmsg) {
        msg = mem.load<Message>(c.x(1));
        if (!msg) return fail(14);
        if (msg->n <= 0 || msg->n > 1024) return fail(40);
        vectors.resize(msg->n);
        if (!mem.read(msg->iov, vectors.data(), vectors.size()*sizeof(Vector))) return fail(14);
        count = 0;
        for (auto v : vectors) {
            if (v.length > INT32_MAX - count) return fail(22);
            count += v.length;
        }
    }
    if (count > INT32_MAX) return fail(22);
    const int flags = recvmsg ? int(c.x(2)) : send || recv ? int(c.x(3)) : 0;
    if (flags & ~(writing ? 0x80 : 0xc2)) return missing("send/receive flags " + std::to_string(flags));
    if (writing) {
        if (it->second.guard_flags & 16) return missing("EXC_GUARD FD WRITE");
        if (send && c.x(4)) return missing("addressed sendto");
        if (count > size_t(socket.buffer_bytes[0])) return fail(40); // sosendcheck PR_ATOMIC: EMSGSIZE
        Bytes message(count);
        if (count && !mem.read(c.x(1), message.data(), count)) return fail(14);
        if (count < 8) return fail(55); // route_output m_pullup(sizeof(intptr_t))
        const bool loop = (socket.options & 0x40) != 0;
        bool silent = false, posted = false;
        int error = 22, protocol = 0;
        Header h{};
        // An invalid length jumps to flush with rtm == NULL: unmodified mbuf.
        if (count >= sizeof h) std::memcpy(&h, message.data(), sizeof h);
        if (count == h.length) {
            try { error = route_output(c.proc, h, message, !socket.uid, loop, silent, protocol); }
            catch (const std::exception& e) { return missing(e.what()); }
            if (error) h.error = error;
            std::memcpy(message.data(), &h, sizeof h);
        }
        // raw_input matches protocol and socket, not fd. RTM_GET_SILENT
        // instead returns sbappendaddr's error even for a failed lookup.
        if (silent) error = 0;
        for (const auto& weak : namespace_->route_listeners) {
            auto listener = weak.lock();
            if (!listener) continue;
            auto& dest = listener->socket;
            if (silent ? &*dest != &socket : ((!loop && &*dest == &socket) ||
                    (dest->route_protocol && dest->route_protocol != protocol))) continue;
            if (queued(*dest) + sizeof src + message.size() > size_t(dest->buffer_bytes[1])) {
                if (silent) error = 55; // uipc_socket2.c sbconcat_mbufs/sbappendaddr
                continue;
            }
            dest->control_replies.push_back(message);
            dest->route_bytes += uint32_t(message.size());
            ++dest->control_sequence;
            posted = true;
        }
        if (posted) {
            ++namespace_->route_generation;
            file_locks_changed_.notify_all();
            lock.unlock();
            c.proc.kernel.route_events_changed(c);
        }
        return error ? fail(error) : done(count);
    }
    // uipc_syscalls.c recvit, uipc_socket.c soreceive: PR_ADDR | PR_ATOMIC.
    const uint64_t name = msg ? msg->name : recv ? c.x(4) : 0;
    std::optional<uint32_t> room;
    if (name) {
        room = msg ? std::optional(msg->length) : mem.load<uint32_t>(c.x(5));
        if (!room) return fail(14);
    }
    auto& queue = socket.control_replies;
    if (queue.empty()) {
        if (!count) return done(0); // soreceive: before SS_NBIO
        if ((file->flags & 4) || (flags & 0x80)) return fail(35);
        const auto [sec, us] = socket.timeouts[1];
        int error = 0;
        if (!wait_ready([&] { return !queue.empty(); }, sec || us ? sec*1000000000 + us*1000 : -1, lock, error))
            return fail(error ? error : 35);
    }
    const auto& data = queue.front();
    const size_t n = std::min(count, data.size());
    if (msg) {
        size_t copied = 0;
        for (auto v : vectors) {
            const size_t part = std::min<size_t>(n - copied, v.length);
            if (part && !mem.write(v.base, data.data()+copied, part)) return fail(14);
            copied += part;
        }
        msg->flags = flags | (n < data.size() ? 0x10 : 0); // MSG_TRUNC
        if (msg->control) msg->control_length = 0;
    } else if (n && !mem.write(c.x(1), data.data(), n)) return fail(14);
    if (!(flags & 2)) { // MSG_PEEK retains even a truncated record
        socket.route_bytes -= uint32_t(data.size());
        queue.pop_front();
    }
    if (room) {
        // copyout_sa: return the untruncated length when room was nonzero.
        const auto size = std::min<uint32_t>(*room, sizeof src);
        if (size && mem.write(name, src, size)) *room = sizeof src;
        if (msg) msg->length = *room;
        else if (!mem.store(c.x(5), *room)) return fail(14);
    }
    if (msg && !mem.store(c.x(1), *msg)) return fail(14);
    return done(n);
}
}
