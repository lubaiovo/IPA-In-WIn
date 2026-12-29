#pragma once
#include <atomic>
#include <array>
#include <cstdint>
#include <list>
#include <memory>
#include <optional>
#include "wait_set.h"

namespace ipa {
class HostLoan;
class HostSchedule;
class GuestThread;
class HostSocket;
class LocalStream;
struct SocketWatch {
    enum class Filter { Read, Write, Status };
    std::weak_ptr<HostSocket> transport;
    std::weak_ptr<LocalStream> local;
    bool udp = false;
};
struct NecpReadSource;
// sys_pipe.c pipe_kqfilter: both ends observe the same ring. The snapshot
// contains no pointers to guest data, and does not keep the pipe open.
struct PipeReadiness {
    std::mutex mutex;
    int64_t capacity = 0, used = 0;
    uint64_t sequence = 0;
    bool eof = false;
    bool fifo = false;
};
struct PipeWatch {
    std::weak_ptr<uint8_t> descriptor;
    std::shared_ptr<PipeReadiness> state;
    bool writer = false;
};
// The fd table owns the descriptor token. A vnode and its dup'ed opens
// outlive a closed descriptor, while its matching knote must still vanish.
struct VnodeWatch {
    std::weak_ptr<uint8_t> descriptor;
    uint32_t mask = 0; // protected by KernelFiles' mutex
    std::atomic<uint32_t> pending{0};
    std::weak_ptr<void> file; // EVFILT_READ / EVFILT_WRITE of a regular file: its OpenFile
};
// xnu-10002.81.5 bsd/sys/event_private.h struct kevent_qos_s, arm64.
struct Kevent {
    uint64_t ident;
    int16_t filter;
    uint16_t flags;
    int32_t qos;
    uint64_t udata;
    uint32_t fflags, xflags;
    int64_t data;
    uint64_t ext[4];
};
static_assert(sizeof(Kevent) == 72);

// The per-call wire format, also latched on first use for kqueue_stat.
enum class EventABI { Legacy, Wide, Qos };
struct Kqueue {
    struct SyncWait {
        bool woken = false, waiting = false;
        HostLoan* loan = nullptr;
        void wake();
    };
    struct Note {
        Kevent event;
        bool active, disabled;
        bool deferred_delete = false, vanished = false, proc_status_allowed = false;
        uint32_t signal_seen = 0;
        uint64_t receive_id = 0; // EVFILT_MACHPORT at attach, not touch
        uint32_t memory_event = 0; // EVFILT_MEMORYSTATUS kn_fflags; event.fflags is what was asked for
        uint32_t proc_interest = 0; // EVFILT_PROC kn_sfflags
        std::shared_ptr<std::optional<uint16_t>> proc_exit_status;
        std::shared_ptr<SyncWait> sync;
        bool sync_ipc = false; // NOTE_WL_SYNC_IPC turnstile-redirect knote, never delivered
        std::weak_ptr<NecpReadSource> read_source;
        std::shared_ptr<VnodeWatch> vnode_watch;
        PipeWatch pipe_watch;
        int64_t pipe_watermark = 0;
        std::optional<uint64_t> pipe_delivered;
        std::optional<std::weak_ptr<uint8_t>> socket_token;
        SocketWatch socket_watch;
        std::shared_ptr<uint8_t> control_read_note;
        int64_t socket_watermark = 0;
        std::optional<uint64_t> socket_delivered;
        uint32_t socket_states = 0; // EVFILT_SOCK: states already delivered (kn_hook32)
        std::weak_ptr<Kqueue> nested; // EVFILT_READ on a kqueue descriptor (filt_kqueue)
    };
    std::list<Note> notes;
    WaitSet::Scan scan;
    // kern_event.c kqueue_kqfilter: nesting ceiling (kq_level, at most
    // MAX_NESTED_KQ 10) and whether another queue watches this one.
    uint16_t level = 0;
    bool watched = false;
    // kern_event.c::kevent_get_kqfile: only KQ_KEV32 excludes the other ABIs.
    std::optional<EventABI> first_abi;
    // kqueue_workloop_ctl(KQ_WORKLOOP_CREATE) parameters (kqwl_params): the
    // creation holds a live reference until KQ_WORKLOOP_DESTROY releases it.
    struct Params { int flags = 0, sched_pri = 0, sched_pol = 0, cpu_percent = 0, cpu_refillms = 0; bool released = false; };
    std::optional<Params> params;
    bool params_live() const { return params && !params->released; }
    std::atomic<bool> draining{false};
    // xnu-10002.81.5 kern_event.c::kevent_register_wait_return retains
    // the lookup reference through copyout even if the last knote is gone.
    unsigned active_sync_waits = 0; // protected by Kernel::mutex_
    uint64_t bound_thread = 0;
    bool workloop_in_use() const {
        return !notes.empty() || bound_thread || params_live() || active_sync_waits;
    }
    std::shared_ptr<GuestThread> owner;
    std::shared_ptr<HostSchedule> bound_schedule;
    std::array<uint64_t, 8> bound_buckets{};
    static unsigned bucket_for(uint32_t priority);
};
}
