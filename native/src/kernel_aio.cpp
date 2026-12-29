// POSIX asynchronous file I/O, xnu-10002.81.5 bsd/kern/kern_aio.c.
// The namespace lock serializes vnode operations just as it does for
// read/write. Hold it from dequeue to completion: close cannot reuse a
// descriptor during a transfer and fsync cannot pass earlier requests.
#include "kernel_files.h"
#include "guest_process.h"
#include <algorithm>
#include <climits>
#include <cstddef>
#include <cstdio>
#include <limits>

namespace ipa {
namespace {
// bsd/sys/aio.h user64_aiocb, bsd/sys/signal.h user64_sigevent.
struct Control {
    int32_t fd, pad;
    int64_t offset;
    uint64_t buffer, count;
    int32_t priority, pad2;
    int32_t notify, signo;
    uint64_t value, function, attributes;
    int32_t opcode, pad3;
};
static_assert(sizeof(Control) == 80 && offsetof(Control, notify) == 40 && offsetof(Control, opcode) == 72);
constexpr size_t max_task = 8, max_system = 20; // config/MASTER xsmall, as in kern.aioprocmax/aiomax
constexpr int in_progress = 36, again = 35, invalid = 22;
}

bool KernelFiles::post_vnode_hint(Node& node, uint32_t hint) {
    // filt_vnode_common: accumulate the whole hint on any matching bit.
    dirty_path(node.path);
    bool wakeup = false;
    std::erase_if(node.watchers, [&](auto& weak) {
        auto watch = weak.lock();
        if (!watch || watch->descriptor.expired()) return true;
        if (hint & watch->mask) {
            watch->pending.fetch_or(hint);
            wakeup = true;
        }
        return false;
    });
    return wakeup;
}

// do_aio_read / do_aio_write / do_aio_fsync. Only append mode changes
// the open file offset. dofileread and dofilewrite set the byte count even
// on an error; aio_error and aio_return retrieve different fields.
int KernelFiles::transfer_aio(AioRequest& job, bool& wakeup) {
    auto it = descriptors_.find(job.fd);
    if (it == descriptors_.end()) return 9;
    auto& file = *it->second.file;
    auto& node = *file.node;
    if (job.operation == 313) {
        if (flush_volume(&node, false)) return 0;
        job.value = -1;
        return 5;
    }
    if (node.directory) return 21;
    auto& mem = job.process->mem;
    if (job.operation == 318) {
        uint64_t count = job.offset >= node.size() ? 0 : std::min(job.count, node.size() - job.offset);
        // Copy via guest memory APIs, never retain a host pointer into a
        // mapping that the guest may revoke while a request is pending.
        std::array<uint8_t, 16384> data;
        for (uint64_t at = 0; at < count;) {
            const auto n = std::min<uint64_t>(data.size(), count - at);
            node.read_bytes(job.offset + at, data.data(), n);
            if (!mem.write(job.buffer + at, data.data(), n)) return 14;
            at += n;
            job.value = int64_t(at);
        }
        return 0;
    }
    if (!node.data_volume) return 30;
    if (!job.count) return 0;
    const bool append = (file.flags & 8) != 0;
    const auto offset = append ? node.size() : job.offset;
    if (offset > INT64_MAX - job.count) return 27; // EFBIG
    if (!mem.check(job.buffer, job.count, kProtRead)) return 14;
    const auto before = node.size();
    std::array<uint8_t, 16384> data;
    int error = 0;
    save_names_before_write(node);
    for (uint64_t at = 0; at < job.count;) {
        const auto n = std::min<uint64_t>(data.size(), job.count - at);
        if (!mem.read(job.buffer + at, data.data(), n)) { error = 14; break; }
        node.write_bytes(offset + at, data.data(), n);
        at += n;
        job.value = int64_t(at);
    }
    if (job.value) {
        if (append) file.offset = offset + job.value;
        node.mark_modified();
        if (node.size() > before) wakeup |= post_vnode_hint(node, 4); // NOTE_EXTEND
        wakeup |= post_vnode_hint(node, 2); // NOTE_WRITE
        if ((file.flags & (0x80u | 0x400000u)) && !flush_volume(&node, true)) return 5;
    }
    return error;
}

void KernelFiles::Namespace::run_aio(std::stop_token stop) {
    std::unique_lock lock(mutex);
    while (aio_work.wait(lock, stop, [&] { return !aio_queue.empty(); })) {
        auto [files, address] = aio_queue.front();
        aio_queue.pop_front();
        auto& job = files->aio_.at(address);
        bool wakeup = false;
        try {
            job.error = files->transfer_aio(job, wakeup);
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[aio] transfer failed: %s\n", e.what());
            job.error = 5;
        }
        files->aio_changed_.notify_all();
        if (wakeup) {
            // Reaping may erase job once we release the namespace lock.
            auto* process = job.process;
            ++files->aio_notifying_;
            lock.unlock();
            process->kernel.async_file_events_changed("aio");
            lock.lock();
            --files->aio_notifying_;
            files->aio_changed_.notify_all();
        }
    }
}

// do_aio_cancel_locked: queued requests become completed ECANCELED
// requests, still counted until aio_return. A cancel-all search repeats
// after each removal and returns AIO_ALLDONE when it finds the done list.
int KernelFiles::cancel_aio(int fd, uint64_t address) {
    int status = -1;
    for (auto& [key, job] : aio_) {
        if (job.fd != fd || (address && address != key)) continue;
        status = 1;
        if (job.error != in_progress) continue;
        std::erase(namespace_->aio_queue, std::pair{this, key});
        job.error = 89;
        job.value = -1;
        if (address) status = 2;
        aio_changed_.notify_all();
    }
    return status;
}

void KernelFiles::stop_aio() {
    std::unique_lock lock(mutex_);
    std::erase_if(namespace_->aio_queue, [&](auto& queued) { return queued.first == this; });
    namespace_->aio_count -= aio_.size();
    aio_.clear();
    aio_changed_.wait(lock, [&] { return !aio_notifying_; });
}

bool KernelFiles::aio_call(Cpu& c, int64_t syscall) {
    auto finish = [&](uint64_t value, bool error = false) {
        c.set_x(0, value);
        c.set_pstate(error ? c.pstate() | (1u << 29) : c.pstate() & ~(1u << 29));
        return true;
    };
    auto fail = [&](int e) { return finish(e, true); };
    auto unsupported = [&](const char* what) {
        c.fault(what, c.pc() - 4, 0);
        return true;
    };
    auto& ns = *namespace_;
    auto& mem = c.proc.mem;
    const auto address = c.x(syscall == 313 || syscall == 316 || syscall == 320 ? 1 : 0);
    std::unique_lock lock(mutex_);
    if (syscall == 314 || syscall == 317) {
        auto it = aio_.find(address);
        if (it == aio_.end()) return fail(invalid);
        if (syscall == 317) return finish(it->second.error);
        if (it->second.error == in_progress) return fail(in_progress);
        const auto value = it->second.value;
        aio_.erase(it);
        --ns.aio_count;
        return finish(value);
    }
    if (syscall == 316) {
        if (!ns.aio_count) return finish(1);
        const int fd = int(c.x(0));
        if (address) {
            Control req;
            if (!mem.read(address, &req, sizeof req)) return fail(again);
            if (req.fd != fd) return fail(9);
        }
        const int status = cancel_aio(fd, address);
        return status == -1 ? fail(9) : finish(status);
    }
    if (syscall == 315 || syscall == 421) {
        // aio_suspend_nocancel: deadline relative to entry, NULL elements
        // ignored, done checks by original user address (not by fd).
        using namespace std::chrono;
        const int count = int(c.x(1));
        if (!ns.aio_count || count <= 0 || count > int(max_task)) return fail(invalid);
        auto deadline = steady_clock::time_point::max();
        if (const auto timeout = c.x(2)) {
            struct { int64_t sec, nsec; } ts;
            if (!mem.read(timeout, &ts, sizeof ts)) return fail(again);
            if (ts.sec < 0 || ts.nsec < 0 || ts.nsec >= 1000000000) return fail(invalid);
            const auto now = steady_clock::now();
            if (ts.sec < duration_cast<seconds>(deadline - now).count())
                deadline = now + seconds(ts.sec) + nanoseconds(ts.nsec);
        }
        std::array<uint64_t, max_task> list;
        if (!mem.read(address, list.data(), size_t(count) * 8)) return fail(again);
        for (;;) {
            for (int i = 0; i < count; ++i) {
                if (!list[i]) continue;
                auto it = aio_.find(list[i]);
                if (it != aio_.end() && it->second.error != in_progress) return finish(0);
            }
            if (c.proc.exiting || c.thread.safe_abort_pending() ||
                (syscall == 315 && c.thread.cancellation_requested())) return fail(4);
            const auto now = steady_clock::now();
            if (now >= deadline) return fail(again);
            aio_changed_.wait_until(lock, std::min(deadline, now + milliseconds(10)));
        }
    }
    if (syscall == 313 && int(c.x(0)) != 0 && int(c.x(0)) != 0x80 && int(c.x(0)) != 0x400000)
        return fail(invalid);
    // aio_create_queue_entry drops invalid submissions; its caller maps
    // copyin and aio_validate failures alike to EAGAIN.
    struct Request { Control control; uint64_t address; int64_t operation; };
    std::string stop;
    const auto valid = [&](uint64_t from, int64_t operation, Request& request) {
        auto& req = request.control;
        request.address = from;
        if (!mem.read(from, &req, sizeof req)) return false;
        if (operation == 320) { // aio_lio_opcode: LIO_NOP 0, LIO_READ 1, LIO_WRITE 2
            if (!req.opcode) { stop = "lio_listio with LIO_NOP"; return true; }
            if (req.opcode != 1 && req.opcode != 2) return false;
            operation = req.opcode == 1 ? 318 : 319;
        }
        request.operation = operation;
        if (operation != 313 && (req.count > INT_MAX || !req.buffer || req.offset < 0)) return false;
        if (req.notify != 0 && (req.notify != 1 || req.signo <= 0 || req.signo >= 32 ||
                                req.signo == 9 || req.signo == 17)) return false;
        const auto it = descriptors_.find(req.fd);
        if (it == descriptors_.end() || !it->second.file->node) return false;
        const auto& f = *it->second.file;
        if (operation == 318 ? ((f.flags & 3) == 1 || (f.flags & 0x40000000u)) : !(f.flags & 3)) return false;
        if (f.node->char_device || f.node->fifo) stop = "aio on a device or a named pipe";
        if (operation == 319 && (it->second.guard_flags & 16)) stop = "aio_write guarded descriptor";
        return true;
    };
    const auto submit = [&](const Request& request) { // aio_try_enqueue_work_locked
        if (aio_.size() >= max_task || ns.aio_count >= max_system || aio_.contains(request.address)) return false;
        for (auto& worker : ns.aio_workers) {
            if (!worker.joinable())
                worker = std::jthread([space = &ns](std::stop_token token) { space->run_aio(token); });
        }
        const auto& req = request.control;
        aio_.emplace(request.address, AioRequest{&c.proc, req.fd, int(request.operation), uint64_t(req.offset), req.buffer, req.count});
        ns.aio_queue.emplace_back(this, request.address);
        ++ns.aio_count;
        ns.aio_work.notify_one();
        return true;
    };
    if (syscall == 320) {
        // lio_listio(mode, list, count, sigevent): LIO_NOWAIT 1, LIO_WAIT 2.
        const int mode = int(c.x(0)), count = int(c.x(2));
        if ((mode != 1 && mode != 2) || count < 1 || count > 16) return fail(invalid); // AIO_LISTIO_MAX
        if (c.x(3)) {
            std::array<int32_t, 2> event; // sigev_notify, sigev_signo
            if (!mem.check(c.x(3), 32, kProtRead) || !mem.read(c.x(3), event.data(), sizeof event)) return fail(again);
            if (event[0] != 0 && (event[0] != 1 || event[1] <= 0 || event[1] >= 32 || event[1] == 9 || event[1] == 17)) return fail(invalid);
            if (event[0] == 1 && mode == 1) return unsupported("lio_listio SIGEV_SIGNAL completion is not implemented");
        }
        std::array<uint64_t, 16> list{};
        if (!mem.read(address, list.data(), size_t(count) * 8)) return fail(again);
        std::vector<Request> requests;
        for (int i = 0; i < count; ++i) {
            if (!list[i]) continue;
            Request request{};
            if (!valid(list[i], 320, request)) return fail(again);
            if (mode == 2 && request.control.notify == 1) stop = "lio_listio SIGEV_SIGNAL completion";
            requests.push_back(request);
        }
        if (!stop.empty()) return unsupported((stop + " is not implemented").c_str());
        bool refused = false;
        std::erase_if(requests, [&](const Request& request) {
            const bool queued = submit(request);
            refused |= !queued;
            return !queued;
        });
        if (refused) return fail(again);
        while (mode == 2) {
            // A thread that reaps a finished request takes it out of the group too.
            if (std::none_of(requests.begin(), requests.end(), [&](const Request& request) {
                    const auto it = aio_.find(request.address);
                    return it != aio_.end() && it->second.error == in_progress;
                })) break;
            if (c.proc.exiting || c.thread.safe_abort_pending()) return fail(4);
            aio_changed_.wait_for(lock, std::chrono::milliseconds(10));
        }
        return finish(0);
    }
    Request request{};
    if (!valid(address, syscall, request)) return fail(again);
    if (request.control.notify == 1) return unsupported("aio SIGEV_SIGNAL completion");
    if (!stop.empty()) return unsupported(stop.c_str());
    return submit(request) ? finish(0) : fail(again);
}
} // namespace ipa
