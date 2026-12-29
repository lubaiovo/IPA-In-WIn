#include "kernel_files.h"
#include "multipath.h"
#include "guest_process.h"
#include "kqueue.h"
#include <algorithm>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <utility>
#include <vector>

// select, pselect and poll. xnu-10002.81.5 bsd/kern/sys_generic.c.
namespace ipa {
namespace {
constexpr int16_t poll_in = 1, poll_pri = 2, poll_out = 4, poll_err = 8, poll_hup = 0x10, poll_nval = 0x20;
constexpr int16_t readable = poll_in | 0x40 /* POLLRDNORM */, writable = poll_out; // POLLWRNORM is POLLOUT
struct PollFd { int32_t fd; int16_t events, revents; };
constexpr int kqueue_pending = -2; // ready_events: readiness held by the kernel lock
// A wait containing a kqueue is not woken by kernel-side knote activation;
// it rescans at its deadline. Longer waits stop explicitly.
constexpr int64_t kqueue_wait_limit_ns = 100'000'000;
}

// poll(2) bits of a descriptor, or -1 for a kind without an implementation.
int KernelFiles::ready_events(int fd, const Process* poll_owner) const {
    const auto it = descriptors_.find(fd);
    if (it == descriptors_.end()) return poll_nval;
    auto& file = *it->second.file;
    if (file.pipe && file.pipe->fifo) {
        // poll(2) goes through filt_vnode_common, see pipe_event.
        return (file.pipe->used ? readable : 0) | (file.pipe->used < file.pipe->bytes.size() ? writable : 0);
    }
    if (file.node) return readable | writable; // vn_select: seltrue
    if (file.pipe) {
        const auto& p = *file.pipe;
        if (!(file.flags & 3)) return (p.used ? readable : 0) | (p.writer_open ? 0 : readable | poll_hup);
        if (!p.reader_open) return writable | poll_hup;
        return Pipe::max_capacity - p.used >= Pipe::atomic_write ? writable : 0;
    }
    // sys_socket.c soo_select, uipc_socket2.c sowriteable. A stream needs a
    // connection first; nothing can arrive without a network.
    if (file.socket) {
        // poll_nocancel registers filters via soo_kqfilter. soo_select and
        // subsequent readiness scans do not change the socket owner.
        if (poll_owner) file.socket->update_owner(*poll_owner);
        if (file.socket->domain == 32 || file.socket->domain == 17) return (file.socket->control_replies.empty()?0:readable) | writable;
        if (file.socket->local) {
            const auto s = file.socket->local->state();
            return (s.queued_bytes || s.eof || s.error ? readable : 0) | (s.error ? poll_err : 0) | (s.space || s.broken ? writable : 0) |
                (s.eof && s.broken ? poll_hup : 0);
        }
        if (file.socket->host || file.socket->mp) {
            const auto state = file.socket->mp ? file.socket->mp->state() :
                file.socket->host->state(file.socket->protocol == 6 ? file.socket->tcp_low[1] : 1);
            return (state.readable ? readable : 0) | (state.writable ? writable : 0) |
                   (state.error ? poll_err : 0) | (state.eof ? poll_hup : 0);
        }
        if (file.socket->name) return file.socket->name->queue.empty() ? 0 : readable;
        // net/rtsock.c rts_attach calls soisconnected, send queue empty.
        return file.socket->type == 2 ? writable : 0;
    }
    if (file.queue) return kqueue_pending;
    return -1;
}

int KernelFiles::wait_ready(Cpu& c, const std::function<int()>& scan, int64_t timeout_ns, std::unique_lock<std::mutex>& lock, int& error) {
    using Clock = std::chrono::steady_clock;
    const auto begin = Clock::now();
    for (;;) {
        const int found = scan();
        if (found || timeout_ns == 0) return found;
        auto deadline = Clock::time_point::max();
        if (timeout_ns > 0) {
            const auto left = std::chrono::nanoseconds(timeout_ns) - (Clock::now() - begin);
            if (left.count() <= 0) return 0;
            deadline = Clock::now() + left;
        }
        // Socket events, pipe I/O and close all advance this generation under
        // the descriptor lock. No lost wakeup and no fixed one-ms polling.
        const auto generation = readiness_generation_, routes = namespace_->route_generation;
        const int slept = sleep(c, file_locks_changed_, lock, deadline,
            [&] { return generation != readiness_generation_ || routes != namespace_->route_generation; });
        if (slept && slept != 35) { error = slept; return 0; }
    }
}

// fifo_select: soo_select on the socket of each end that is open. The end of the
// file, or a pipe nothing reads any more, is ready.
int KernelFiles::fifo_ready(const OpenFile& file) const {
    const auto& p = *file.pipe;
    int ready = 0;
    if ((file.flags & 3) != 1 && (p.used || !p.writer_open)) ready |= readable;
    if ((file.flags & 3) && (!p.reader_open || p.bytes.size() - p.used >= Pipe::atomic_write)) ready |= writable;
    return ready;
}

bool KernelFiles::poll_call(Cpu& c, int64_t syscall, std::unique_lock<std::mutex>& lock) {
    const auto fail = [&](int e) { c.set_x(0, e); c.set_pstate(c.pstate() | (1u << 29)); return true; };
    const auto done = [&](uint64_t v) { c.set_x(0, v); c.set_pstate(c.pstate() & ~(1u << 29)); return true; };
    const auto unsupported = [&](int fd) {
        c.fault("select or poll on descriptor " + std::to_string(fd) +
                (ready_events(fd) == kqueue_pending ? " (kqueue wait beyond 100 ms or unbounded)" : " (NECP or semaphore)"),
                c.pc() - 4, 0);
        return true;
    };
    auto& mem = c.proc.mem;
    const auto unsupported_send_low = [&](int fd, bool wants_write) {
        const auto it = descriptors_.find(fd);
        if (!wants_write || it == descriptors_.end() || !it->second.file->socket) return false;
        const auto& s = *it->second.file->socket;
        if (s.protocol != 6 || s.tcp_low[0] == std::min(2048, s.buffer_bytes[0])) return false;
        c.fault("TCP write readiness with a nondefault SO_SNDLOWAT is not implemented", c.pc()-4, 0);
        return true;
    };
    int error = 0, odd = -1;
    // xnu-10002.81.5 kern_event.c kqueue_select: FREAD only, readable while
    // kq_count is nonzero. The kernel lock precedes the fd table, so queue
    // counts are sampled with the table unlocked, before and after waiting.
    std::map<int, bool> queue_ready;
    const auto queue_state = [&](int fd, int state) {
        if (state != kqueue_pending) return state;
        const auto it = queue_ready.find(fd);
        return it != queue_ready.end() && it->second ? int(readable) : 0;
    };
    const auto sample_queues = [&] {
        std::vector<std::pair<int, std::shared_ptr<Kqueue>>> queues;
        for (const auto& entry : queue_ready) {
            const auto it = descriptors_.find(entry.first);
            queues.emplace_back(entry.first, it != descriptors_.end() ? it->second.file->queue : nullptr);
        }
        lock.unlock();
        for (const auto& [fd, queue] : queues) queue_ready[fd] = queue && c.proc.kernel.kqueue_stat(*queue).first > 0;
        lock.lock();
    };
    const auto wait_with_queues = [&](const std::function<int()>& scan, int64_t timeout) {
        if (queue_ready.empty()) return wait_ready(c, scan, timeout, lock, error);
        if (timeout < 0 || timeout > kqueue_wait_limit_ns) {
            odd = queue_ready.begin()->first;
            return 1;
        }
        sample_queues();
        int found = wait_ready(c, scan, timeout, lock, error);
        if (!found && !error && timeout) {
            sample_queues();
            found = scan();
        }
        return found;
    };
    if (syscall == 230 || syscall == 417) {
        const uint32_t count = uint32_t(c.x(1));
        if (count > nofile_limits_[0] && count > 1024) return fail(22);
        std::vector<PollFd> fds(count);
        if (count && !mem.read(c.x(0), fds.data(), count * sizeof(PollFd))) return fail(14);
        std::shared_ptr<uint8_t> poll_note;
        for (const auto& p : fds) {
            if (unsupported_send_low(p.fd, p.events & (writable | 0x100))) return true;
            constexpr int filters = readable | writable | poll_pri | poll_hup | 0x180; // RDBAND, WRBAND
            if (p.fd >= 0 && ready_events(p.fd, p.events & filters ? &c.proc : nullptr) == kqueue_pending)
                queue_ready.emplace(p.fd, false);
            if (p.fd < 0 || !(p.events & filters)) continue;
            const auto it = descriptors_.find(p.fd);
            if (it == descriptors_.end() || !it->second.file->socket) continue;
            const auto& endpoint = it->second.file->socket->control;
            if (!endpoint) continue;
            if (!poll_note) poll_note = std::make_shared<uint8_t>();
            if (p.events & (readable | poll_pri | poll_hup | 0x80))
                endpoint->watch(1, it->second.socket_token, poll_note);
            if (p.events & (writable | 0x100)) endpoint->watch(0, it->second.socket_token, poll_note);
        }
        const auto scan = [&] {
            int found = 0;
            for (auto& p : fds) {
                p.revents = 0;
                if (p.fd < 0) continue;
                const int state = queue_state(p.fd, ready_events(p.fd));
                if (state < 0) odd = p.fd;
                else p.revents = int16_t(state & (p.events | poll_err | poll_hup | poll_nval));
                found += p.revents != 0;
            }
            return odd >= 0 ? 1 : found;
        };
        const auto ms = int32_t(c.x(2));
        const int found = wait_with_queues(scan, ms < 0 ? -1 : int64_t(ms) * 1000000);
        if (odd >= 0) return unsupported(odd);
        if (error) return fail(4); // sys_generic.c: poll and select never restart
        return count && !mem.write(c.x(0), fds.data(), count * sizeof(PollFd)) ? fail(14) : done(found);
    }
    // select (93, 407) takes a timeval, pselect (394, 395) a timespec and a signal mask.
    const bool precise = syscall == 394 || syscall == 395;
    const auto limit = int32_t(c.x(0));
    if (limit < 0) return fail(22);
    const int count = std::min(limit, std::max(descriptor_capacity_.load(), 3));
    if (precise && c.x(5)) {
        c.fault("pselect with a signal mask is not implemented", c.pc() - 4, 0);
        return true;
    }
    int64_t timeout = -1;
    if (c.x(4)) {
        auto value = mem.load<std::array<int64_t, 2>>(c.x(4));
        if (!value) return fail(14);
        auto [seconds, part] = *value;
        if (!precise) part = int64_t(int32_t(part)) * 1000;
        if (seconds < 0 || part < 0 || part >= 1000000000) return fail(22);
        timeout = seconds > INT64_MAX / 2000000000 ? -1 : seconds * 1000000000 + part;
    }
    const size_t words = (size_t(count) + 31) / 32;
    std::array<std::vector<uint32_t>, 3> wanted, result;
    for (int set = 0; set < 3; ++set) {
        wanted[set].resize(words);
        if (c.x(1 + set) && words && !mem.read(c.x(1 + set), wanted[set].data(), words * 4)) return fail(14);
    }
    for (int fd = 0; fd < count; ++fd)
        if (unsupported_send_low(fd, wanted[1][fd / 32] & (1u << (fd % 32)))) return true;
    bool bad = false;
    for (int fd = 0; fd < count; ++fd)
        if (((wanted[0][fd / 32] | wanted[1][fd / 32] | wanted[2][fd / 32]) & (1u << (fd % 32))) &&
            ready_events(fd) == kqueue_pending) queue_ready.emplace(fd, false);
    const auto scan = [&] {
        int found = 0;
        for (auto& r : result) r.assign(words, 0);
        for (int fd = 0; fd < count; ++fd) {
            const uint32_t bit = 1u << (fd % 32);
            if (!((wanted[0][fd / 32] | wanted[1][fd / 32] | wanted[2][fd / 32]) & bit)) continue;
            int state = queue_state(fd, ready_events(fd));
            if (state < 0) { odd = fd; return 1; }
            if (const auto it = descriptors_.find(fd); it != descriptors_.end() && it->second.file->pipe && it->second.file->pipe->fifo)
                state = fifo_ready(*it->second.file);
            if (state & poll_nval) { bad = true; return 1; }
            const std::array<int, 3> bits{poll_in | poll_hup | poll_err, poll_out | poll_hup | poll_err, poll_pri};
            // sys_socket.c soo_select sets SB_SEL until readiness or sowakeup.
            const auto& socket = descriptors_.at(fd).file->socket;
            if (socket && socket->control) {
                for (int set = 0; set < 3; ++set)
                    if (wanted[set][fd / 32] & bit) socket->control->selected[set != 1] = !(state & bits[set]);
            }
            for (int set = 0; set < 3; ++set)
                if ((wanted[set][fd / 32] & bit) && (state & bits[set])) {
                    result[set][fd / 32] |= bit;
                    ++found;
                }
        }
        return found;
    };
    const int found = wait_with_queues(scan, timeout);
    if (odd >= 0) return unsupported(odd);
    if (bad) return fail(9);
    if (error) return fail(4);
    for (int set = 0; set < 3; ++set)
        if (c.x(1 + set) && words && !mem.write(c.x(1 + set), result[set].data(), words * 4)) return fail(14);
    return done(found);
}
}
