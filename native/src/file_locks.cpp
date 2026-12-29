#include "kernel_files.h"
#include "guest_process.h"
#include <algorithm>

namespace ipa {
// xnu-10002.81.5 bsd/sys/fcntl.h::flock (Darwin ARM64).
struct GuestFlock {
    int64_t start, length;
    int32_t pid;
    int16_t type, whence;
};
static_assert(sizeof(GuestFlock) == 24);

void KernelFiles::release_file_locks(OpenFile& file, const void* owner) {
    if (file.node && std::erase_if(file.node->locks, [&](const FileLock& held) { return held.owner == owner; }))
        file_locks_changed_.notify_all();
}

void KernelFiles::Namespace::finish_close(std::shared_ptr<OpenFile> file) {
    // vfs_vnops.c vn_closefile: the last reference to an open file drops the
    // locks that open file owns.
    if (file->pipe && file->pipe->exported) {
        file->close_exported_pipe();
        return;
    }
    if (file.use_count() != 1) return;
    if (file->pipe) { // sys_pipe.c pipeclose, of an end that was last in a message
        file->pipe->close_end(file->flags);
    }
    if (file->node && std::erase_if(file->node->locks, [&](const FileLock& held) { return held.owner == file.get(); }))
        changed.notify_all();
}

void KernelFiles::finish_retired() {
    if (!namespace_->has_retired.exchange(false)) return;
    std::vector<std::shared_ptr<OpenFile>> retired;
    {
        std::lock_guard lock(namespace_->retired_mutex);
        retired.swap(namespace_->retired);
    }
    for (auto& file : retired) namespace_->finish_close(std::move(file));
    retired.clear();
    ++readiness_generation_;
    file_locks_changed_.notify_all();
}

void KernelFiles::close_descriptors() {
    // kern_exit.c proc_exit -> fdt_invalidate: closef_locked for each descriptor, whether or not it is guarded.
    std::lock_guard lock(mutex_);
    while (!descriptors_.empty()) {
        auto& [fd, descriptor] = *descriptors_.begin();
        auto& file = descriptor.file;
        if (volume_ && file->node && file->node->data_volume && (file->flags & 3)) flush_volume(file->node.get(), false);
        descriptor.pipe_token.reset();
        if (file->pipe && file->pipe->exported) {
            descriptor.pipe_fds.reset();
            file->close_exported_pipe();
        } else if (file->pipe && !(file->in_flight && *file->in_flight) &&
            std::none_of(std::next(descriptors_.begin()), descriptors_.end(), [&](const auto& other) { return other.second.file == file; }))
            file->pipe->close_end(file->flags);
        release_file_locks(*file, this);
        if (file.use_count() == 1) release_file_locks(*file, file.get());
        descriptors_.erase(descriptors_.begin());
    }
    ++readiness_generation_;
    file_locks_changed_.notify_all();
}

KernelFiles::PassedFile::PassedFile(std::shared_ptr<OpenFile> passed, std::weak_ptr<Namespace> of, std::weak_ptr<HostNetwork> events)
    : file(std::move(passed)), names(std::move(of)), network(std::move(events)) {
    if (!file->in_flight) {
        file->in_flight = std::make_shared<std::atomic<uint32_t>>(0);
        file->self = file;
    }
    ++*file->in_flight;
}

KernelFiles::PassedFile::~PassedFile() {
    --*file->in_flight;
    // The lock of the files may be held here: the next call finishes the close, or the thread of the network events
    // does. A thread that already waits for the other end to close makes no next call.
    if (const auto space = names.lock()) {
        std::lock_guard lock(space->retired_mutex);
        const bool pipe = file->pipe && !file->pipe->fifo;
        space->retired.push_back(std::move(file));
        space->has_retired = true;
        if (pipe && !space->pipe_workers.empty()) {
            space->pipe_events = true;
            for (auto& weak : space->pipe_workers) if (auto worker = weak.lock()) worker->wake();
        }
    }
    if (const auto events = network.lock()) events->wake();
}

void KernelFiles::register_pipe_worker(Process& process) {
    ensure_network(process); // event service only, no socket
    std::lock_guard guard(namespace_->retired_mutex);
    auto& workers = namespace_->pipe_workers;
    std::erase_if(workers, [](const auto& w) { return w.expired(); });
    for (const auto& w : workers) if (w.lock() == network_) return;
    workers.emplace_back(network_);
}

int KernelFiles::fileport_reference(Process& process, int fd, std::shared_ptr<void>& file, std::shared_ptr<void>& space,
                                    std::string& unsupported) {
    // sys_fileport_makeport: fp_lookup, fg_sendable (EINVAL), then the
    // GUARD_FILEPORT (1 << 3) check, then fg_ref.
    std::lock_guard lock(mutex_);
    const auto it = descriptors_.find(fd);
    if (it == descriptors_.end()) return 9;
    const auto& open = it->second.file;
    if (open->queue || open->semaphore || open->confined) return 22; // not sendable, or FG_CONFINED
    if (it->second.guard_flags & 8) return -1;
    // xnu-10002.81.5 kern_descrip.c fg_sendable: DTYPE_PIPE.
    // All tasks sharing the namespace already use the same pipe lock.
    if (open->pipe && !open->pipe->fifo && !open->output_stream) {
        register_pipe_worker(process);
        open->pipe->exported = true;
        // Like SCM_RIGHTS, every copy of this right keeps the same
        // in-flight reference until the last sender / copyin goes away.
        file = std::shared_ptr<void>(std::make_shared<PassedFile>(open, namespace_, network_), open.get());
        space = namespace_;
        return 0;
    } else if (!open->node || open->pipe || open->socket || open->shm || open->necp) {
        unsupported = "fileport of a descriptor that is not a vnode";
        return 0;
    }
    file = open;
    space = namespace_;
    return 0;
}

int KernelFiles::fileport_descriptor(Process& process, const std::shared_ptr<void>& file, const std::shared_ptr<void>& space, int& fd,
                                     std::string& unsupported) {
    // fileport_makefd: a new descriptor for the same fileglob, FP_CLOEXEC.
    if (space != std::shared_ptr<void>(namespace_)) {
        unsupported = "fileport of an open file of another file system";
        return 0;
    }
    std::lock_guard lock(mutex_);
    auto open = std::static_pointer_cast<OpenFile>(file);
    if (open->pipe) {
        register_pipe_worker(process);
        open = open->self.lock(); // a descriptor holds the fileglob, not the port
    }
    fd = allocate_fd({open, 1});
    return fd < 0 ? 24 : 0;
}

void KernelFiles::fileport_release(std::shared_ptr<void> file, const std::shared_ptr<void>& space) {
    auto names = std::static_pointer_cast<Namespace>(space);
    auto open = std::static_pointer_cast<OpenFile>(std::move(file));
    if (!names || !open) return;
    if (open->pipe) return; // ~PassedFile queues the close without taking the file lock
    if (std::unique_lock lock(names->mutex, std::try_to_lock); lock.owns_lock()) {
        names->finish_close(std::move(open));
        return;
    }
    std::lock_guard lock(names->retired_mutex);
    names->retired.push_back(std::move(open));
    names->has_retired = true;
}

int KernelFiles::whole_file_lock(Cpu& c, OpenFile& file, uint32_t operation, std::unique_lock<std::mutex>& lock) {
    // xnu-10002.81.5 kern_descrip.c sys_flock: LOCK_SH 1, LOCK_EX 2, LOCK_NB 4,
    // LOCK_UN 8. The open description owns the lock, whatever its access mode.
    constexpr int16_t read_lock = 1, write_lock = 3;
    if (!file.node || file.node->fifo) return 45; // ENOTSUP, also of fifo_advlock
    auto& locks = file.node->locks;
    if (operation & 8) {
        release_file_locks(file, &file);
        return 0;
    }
    if (!(operation & 3)) return 9;
    const int16_t type = operation & 2 ? write_lock : read_lock;
    auto available = [&] {
        return std::none_of(locks.begin(), locks.end(), [&](const FileLock& held) {
            return held.owner != &file && (type == write_lock || held.type == write_lock);
        });
    };
    if (!available()) {
        if (operation & 4) return 35; // EWOULDBLOCK
        // A change of the type gives up the old lock while it waits.
        release_file_locks(file, &file);
        if (const int error = sleep(c, file_locks_changed_, lock, std::chrono::steady_clock::time_point::max(), available)) return error;
    }
    std::erase_if(locks, [&](const FileLock& held) { return held.owner == &file; });
    // kern_lockf.c lf_advlock leaves lf_owner null for F_FLOCK.
    locks.push_back({0, UINT64_MAX, &file, -1, type, true});
    std::stable_sort(locks.begin(), locks.end(), [](const FileLock& a, const FileLock& b) { return a.begin < b.begin; });
    file_locks_changed_.notify_all();
    return 0;
}

int KernelFiles::record_lock(Cpu& c, OpenFile& file, int command, std::unique_lock<std::mutex>& lock) {
    constexpr int16_t read_lock = 1, unlock = 2, write_lock = 3;
    // F_GETLK 7, F_SETLK 8, F_SETLKW 9, F_SETLKWTIMEOUT 10: the process owns these.
    const bool posix = command < 90;
    // xnu-10002.81.5 kern_descrip.c maps F_OFD_GETLKPID to F_GETLKPID
    // with the fileglob as owner. lf_getblock filters record locks only.
    const bool by_pid = command == 66 || command == 94;
    const bool query = by_pid || command == 92 || command == 7;
    const void* owner = posix ? static_cast<const void*>(this) : &file;
    if (!file.node) return 9;
    if (file.node->fifo) return 45;
    auto request = c.proc.mem.load<GuestFlock>(c.x(2));
    if (!request) return 14;
    auto& fl = *request;
    using Clock = std::chrono::steady_clock;
    auto deadline = Clock::time_point::max();
    if (command == 93 || command == 10) {
        // kern_descrip.c copies struct flocktimeout; kern_synch.c::msleep
        // interprets a zero timespec as no deadline, otherwise a relative interval.
        auto timeout = c.proc.mem.load<std::array<int64_t,2>>(c.x(2) + sizeof(GuestFlock));
        if (!timeout) return 14;
        if ((*timeout)[0] || (*timeout)[1]) {
            uint64_t ns = uint64_t((*timeout)[0]) * 1000000000 + uint64_t((*timeout)[1]);
            auto now = Clock::now();
            if (ns < uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now).count()))
                deadline = now + std::chrono::duration_cast<Clock::duration>(std::chrono::nanoseconds(ns));
        }
    }
    // kern_descrip.c::check_file_seek_range, fcntl_nocancel. SEEK_CUR
    // adjusts l_start even when GETLK finds no conflict and copies it back.
    if (fl.whence == 1) {
        if (fl.start > INT64_MAX - int64_t(file.offset)) return 84;
        fl.start += int64_t(file.offset);
    }
    auto check_range = [&] (int64_t start) {
        if (start < 0 || fl.length < -start) return 22;
        if (fl.length > 0 && fl.length - 1 > INT64_MAX - start) return 84;
        return 0;
    };
    if (fl.whence == 0 || fl.whence == 1)
        if (int error = check_range(fl.start)) return error;
    if (fl.type != read_lock && fl.type != write_lock && fl.type != unlock) return 22;
    if (query && (fl.whence < 0 || fl.whence > 2)) return 22;
    if (!query && ((fl.type == read_lock && (file.flags & 3) == 1) ||
                   (fl.type == write_lock && !(file.flags & 3)))) return 9;
    auto& locks = file.node->locks;
    auto reply = [&] { return c.proc.mem.store(c.x(2), fl) ? 0 : 14; };
    // kern_lockf.c::lf_advlock returns before SEEK_END resolution when an
    // unlock or query encounters an inode without locks.
    if (locks.empty() && (query || fl.type == unlock)) {
        fl.type = unlock;
        return query ? reply() : 0;
    }
    if (fl.whence < 0 || fl.whence > 2) return 22;
    int64_t start = fl.start;
    if (fl.whence == 2) {
        const auto size = file.node->size();
        if (size > INT64_MAX || start > INT64_MAX - int64_t(size)) return 84;
        start += int64_t(size);
        if (int error = check_range(start)) return error;
    }
    uint64_t begin = uint64_t(start), end = UINT64_MAX;
    if (fl.length < 0) {
        end = begin;
        begin = uint64_t(start + fl.length);
    } else if (fl.length > 0) {
        end = begin + uint64_t(fl.length);
    }
    // lf_getblock/lf_getlock: only different fileglobs conflict. The pid
    // is meaningful for an OFD lock acquired on a confined description.
    if (query || fl.type != unlock) {
        auto conflicting = [&] {
            return std::find_if(locks.begin(), locks.end(), [&](const FileLock& held) {
                if (by_pid && fl.pid != -1 && !held.flock && fl.pid != held.pid) return false;
                return held.owner != owner && end > held.begin && begin < held.end &&
                       (fl.type == write_lock || held.type == write_lock);
            });
        };
        if (auto hit = conflicting(); hit != locks.end() && query) {
            const auto& held = *hit;
            fl.type = held.type;
            fl.whence = 0;
            fl.start = int64_t(held.begin);
            fl.length = held.end == UINT64_MAX || held.end - held.begin > INT64_MAX
                ? 0 : int64_t(held.end - held.begin);
            fl.pid = held.pid;
            return reply();
        }
        if (query) {
            fl.type = unlock;
            return reply();
        }
        if (conflicting() != locks.end()) {
            if (command == 90 || command == 8) return 35; // nonblocking, EAGAIN
            // kern_lockf.c::lf_setlock converts EWOULDBLOCK to ETIMEDOUT.
            if (const int error = sleep(c, file_locks_changed_, lock, deadline, [&] { return conflicting() == locks.end(); }))
                return error == 35 ? 60 : error;
        }
    }
    // lf_setlock / lf_clearlock / lf_coalesce_adjacent. Replace only this
    // owner's requested bytes, preserving both outside fragments on split.
    std::vector<FileLock> next;
    for (const auto& held : locks) {
        if (held.owner != owner || end <= held.begin || begin >= held.end) {
            next.push_back(held);
            continue;
        }
        if (held.begin < begin) next.push_back({held.begin, begin, held.owner, held.pid, held.type, held.flock});
        if (held.end > end) next.push_back({end, held.end, held.owner, held.pid, held.type, held.flock});
    }
    if (fl.type != unlock) {
        int32_t pid = posix || file.confined ? int32_t(c.proc.pid) : -1;
        std::erase_if(next, [&](const FileLock& held) {
            if (held.owner != owner || held.type != fl.type || held.flock) return false;
            if (held.end == begin) { begin = held.begin; return true; }
            if (held.begin == end) { end = held.end; return true; }
            return false;
        });
        next.push_back({begin, end, owner, pid, fl.type});
    }
    std::stable_sort(next.begin(), next.end(), [](const FileLock& a, const FileLock& b) {
        return a.begin < b.begin;
    });
    locks.swap(next);
    file_locks_changed_.notify_all();
    return 0;
}
}
