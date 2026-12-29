#include <cstring>
#include "iosurface.h"
#include "guest_process.h"
#include "host_schedule.h"
#include "main_svc_trace.h"
#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <mutex>

namespace ipa {
namespace {
// xnu-10002.81.5 bsd/sys/event_private.h user64_kevent; kern_event.c
// kevent_legacy_copyin/copyout translate this LP64 record at the syscall
// boundary. File queues share the same internal notes and readiness logic.
struct LegacyEvent {
    uint64_t ident;
    int16_t filter;
    uint16_t flags;
    uint32_t fflags;
    int64_t data;
    uint64_t udata;
};
static_assert(sizeof(LegacyEvent) == 32);

// bsd/sys/event.h kevent64_s: the LP64 fields plus two extension words.
struct WideEvent { LegacyEvent base; uint64_t ext[2]; };
static_assert(sizeof(WideEvent) == 48);
constexpr size_t event_size(EventABI abi) {
    return abi == EventABI::Qos ? sizeof(Kevent) : abi == EventABI::Wide ? sizeof(WideEvent) : sizeof(LegacyEvent);
}
bool write_event(GuestMemory& mem, uint64_t address, const Kevent& ev, EventABI abi) {
    if (abi == EventABI::Qos) return mem.write(address, &ev, sizeof(ev));
    const WideEvent record{{ev.ident,ev.filter,ev.flags,ev.fflags,ev.data,ev.udata}, {ev.ext[0],ev.ext[1]}};
    return mem.write(address, &record, event_size(abi));
}
// xnu-10002.81.5 bsd/sys/event.h; bsd/kern/kern_event.c
// kevent_register, filt_userattach/touch/process.
constexpr uint16_t add = 1, remove_note = 2, enable = 4, disable = 8, once = 16,
                   clear = 32, receipt = 64, dispatch = 128, specific = 256, ev_error = 0x4000;
constexpr uint32_t trigger = 0x01000000;
// xnu-10002.81.5 bsd/sys/event_private.h: EVFILT_MEMORYSTATUS_ALL_MASK
// includes six VM/limit notification bits and NOTE_MEMORYSTATUS_MSL_STATUS.
constexpr int16_t user_filter = -10, memory_filter = -14, filesystem_filter = -9;
constexpr uint32_t pressure_mask = 0x3f, msl_mask = 0xf0000000;
constexpr uint64_t footprint_interval = 24000000; // a second between two looks at the footprint
constexpr int unsupported = -1;
constexpr int16_t mach_port_filter = -8;
constexpr int16_t signal_filter = -6; // xnu-10002.81.5 bsd/sys/event.h EVFILT_SIGNAL
constexpr int16_t read_filter = -1; // EVFILT_READ
constexpr int16_t write_filter = -2; // EVFILT_WRITE
constexpr int16_t except_filter = -15; // EVFILT_EXCEPT
constexpr int16_t socket_filter = -13; // bsd/sys/event_private.h EVFILT_SOCK
constexpr int16_t vnode_filter = -4; // bsd/sys/event.h EVFILT_VNODE
constexpr int16_t proc_filter = -5;  // EVFILT_PROC
constexpr uint32_t note_exit = 0x80000000u; // NOTE_EXIT
constexpr uint32_t note_exit_status = 0x04000000u; // bsd/sys/event.h NOTE_EXITSTATUS
constexpr uint16_t vanish = 0x200, eof = 0x8000;
// xnu-10002.81.5 bsd/sys/event.h, EVFILT_TIMER and NOTE_*.
constexpr int16_t timer_filter = -7;
constexpr uint32_t timer_absolute = 8, timer_leeway = 16, timer_critical = 0x20,
                   timer_background = 0x40, timer_continuous = 0x80, timer_mach = 0x100;

uint64_t ns_to_ticks(uint64_t ns) {
    // osfmk/arm/rtclock.c nanoseconds_to_absolutetime, 24 MHz virtual CNTVCT.
    return (ns / 125) * 3 + (ns % 125) * 3 / 125;
}

// uipc_socket.c filt_sockev_common. Winsock sockets are never suspended, and
// nothing here denies an interface or runs an adaptive timeout.
uint32_t socket_notes(const HostSocket::State& s) {
    uint32_t notes = 0x80;                  // NOTE_RESUME
    if (s.error == 54) notes |= 1;          // NOTE_CONNRESET
    if (s.read_closed) notes |= 2;          // NOTE_READCLOSED
    if (s.write_closed) notes |= 4;         // NOTE_WRITECLOSED
    if (s.error == 60) notes |= 8;          // NOTE_TIMEOUT
    if (s.error == 49) notes |= 0x10;       // NOTE_NOSRCADDR
    if (s.connected) notes |= 0x800;        // NOTE_CONNECTED
    if (s.disconnected) notes |= 0x1000;    // NOTE_DISCONNECTED
    return notes;
}

// uipc_socket.c filt_sockev_common, get_sockev_state, and socketvar.h
// SOCKEV_CONNECTED / SOCKEV_DISCONNECTED. Use the same snapshot for the
// readiness check, requested mask, payload and eventual sequence number.
bool socket_status(const Kqueue::Note& note, const HostSocket::State& state, Kevent& event) {
    event.fflags = socket_notes(state) & uint32_t(note.socket_watermark);
    event.data = state.error ? state.error : (state.connected ? 1 : 0) | (state.disconnected ? 2 : 0);
    if (state.error) event.flags |= eof;
    return (event.fflags & ~note.socket_states) || (state.error && note.socket_delivered != state.write_sequence);
}

int timer_parameters(const Kevent& ev, uint64_t& deadline, uint64_t& interval, uint64_t& leeway) {
    // xnu-10002.81.5 bsd/kern/kern_event.c filt_timervalidate: default ms,
    // NOTE_SECONDS/USECONDS/NSECONDS/MACHTIME are mutually exclusive.
    const auto units = ev.fflags & (timer_mach | 7u);
    if (std::popcount(units) > 1) return 22;
    if (ev.fflags & ~(timer_absolute | timer_leeway | timer_critical | timer_background |
                      timer_continuous | timer_mach | 7u)) return unsupported;
    const uint64_t multiplier = units == 1 ? 1000000000 : units == 2 ? 1000 : units == 4 ? 1 : 1000000;
    leeway = ev.fflags & timer_leeway ? ev.ext[1] : 0;
    if (units != timer_mach) {
        if (leeway > UINT64_MAX / multiplier) return 34; // ERANGE
        leeway = ns_to_ticks(leeway * multiplier);
    }
    deadline = interval = 0;
    const bool absolute = ev.fflags & timer_absolute;
    if (!absolute && ev.data < 0) return 0; // negative intervals fire once, immediately
    const uint64_t value = uint64_t(ev.data);
    if (units != timer_mach && value > UINT64_MAX / multiplier) return 34;
    if (!absolute) {
        interval = units == timer_mach ? value : ns_to_ticks(value * multiplier);
        const uint64_t now = Cpu::counter_ticks();
        deadline = now + std::min(interval, UINT64_MAX - now);
    } else if (units == timer_mach) deadline = value;
    else {
        // Calendar values are converted once, not rebased on wall-clock changes.
        const auto wall = std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        const uint64_t ns = value * multiplier;
        if (ns > uint64_t(wall)) deadline = Cpu::counter_ticks() + ns_to_ticks(ns - uint64_t(wall));
    }
    return 0;
}
// xnu-10002.81.5 bsd/sys/event_private.h: EVFILT_WORKLOOP, NOTE_WL_*.
constexpr int16_t workloop_filter = -17;
constexpr uint32_t thread_request = 1, update_qos = 0x10, end_ownership = 0x20, ignore_stale = 0x100;
constexpr uint32_t sync_wait = 4, sync_wake = 8, sync_ipc = 0x80000000;

// Opt-in, bounded workloop history. Guest extension values and udata are
// deliberately excluded. No trace helper acquires Kernel::mutex_; callers
// holding it may acquire the ring mutex, never the reverse. Printing is only
// performed after the caller has released Kernel::mutex_.
struct WorkloopTraceRecord {
    uint64_t sequence = 0, call_id = 0, id = 0, queue = 0, ident = 0, tid = 0, owner = 0, bound = 0;
    uint32_t pid = 0, index = 0, flags = 0, fflags = 0, raw_flags = 0, raw_fflags = 0, qos = 0;
    int32_t filter = 0, result = 0, matching_notes = 0, nchanges = 0, outputs = 0;
    uint8_t kind = 0, present = 0, sync_waiting = 0, sync_woken = 0, params_live = 0, map_present = 0;
    uint8_t dynamic = 0, abi = 0;
    // Guest return addresses of the kevent_id caller: lr, then the frame
    // record chain (x29 -> {saved x29, saved lr}), AAPCS64 6.4.6.
    std::array<uint64_t, 4> frames{};
};
constexpr size_t kWorkloopTraceCapacity = 2048;
constexpr size_t kWorkloopTraceWindow = 256;
static_assert(sizeof(WorkloopTraceRecord) * kWorkloopTraceWindow <= 40 * 1024);
struct WorkloopTraceRing {
    std::mutex mutex;
    std::array<WorkloopTraceRecord, kWorkloopTraceCapacity> records{};
    uint64_t next = 0;
};
WorkloopTraceRing& workloop_trace_ring() {
    static WorkloopTraceRing ring;
    return ring;
}
bool workloop_trace_enabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("IPA_TRACE_WORKLOOP");
        return value && value[0] == '1' && value[1] == '\0';
    }();
    return enabled;
}
uint64_t trace_queue_token(const Kqueue* q) {
    return static_cast<uint64_t>(reinterpret_cast<uintptr_t>(q));
}
uint64_t record_workloop(WorkloopTraceRecord record) {
    auto& ring = workloop_trace_ring();
    std::lock_guard lock(ring.mutex);
    record.sequence = ring.next;
    if (record.kind == uint8_t(WorkloopTraceKind::call_enter)) record.call_id = ring.next + 1;
    ring.records[ring.next % kWorkloopTraceCapacity] = record;
    return ++ring.next;
}
struct WorkloopTraceSnapshot {
    std::array<WorkloopTraceRecord, kWorkloopTraceWindow> records{};
    size_t count = 0, matching = 0, truncated = 0;
    uint64_t retained_begin = 0, retained_end = 0, overwritten = 0;
};
WorkloopTraceSnapshot snapshot_workloop(uint32_t pid, uint64_t id) {
    WorkloopTraceSnapshot result;
    auto& ring = workloop_trace_ring();
    std::lock_guard lock(ring.mutex);
    result.retained_end = ring.next;
    result.retained_begin = ring.next > kWorkloopTraceCapacity ? ring.next - kWorkloopTraceCapacity : 0;
    result.overwritten = result.retained_begin;
    for (uint64_t seq = result.retained_begin; seq < ring.next; ++seq) {
        const auto& record = ring.records[seq % kWorkloopTraceCapacity];
        if (record.sequence == seq && record.pid == pid && record.id == id) ++result.matching;
    }
    result.truncated = result.matching > kWorkloopTraceWindow ? result.matching - kWorkloopTraceWindow : 0;
    size_t matched_index = 0;
    for (uint64_t seq = result.retained_begin; seq < ring.next; ++seq) {
        const auto& record = ring.records[seq % kWorkloopTraceCapacity];
        if (record.sequence != seq || record.pid != pid || record.id != id) continue;
        if (matched_index++ < result.truncated) continue;
        result.records[result.count++] = record;
    }
    return result;
}
void dump_workloop_trace(const WorkloopTraceSnapshot& trace, uint32_t pid, uint64_t id) {
    std::fprintf(stderr, "[workloop-trace] trigger=enoent pid=%u id=%#llx records=%zu window=%zu capacity=%zu "
                 "retained=[%llu,%llu) overwritten_global=%llu matching_retained=%zu truncated_window=%zu\n",
                 pid, (unsigned long long)id, trace.count, kWorkloopTraceWindow, kWorkloopTraceCapacity,
                 (unsigned long long)trace.retained_begin, (unsigned long long)trace.retained_end,
                 (unsigned long long)trace.overwritten, trace.matching, trace.truncated);
    for (size_t i = 0; i < trace.count; ++i) {
        const auto& r = trace.records[i];
        std::fprintf(stderr,
            "[workloop-trace] seq=%llu call=%llu kind=%u tid=%#llx id=%#llx queue=%#llx index=%u "
            "present=%u map=%u ident=%#llx filter=%d raw_flags=%#x raw_fflags=%#x flags=%#x fflags=%#x qos=%#x result=%d "
            "nchanges=%d outputs=%d dynamic=%u abi=%u "
            "notes=%d waiting=%u woken=%u owner=%#llx bound=%#llx params=%u frames=%#llx,%#llx,%#llx,%#llx\n",
            (unsigned long long)r.sequence, (unsigned long long)r.call_id, unsigned(r.kind), (unsigned long long)r.tid,
            (unsigned long long)r.id, (unsigned long long)r.queue, r.index, unsigned(r.present), unsigned(r.map_present),
            (unsigned long long)r.ident, r.filter, r.raw_flags, r.raw_fflags, r.flags, r.fflags, r.qos, r.result,
            r.nchanges, r.outputs, unsigned(r.dynamic), unsigned(r.abi), r.matching_notes,
            unsigned(r.sync_waiting), unsigned(r.sync_woken),
            (unsigned long long)r.owner, (unsigned long long)r.bound, unsigned(r.params_live),
            // arm64e: drop pointer-authentication bits of the saved lr.
            (unsigned long long)(r.frames[0] & 0x7fffffffffULL), (unsigned long long)(r.frames[1] & 0x7fffffffffULL),
            (unsigned long long)(r.frames[2] & 0x7fffffffffULL), (unsigned long long)(r.frames[3] & 0x7fffffffffULL));
    }
}
bool matching_workloop_note(const Kqueue::Note& note, const Kevent& event) {
    const auto& old = note.event;
    return old.ident == event.ident && old.filter == event.filter && ((old.flags ^ event.flags) & specific) == 0 &&
           (!(event.flags & specific) || old.udata == event.udata);
}
int matching_workloop_notes(const Kqueue& q, const Kevent* event) {
    if (!event) return int(q.notes.size());
    return int(std::count_if(q.notes.begin(), q.notes.end(), [&](const auto& note) {
        return matching_workloop_note(note, *event);
    }));
}
// Constructed before the syscall's kernel lock, hence destroyed after that
// lock. The exit record and dump never dereference a queue or guest memory.
struct WorkloopCallTrace {
    WorkloopTraceContext context;
    WorkloopTraceRecord exit;
    explicit WorkloopCallTrace(Cpu& c, bool dynamic, EventABI abi) {
        if (!dynamic || !workloop_trace_enabled()) return;
        context.enabled = true; context.pid = c.proc.pid; context.id = c.x(0);
        context.raw_flags = uint32_t(c.x(abi == EventABI::Qos ? 7 : 5));
        exit.pid = context.pid; exit.id = context.id; exit.tid = c.thread.pthread_self();
        exit.raw_flags = context.raw_flags; exit.nchanges = int32_t(c.x(2)); exit.outputs = int32_t(c.x(4));
        exit.dynamic = uint8_t(dynamic); exit.abi = uint8_t(abi);
        exit.frames[0] = c.x(30);
        for (uint64_t fp = c.x(29), k = 1; k < exit.frames.size() && fp && !(fp & 7); ++k) {
            const auto next = c.proc.mem.load<uint64_t>(fp);
            const auto ret = c.proc.mem.load<uint64_t>(fp + 8);
            if (!next || !ret) break;
            exit.frames[k] = *ret;
            fp = *next;
        }
        exit.kind = uint8_t(WorkloopTraceKind::call_enter);
        context.call_id = record_workloop(exit);
        // Entry's sequence+1 is the unique call id, including early errors.
        exit.call_id = context.call_id; exit.kind = uint8_t(WorkloopTraceKind::call_exit); exit.result = -1;
    }
    ~WorkloopCallTrace() {
        if (!context.enabled) return;
        record_workloop(exit);
        if (context.dump) dump_workloop_trace(snapshot_workloop(context.pid, context.id), context.pid, context.id);
    }
};
}

void trace_workloop_lifecycle(WorkloopTraceKind kind, uint32_t pid, uint64_t id,
                              const Kqueue* queue, uint64_t tid, uint32_t index, int result) {
    if (!workloop_trace_enabled()) return;
    WorkloopTraceRecord record{};
    record.kind = uint8_t(kind); record.pid = pid; record.id = id; record.tid = tid;
    record.queue = trace_queue_token(queue); record.index = index; record.result = result;
    if (queue) {
        record.matching_notes = int(queue->notes.size()); record.bound = queue->bound_thread;
        record.owner = queue->owner ? queue->owner->pthread_self() : 0; record.params_live = queue->params_live();
    }
    record_workloop(record);
}

int Kernel::change_note(Cpu& c, Kqueue& q, Kevent& ev, uint64_t id, bool dynamic, bool automatic_delivery,
                        std::shared_ptr<Kqueue::SyncWait>& wait) {
    const bool soft_delete = dynamic && (ev.flags & (add | remove_note)) == (add | remove_note);
    if (ev.filter >= 0 || ev.filter < -17) return 22;
    if ((ev.flags & vanish) && (ev.flags & (add | dispatch | specific)) != (add | dispatch | specific)) return 22;
    // xnu-10002.81.5 uipc_socket.c soexcept_filtops shares the read
    // callbacks, but kern_event.c still keys the two knotes separately.
    const bool socket_io = ev.filter == read_filter || ev.filter == write_filter || ev.filter == except_filter;
    if ((ev.filter != user_filter && ev.filter != memory_filter && ev.filter != mach_port_filter &&
         ev.filter != timer_filter && ev.filter != workloop_filter && ev.filter != signal_filter &&
         ev.filter != filesystem_filter && !socket_io && ev.filter != vnode_filter && ev.filter != socket_filter &&
         ev.filter != proc_filter) ||
        (ev.flags & ~(0x1ff | (ev.filter == mach_port_filter || socket_io ||
                              ev.filter == vnode_filter || ev.filter == socket_filter ? vanish : 0))))
        return unsupported;
    if (ev.flags & remove_note) ev.flags &= ~add;
    if (ev.flags & disable) ev.flags &= ~enable;
    // Retire a stale descriptor before looking up a possible reuse of this fd.
    if (socket_io || ev.filter == vnode_filter || ev.filter == socket_filter)
        refresh_event_notes(q, EventSource::All, &ev);
    auto it = std::find_if(q.notes.begin(), q.notes.end(), [&](const auto& note) {
        const auto& old = note.event;
        return old.filter == ev.filter && old.ident == ev.ident && ((old.flags ^ ev.flags) & specific) == 0 &&
               (!(ev.flags & specific) || old.udata == ev.udata);
    });
    if (dynamic && !(ev.flags & (disable | remove_note))) {
        const auto pri = uint32_t(it == q.notes.end() ? ev.qos : it->event.qos);
        if (!(pri & 0x3f00) || (pri & 0x22000000)) return 34; // ERANGE
    }
    if (ev.filter == workloop_filter) {
        // kern_event.c filt_wlattach/validate_kev_flags/touch/allow_drop.
        constexpr uint32_t discover_owner = 0x80; // event_private.h NOTE_WL_DISCOVER_OWNER
        if (!dynamic) return 45; // ENOTSUP
        const auto command = ev.fflags & 0x8000000f; // NOTE_WL_COMMANDS_MASK
        if (command == sync_ipc) {
            // kern_event.c NOTE_WL_SYNC_IPC: filt_wlvalidate_kev_flags (attach
            // needs EV_DISABLE and no UPDATE_QOS/DISCOVER_OWNER; touch keeps
            // the command and cannot EV_ENABLE), filt_wlupdate_sync_ipc (the
            // ESTALE debounce on EV_EXTIDX_WL_ADDR/VALUE/MASK) and
            // filt_wlattach_sync_ipc. The knote only redirects a turnstile
            // push; it never delivers an event. The push itself (priority
            // inheritance) is not modeled by this scheduler.
            constexpr uint32_t discover_owner = 0x80;
            const bool exists = it != q.notes.end();
            if ((ev.fflags & ~(sync_ipc | ignore_stale | update_qos | discover_owner)) ||
                (ev.flags & ~(add | enable | disable | remove_note | receipt))) return unsupported;
            if (!exists && !(ev.flags & add)) return soft_delete ? 0 : 2;
            if (exists && !it->sync_ipc) return 22;
            if (!exists && (!(ev.flags & disable) || (ev.fflags & (update_qos | discover_owner)))) return 22;
            if ((ev.flags & (enable | remove_note)) == enable) return 22;
            if (const auto address = ev.ext[1]) {
                if (address >= GuestMemory::kAddressLimit || address < GuestMemory::kPage) return 14;
                if (address & 7) return 22;
                const auto observed = process_.mem.read_atomic(address, 8);
                if (!observed) return 14;
                const bool stale = ((ev.ext[3] ^ *observed) & ev.ext[2]) != 0;
                ev.ext[3] = *observed;
                if (stale && !(ev.flags & remove_note)) return ev.fflags & ignore_stale ? 0 : 70;
            }
            if (ev.flags & remove_note) { // filt_wldetach_sync_ipc
                q.notes.erase(it);
                return 0;
            }
            if (!exists) {
                // filt_wlattach_sync_ipc: the ident names a receive right that
                // is not a special reply port, or a send-once right to a special
                // reply port; anything else is ENOENT. A port with no sync link
                // (PORT_SYNC_LINK_ANY) cannot start a chain: ENOENT. A receive
                // right is linked while a workloop EVFILT_MACHPORT knote
                // (PORT_SYNC_LINK_WORKLOOP_KNOTE) watches it; a special reply
                // port is linked by the sync send that used it.
                auto* right = entry(uint32_t(ev.ident));
                if (!right || !right->port) return 2;
                bool linked = false;
                if (right->receive && !right->port->special_reply) {
                    for (const auto& [_, loop] : workloops_)
                        for (const auto& note : loop->notes)
                            if (note.event.filter == mach_port_filter && note.event.ident == ev.ident) linked = true;
                } else if (right->send_once && right->port->special_reply) {
                    linked = true;
                }
                if (!linked) return 2; // ENOENT
                it = q.notes.insert(q.notes.end(), {ev, false, true});
                it->sync_ipc = true;
            }
            it->event.fflags = ev.fflags;
            std::copy_n(ev.ext, 4, it->event.ext);
            return 0;
        }
        const bool sync = command == sync_wait || command == sync_wake;
        if ((!sync && command != thread_request) ||
            (ev.fflags & ~(thread_request | sync_wait | sync_wake | update_qos | end_ownership | discover_owner | ignore_stale)) ||
            (ev.flags & ~(add | enable | disable | remove_note | receipt | clear))) return unsupported;
        const bool exists = it != q.notes.end();
        if (!exists && !(ev.flags & add)) return soft_delete ? 0 : 2;
        if ((ev.flags & remove_note) && (ev.fflags & discover_owner)) return 22;
        if ((sync ? ev.ident == id : ev.ident != id) || (exists && sync != bool(it->sync)) ||
            ((ev.flags & remove_note) && (ev.fflags & update_qos))) return 22;
        if (sync && ((!exists && !(ev.flags & disable)) ||
            ((ev.flags & enable) && !(ev.flags & remove_note)) || (ev.fflags & update_qos) ||
            ((ev.fflags & end_ownership) && (!exists || command == sync_wait)))) return 22;
        if (!sync && (!exists || (ev.fflags & update_qos)) &&
            (!(uint32_t(ev.qos) & 0x3f00) || (uint32_t(ev.qos) & 0x22000000))) return 34;

        // filt_wlupdate: EV_EXTIDX_WL_ADDR, MASK, VALUE. arm64/copyio.c
        // copyin_atomic64 uses an aligned 8-byte load, with EINVAL/EFAULT.
        // kevent_register snapshots kn_ext before calling filt_wlattach.
        const uint64_t register_value = ev.ext[3];
        const auto address = ev.ext[1];
        auto new_owner = q.owner;
        bool stale = false;
        if (address) {
            if (address >= GuestMemory::kAddressLimit || address < GuestMemory::kPage) return 14;
            if (address & 7) return 22;
            const auto observed = process_.mem.read_atomic(address, 8);
            if (!observed) return 14;
            const auto expected = ev.ext[3];
            ev.ext[3] = *observed;
            if (exists) std::copy_n(ev.ext, 4, it->event.ext);
            stale = ((expected ^ *observed) & ev.ext[2]) != 0;
            // kern_event.c::filt_wlupdate, ipc_entry.h::ipc_entry_name_mask.
            // A zero owner field leaves the current owner in place.
            const uint32_t name = uint32_t(*observed) & ~3u;
            if (!stale && name && (ev.fflags & discover_owner)) {
                auto* right = entry(name | 3u);
                if (!right || !right->send_refs || !right->port || !right->port->active ||
                    right->port->kind != PortKind::Thread) return 105; // EOWNERDEAD
                new_owner = right->port->thread_object.lock();
                if (!new_owner || new_owner != c.proc.find_thread(right->port->object)) return 105;
            }
        }
        // filt_wlupdate applies END even on ESTALE, and excludes a bound
        // servicer from explicit ownership.
        if ((new_owner.get() == &c.thread && (ev.fflags & end_ownership)) ||
            (new_owner && new_owner->host_schedule == q.bound_schedule)) new_owner.reset();
        if (q.owner != new_owner) {
            if (q.owner) {
                std::lock_guard priorities(q.owner->proc.waiter_priority_mutex);
                q.owner->workloop_qos.erase(id);
                q.owner->refresh_host_schedule();
            }
            q.owner = std::move(new_owner);
            lend_workloop(q);
        }
        if (stale) return ev.fflags & ignore_stale ? 0 : 70;
        if (ev.flags & remove_note) {
            if (sync) it->sync->wake(); // filt_wlupdate(FILT_WLDROP)
            q.notes.erase(it);
            return 0;
        }
        if (sync) {
            // filt_wlattach/touch: a disabled sync knote never becomes a
            // deliverable event. A wake may arrive before or after the wait.
            if (!exists) {
                it = q.notes.insert(q.notes.end(), {ev, false, true});
                it->sync = std::make_shared<Kqueue::SyncWait>();
            }
            if (command == sync_wake) it->sync->wake();
            else if (!it->sync->woken) {
                if (it->sync->waiting) return 18; // kevent_register_wait_prepare: EXDEV
                wait = it->sync;
            }
            return 0;
        }
        if (!exists) {
            it = q.notes.insert(q.notes.end(), {ev, true, false});
            it->event.flags |= clear; // filt_wlattach: consume each thread request once
        }
        auto& saved = it->event;
        if (ev.fflags & update_qos) saved.qos = ev.qos;
        saved.fflags = ev.fflags;
        saved.udata = ev.udata;
        saved.xflags = 0;
        saved.data = 0; // filt_wlprocess: knote_fill_kevent(kn, kev, 0)
        std::copy_n(ev.ext, 4, saved.ext);
        if (!exists) saved.ext[3] = register_value;
        it->active = true;
        it->disabled = (ev.flags & disable) || (it->disabled && !(ev.flags & enable));
        return 0;
    }
    if (ev.flags & remove_note) {
        if (it == q.notes.end()) return soft_delete ? 0 : 2;
        // kern_event.c kevent_register: a disabled EV_DISPATCH2 note
        // produces one delete event when re-enabled (EINPROGRESS now).
        if ((it->event.flags & (dispatch | specific)) == (dispatch | specific) &&
            it->disabled && !(ev.flags & enable)) {
            it->deferred_delete = true;
            return 36;
        }
        q.notes.erase(it);
        return 0;
    }
    if (it == q.notes.end() && !(ev.flags & add)) return 2;
    if (it != q.notes.end() && (it->deferred_delete || it->vanished)) {
        if (ev.flags & enable) {
            it->active = true;
            it->disabled = false;
        }
        return 0;
    }
    if (ev.filter == vnode_filter) {
        // bsd/vfs/vfs_vnops.c::filt_vntouch. The modeled namespace posts
        // DELETE, WRITE (kpi_vfs.c VNOP_WRITE and directory changes), EXTEND
        // (a write that grows the file), ATTRIB, LINK and RENAME. REVOKE
        // (0x40) follows a revoke(2) or forced unmount, neither of which
        // exists here, so it is accepted and never posted.
        if (ev.fflags & ~0x7fu) return unsupported;
        std::shared_ptr<VnodeWatch> watch = it == q.notes.end() ? nullptr : it->vnode_watch;
        int error = c.proc.files.watch_vnode(ev.ident, ev.fflags, watch);
        if (error) return error;
        if (it == q.notes.end()) {
            it = q.notes.insert(q.notes.end(), {ev, false, false});
            it->event.fflags = it->event.xflags = it->event.data = 0;
            if (!automatic_delivery) it->event.qos = 0;
            it->vnode_watch = std::move(watch);
        }
        it->event.udata = ev.udata;
        it->active = it->vnode_watch->pending != 0;
        it->disabled = (ev.flags & disable) || (it->disabled && !(ev.flags & enable));
        return 0;
    }
    if (ev.filter == socket_filter) {
        // uipc_socket.c filt_sockattach/socktouch.
        std::shared_ptr<uint8_t> token;
        SocketWatch watch;
        const auto error = c.proc.files.get_socket_token(c.proc, ev.ident, token, watch, SocketWatch::Filter::Status);
        if (error > 0) return error;
        if (!token) return 22;
        if (error < 0) return unsupported; // a local or control socket
        q.scan.may_watch_network = true;
        if (it == q.notes.end()) {
            it = q.notes.insert(q.notes.end(), {ev, false, false});
            it->event.fflags = it->event.xflags = 0;
            if (!automatic_delivery) it->event.qos = 0;
        } else it->socket_states &= ~(uint32_t(it->socket_watermark) ^ it->socket_states);
        it->socket_token = token;
        it->socket_watch = std::move(watch);
        it->socket_watermark = ev.fflags;
        it->event.udata = ev.udata;
        it->disabled = (ev.flags & disable) || (it->disabled && !(ev.flags & enable));
        return 0;
    }
    if (socket_io) {
        std::shared_ptr<uint8_t> socket_token;
        std::shared_ptr<uint8_t> control_read_note;
        SocketWatch watch;
        const auto socket_error = c.proc.files.get_socket_token(c.proc, ev.ident, socket_token, watch,
            ev.filter == write_filter ? SocketWatch::Filter::Write : SocketWatch::Filter::Read,
            it == q.notes.end() ? &control_read_note : nullptr);
        if (socket_error > 0) return socket_error;
        if (socket_token) {
            // uipc_socket.c filt_soread/filt_sowrite. Unknown notes remain explicit.
            if (ev.fflags & ~1u) return unsupported;
            // Winsock does not expose XNU's remaining send-buffer space.
            // Do not fabricate EVFILT_WRITE's data field. poll/select provide
            // actual write readiness until guest send-buffer accounting exists.
            if (ev.filter == write_filter && !c.proc.files.socket_event(ev.ident, socket_token, true, 1)) return unsupported;
            // All socket families, including local, control and multipath.
            // Once set, retain the conservative hint across disable/delete.
            q.scan.may_watch_network = true;
            if (it == q.notes.end()) it = q.notes.insert(q.notes.end(), {ev, false, false});
            it->socket_token = socket_token;
            it->socket_watch = std::move(watch);
            if (control_read_note) it->control_read_note = std::move(control_read_note);
            it->socket_watermark = ev.fflags & 1 ? ev.data : 0;
            it->event.fflags = it->event.xflags = 0;
            if (!automatic_delivery) it->event.qos = 0;
            it->event.udata = ev.udata;
            it->disabled = (ev.flags & disable) || (it->disabled && !(ev.flags & enable));
            it->socket_delivered.reset();
            return 0;
        }
        if (ev.filter == except_filter) return unsupported; // no socket read callbacks
        PipeWatch pipe;
        const auto error = c.proc.files.watch_pipe(ev.ident, pipe);
        if (error > 0) return error;
        if (pipe.state) {
            if (it == q.notes.end()) {
                it = q.notes.insert(q.notes.end(), {ev, false, false});
                it->event.fflags = it->event.xflags = 0;
                if (!automatic_delivery) it->event.qos = 0;
            }
            it->pipe_watch = std::move(pipe);
            it->pipe_watermark = ev.fflags & 1 ? ev.data : 0; // bsd/sys/event.h NOTE_LOWAT
            it->event.udata = ev.udata;
            it->disabled = (ev.flags & disable) || (it->disabled && !(ev.flags & enable));
            it->pipe_delivered.reset();
            return 0;
        }
        // vfs_vnops.c vn_kqfilter: a regular file. NOTE_LOWAT is not looked at.
        auto file = it == q.notes.end() ? nullptr : it->vnode_watch;
        const int vnode = c.proc.files.watch_file(ev.ident, file);
        if (vnode > 0) return vnode;
        if (!vnode) {
            if (it == q.notes.end()) {
                it = q.notes.insert(q.notes.end(), {ev, false, false});
                it->event.fflags = it->event.xflags = it->event.data = 0;
                if (!automatic_delivery) it->event.qos = 0;
                it->vnode_watch = std::move(file);
            }
            it->event.udata = ev.udata;
            it->disabled = (ev.flags & disable) || (it->disabled && !(ev.flags & enable));
            return 0;
        }
        // kqueue_kqfilter rejects every filter but EVFILT_READ with EINVAL.
        if (ev.filter == write_filter) return c.proc.files.get_kqueue(int(ev.ident)) ? 22 : unsupported;
    }
    if (ev.filter == read_filter) {
        if (auto child = c.proc.files.get_kqueue(int(ev.ident))) {
            // xnu-10002.81.5 kern_event.c kqueue_kqfilter: a kqueue descriptor
            // supports EVFILT_READ only, never inside itself. The ceiling
            // protocol prevents cycles; workq/workloop parents keep no level.
            if (child.get() == &q) return 22;
            if (it == q.notes.end()) {
                if (&q != workq_events_.get() && !dynamic) {
                    if (q.level > 0 && q.level < child->level) return 22;
                    uint16_t level = q.level == 0 ? 2 : q.level;
                    if (level < child->level + 1) {
                        if (child->level + 1 > 10) return 22; // MAX_NESTED_KQ
                        level = uint16_t(child->level + 1);
                    }
                    q.level = level;
                }
                if (child->level == 0) child->level = 1;
                child->watched = true;
                it = q.notes.insert(q.notes.end(), {ev, false, false});
                it->nested = child;
                // filt_kqueue: a child can attach Mach or socket notes while
                // its parent is already asleep. Keep this conservative.
                q.scan.may_watch_mach = true;
                q.scan.may_watch_network = true;
                it->event.fflags = it->event.data = it->event.xflags = 0;
                if (!automatic_delivery) it->event.qos = 0;
            }
            it->event.udata = ev.udata;
            it->disabled = (ev.flags & disable) || (it->disabled && !(ev.flags & enable));
            return 0;
        }
        // xnu-10002.81.5 necp_client.c::necpop_kqfilter/necp_fd_knrtouch:
        // poll on attach and touch. On an ordinary fd only unread clients
        // qualify. Saved input NOTE_LOWAT/data are not the outgoing payload.
        std::shared_ptr<NecpReadSource> source;
        const int error = c.proc.files.get_necp_read_source(ev.ident, source);
        if (error) return error;
        q.scan.may_watch_network = true;
        if (it == q.notes.end()) {
            it = q.notes.insert(q.notes.end(), {ev, false, false});
            it->read_source = source;
            it->event.fflags = it->event.data = it->event.xflags = 0;
            if (!automatic_delivery) it->event.qos = 0;
        }
        it->event.udata = ev.udata;
        it->active = source->file->unread_count != 0;
        it->disabled = (ev.flags & disable) || (it->disabled && !(ev.flags & enable));
        return 0;
    }
    if (ev.filter == proc_filter) {
        // xnu-10002.81.5 bsd/kern/kern_event.c filt_procattach/proctouch:
        // NOTE_TRACK, NOTE_TRACKERR and NOTE_CHILD are ENOTSUP, a process
        // that does not exist is ESRCH, EV_CLEAR is forced and incoming data
        // is ignored; touch replaces the interest set. Only process exit is
        // posted by this kernel (no fork, no exec in place).
        if (it == q.notes.end() && (ev.fflags & 7u)) return 45;
        if (ev.fflags & ~(note_exit | note_exit_status)) return unsupported;
        if (it == q.notes.end()) {
            if (ev.ident > INT32_MAX || !domain_->live_tasks.contains(uint32_t(ev.ident))) return 3;
            auto& target = *domain_->live_tasks.at(uint32_t(ev.ident));
            // filt_procattach: status requires parenthood or cansignal(SIGKILL).
            // All current tasks are direct launchd children, never ptraced.
            // kern_sig.c cansignal_nomac: self, root, or real/effective UID
            // matching real/saved (equal here, no set-id execs).
            // Keep the permission on the knote: a later change of interest
            // must not expose status denied at attach, even after removal.
            const bool allowed = &target == &c.proc || !c.proc.euid() ||
                c.proc.euid() == target.audit_token[3] || c.proc.audit_token[3] == target.audit_token[3];
            if ((ev.fflags & note_exit_status) && !allowed) return 13;
            auto& status = target.kernel.proc_exit_status_;
            if (!status) status = std::make_shared<std::optional<uint16_t>>();
            it = q.notes.insert(q.notes.end(), {ev, false, false});
            it->proc_exit_status = status;
            it->proc_status_allowed = allowed;
            it->event.flags |= clear;
            it->event.data = it->event.fflags = it->event.xflags = 0;
            if (!automatic_delivery) it->event.qos = 0;
            proc_notes_ = true;
        }
        if ((ev.fflags & note_exit_status) && !it->proc_status_allowed) return 13;
        it->proc_interest = ev.fflags;
        it->event.udata = ev.udata;
        it->disabled = (ev.flags & disable) || (it->disabled && !(ev.flags & enable));
        return 0;
    }
    if (ev.filter == signal_filter) {
        // xnu-10002.81.5 bsd/kern/kern_sig.c filt_sigattach/signaltouch:
        // only future posts count. Touch preserves the count, even while disabled.
        if (it == q.notes.end()) {
            it = q.notes.insert(q.notes.end(), {ev, false, false});
            it->event.flags |= clear;
            it->event.data = it->event.fflags = it->event.xflags = 0;
            if (!automatic_delivery) it->event.qos = 0;
            if (ev.ident < signal_posts_.size()) it->signal_seen = signal_posts_[ev.ident];
        }
        it->event.udata = ev.udata;
        it->disabled = (ev.flags & disable) || (it->disabled && !(ev.flags & enable));
        return 0;
    }
    if (ev.filter == timer_filter) {
        // kern_event.c filt_timervalidate/attach/touch. Absolute Mach deadlines
        // and leeway are already in CNTVCT units. Firing at the deadline is
        // within the allowed coalescing window.
        const bool exists = it != q.notes.end();
        if (exists && ((ev.fflags ^ it->event.fflags) & timer_absolute)) return 22;
        uint64_t deadline, interval, leeway;
        if (auto error = timer_parameters(ev, deadline, interval, leeway)) return error;
        if (dynamic && ev.qos && (!(ev.qos & 0x3f00) || (ev.qos & 0x22000000))) return 34;
        if (ev.fflags & timer_continuous) {
            if (!ensure_calendar_listener()) return unsupported;
            domain_->continuous_timer_owners.insert(this);
        }
        if (!timer_service_.joinable()) {
            try { timer_service_ = std::thread(&Kernel::service_timers, this); }
            catch (const std::system_error&) { return 12; }
        }
        if (!exists) {
            it = q.notes.insert(q.notes.end(), {ev, false, false});
            it->event.flags |= clear;
            if (ev.fflags & timer_absolute) it->event.flags |= once;
            it->event.xflags = 0;
            if (!automatic_delivery) it->event.qos = 0;
        }
        auto& saved = it->event;
        if (dynamic && ev.qos) saved.qos = ev.qos;
        saved.data = int64_t(deadline);
        saved.ext[0] = interval; // internal only: the delivered ext[0] is zero
        saved.udata = ev.udata;
        saved.fflags = ev.fflags;
        saved.ext[1] = leeway;
        it->disabled = (ev.flags & disable) || (it->disabled && !(ev.flags & enable));
        it->active = deadline <= Cpu::counter_ticks();
        return 0;
    }
    if (ev.filter == mach_port_filter) {
        // xnu-10002.81.5 osfmk/ipc/ipc_pset.c filt_machportattach/touch.
        if (it == q.notes.end()) {
            const auto* e = entry(uint32_t(ev.ident));
            if (!e) return 2;
            if (!e->is_pset && (!e->receive || e->port->special_reply)) return 45;
        } else if ((it->event.fflags ^ ev.fflags) & 0x8002) return 22; // RCV_MSG / SYNC_PEEK
        // filt_machportprocess forwards MACH_MSG_STRICT_REPLY (0x200).
        // ipc_kmsg_copyout_header links a reply context only with a live voucher.
        if (ev.fflags & ~(0x0f000000u | 0x800u | 0x200u | 0x0eu)) return unsupported;
        q.scan.may_watch_mach = true;
    }
    if (ev.filter == memory_filter) {
        // kern_memorystatus_notify.c memorystatus_knote_register rejects
        // unknown bits on attach. filt_memorystatustouch masks them on update.
        if (it == q.notes.end() && (ev.fflags & ~(pressure_mask | msl_mask))) return 45; // ENOTSUP
        // memorystatus_knote_register (kern_memorystatus_notify.c:395) attaches any
        // note within EVFILT_MEMORYSTATUS_ALL_MASK on iOS. Events come only from
        // memorystatus level transitions (memorystatus_warn/critical) and from
        // the memory limit of the task itself. This kernel has no compressor, by
        // which XNU tells the level of the system: only the limit is watched.
        ev.fflags &= pressure_mask | msl_mask;
        if (!timer_service_.joinable()) {
            try { timer_service_ = std::thread(&Kernel::service_timers, this); }
            catch (const std::system_error&) { return 12; }
        }
        if (!footprint_check_at_) {
            footprint_check_at_ = Cpu::counter_ticks() + footprint_interval;
            timer_cv_.notify_one();
        }
    }
    bool active = (ev.filter == user_filter && (ev.fflags & trigger)) || (it != q.notes.end() && it->active);
    bool disabled = (ev.flags & disable) || (!(ev.flags & enable) && it != q.notes.end() && it->disabled);
    if (it == q.notes.end()) {
        Kevent saved = ev;
        if (!automatic_delivery) saved.qos = 0; // knote_reset_priority: kqfile -> unspecified
        saved.xflags = 0;
        if (ev.filter == memory_filter || ev.filter == filesystem_filter) {
            // xnu-10002.81.5 vfs/vfs_subr.c filt_fsattach forces EV_CLEAR,
            // ignores input data and monitors only future vfs_event_signal
            // calls. This guest has static read-only mounts for its lifetime.
            // filt_memorystatusattach: force EV_CLEAR and ignore input data/ext.
            // In xnu-10002.81.5 the targeted MSL sender is the privileged
            // DEBUG/DEVELOPMENT sysctl; registration alone posts no event.
            saved.flags |= clear;
            saved.data = 0;
            std::fill(std::begin(saved.ext), std::end(saved.ext), 0);
        }
        q.notes.push_back({saved, active, disabled});
        if (ev.filter == mach_port_filter) q.notes.back().receive_id = entry(uint32_t(ev.ident))->receive_id;
        if (ev.filter == memory_filter) q.notes.back().signal_seen = footprint_warnings_;
        return 0;
    }
    auto& old = it->event;
    // vfs_subr.c filt_fstouch replaces the subscription mask.
    if (ev.filter == memory_filter || ev.filter == filesystem_filter) old.fflags = ev.fflags;
    else if (ev.filter == mach_port_filter) {
        old.fflags = ev.fflags;
        old.ext[0] = ev.ext[0];
        old.ext[1] = ev.ext[1];
    }
    else {
        const auto bits = ev.fflags & 0x00ffffff;
        switch (ev.fflags >> 30) {
        case 1: old.fflags &= bits; break;
        case 2: old.fflags |= bits; break;
        case 3: old.fflags = bits; break;
        }
        old.data = ev.data;
    }
    old.udata = ev.udata;
    it->active = active;
    it->disabled = disabled;
    return 0;
}

// xnu-10002.81.5 osfmk/arm/arm_timer.c timer_queue_assign and
// timer_set_deadline: the hardware timer is set again only for a deadline that
// comes before all others, by the thread that arms it. A run loop can arm and
// cancel a timer ten thousand times a second. Waking the service for each took
// the lock that every Mach call needs, and found the timer cancelled.
void Kernel::timer_armed(uint64_t deadline) {
    if (deadline >= timer_sleeps_until_) return;
    timer_sleeps_until_ = deadline;
    const auto now = Cpu::counter_ticks();
    if (deadline <= now) return timer_cv_.notify_one();
    const auto ticks = std::min<uint64_t>(deadline - now, 86400ull * 24000000); // as in service_timers
    timer_cv_.wake_at(std::chrono::steady_clock::now() + std::chrono::nanoseconds((ticks * 125 + 2) / 3));
}

void Kernel::stop_timer_service() {
    {
        std::lock_guard lock(mutex_);
        timers_stopping_ = true;
        timer_cv_.notify_one();
    }
    if (timer_service_.joinable()) timer_service_.join();
}

// kern/mk_timer.c mk_timer_expire: send one mk_timer_expire_msg_t per arm
// (header + uint64 unused[3] = 48 bytes, COPY_SEND to the timer port,
// msgh_id 0) and disarm. Receiver view: local = PORT_SEND, no reply port.
// mk_timer_create_trap gives the port one preallocated message, and
// ipc_kmsg.c ipc_kmsg_get_from_kernel fails with MACH_SEND_NO_BUFFER while
// that one is in use: a timer that goes off again before anybody has received
// the last message sends nothing. Run loops arm the timers of modes they are
// not in.
void Kernel::expire_mk_timer(Port& port) {
    if (port.timer_message_in_transit || std::ranges::any_of(port.queue, &MachMessage::preallocated)) return;
    MachMessage msg;
    msg.preallocated = true;
    msg.bytes.assign(48, 0);
    const uint32_t bits = 17u << 8, size = 48; // MACH_MSG_TYPE_PORT_SEND as local
    std::memcpy(msg.bytes.data(), &bits, 4);
    std::memcpy(msg.bytes.data() + 4, &size, 4);
    std::memcpy(msg.bytes.data() + 12, &port.receiver_name, 4);
    queue_message(port, std::move(msg));
    if (port.receiver) port.receiver->notify_event_queues(EventSource::Mach); // wakes the receivers too
}

void Kernel::fire_mk_timers(uint64_t now, std::optional<uint64_t>& next) {
    for (auto it = mk_timers_.begin(); it != mk_timers_.end();) {
        auto port = it->first.lock();
        if (!port || !port->active) { it = mk_timers_.erase(it); continue; }
        auto& timer = it->second;
        if (timer.armed && timer.deadline <= now) {
            timer.armed = false;
            expire_mk_timer(*port);
        } else if (timer.armed && (!next || timer.deadline < *next)) {
            next = timer.deadline;
        }
        ++it;
    }
}

// xnu-10002.81.5 osfmk/kern/ledger.c ledger_check_new_balance and task.c task_footprint_exceeded: a task whose
// footprint rises above PHYS_FOOTPRINT_WARNING_LEVEL (80) percent of its limit is told once, and again only after
// it was below it. XNU looks at every change of the ledger, this one once in a while. A device ends a task that
// goes over its limit; here it runs on.
void Kernel::check_footprint(uint64_t now, std::optional<uint64_t>& next) {
    if (!footprint_check_at_) return;
    if (footprint_check_at_ <= now) {
        footprint_check_at_ = now + footprint_interval;
        const auto limit = uint64_t(std::max(memory_limit(!memory_limits || memory_limits->priority >= 100), 0)) << 20;
        SurfaceLedger surfaces;
        if (limit && surface_ledger(*domain_, process_.pid, surfaces)) {
            const auto footprint = surfaces.task_footprint(process_.mem.task_usage().internal);
            const bool above = footprint > limit / 100 * 80;
            if (above && !footprint_warned_) {
                ++footprint_warnings_;
                std::fprintf(stderr, "[memory] pid %u uses %llu MB of its %llu MB: told\n", process_.pid,
                             (unsigned long long)(footprint >> 20), (unsigned long long)(limit >> 20));
                notify_event_queues();
            }
            footprint_warned_ = above;
        }
    }
    if (!next || footprint_check_at_ < *next) next = footprint_check_at_;
}

void Kernel::service_timers() {
    std::optional<IpcMutex::Scope> tag;
    if (IpcMutex::tracing) tag.emplace(IpcMutex::Context{IpcMutex::Kind::Timer, process_.pid});
    // kern_event.c filt_timerarm/expire/detach. Discover the current arm
    // under the queue lock after every wake, including a rearm or deletion.
    std::unique_lock lock(mutex_);
    while (!timers_stopping_ && !process_.exiting) {
        std::optional<uint64_t> next;
        const uint64_t now = Cpu::counter_ticks();
        fire_mk_timers(now, next);
        if (const auto ends = fire_interval_timers(now, next)) {
            lock.unlock();
            process_.request_signal_exit(ends);
            return;
        }
        // task_policy.c per-thread CPU usage monitor (process_calls.cpp).
        if (const auto at = cpu_monitor_check_at_.load(std::memory_order_relaxed)) {
            if (at <= now) {
                if (auto exceeded = check_cpu_monitor(now, next)) {
                    lock.unlock();
                    process_.record_fault(Fault{*exceeded + " is not implemented"});
                    process_.request_exit(134);
                    return;
                }
            } else if (!next || at < *next) {
                next = at;
            }
        }
        check_footprint(now, next);
        // pthread_workqueue.c workq_schedule_delayed_thread_creation.
        if (const auto at = workqueue_recheck_at_.load(std::memory_order_relaxed); at && at <= now)
            recheck_workqueue();
        if (const auto at = workqueue_recheck_at_.load(std::memory_order_relaxed); at && (!next || at < *next))
            next = at;
        // pthread_workqueue.c workq_kill_old_threads_call.
        if (workqueue_reap_at_ && workqueue_reap_at_ <= now) {
            workqueue_reap_at_ = 0;
            reap_idle_workers(0);
        }
        if (workqueue_reap_at_ && (!next || workqueue_reap_at_ < *next)) next = workqueue_reap_at_;
        for (auto it = timer_queues_.begin(); it != timer_queues_.end();) {
            auto q = it->first.lock();
            bool armed = false, fired = false;
            if (q && !q->draining) {
                for (auto& note : q->notes) {
                    if (note.event.filter != timer_filter || note.deferred_delete) continue;
                    // Keep the weak queue registration while a repeating timer
                    // awaits delivery. It needs no wake until filt_timerprocess.
                    if (note.event.ext[0] && !(note.event.flags & once)) armed = true;
                    if (note.active || (!note.event.data && !(note.event.fflags & timer_absolute))) continue;
                    const auto deadline = uint64_t(note.event.data);
                    if (deadline <= now) {
                        note.active = fired = true;
                    } else {
                        armed = true;
                        // XNU filt_timerarm gives NOTE_CRITICAL precedence over
                        // NOTE_BACKGROUND. timer_call_enter_internal records a
                        // soft deadline and a saturating hard deadline. For
                        // background timers use the caller's explicit leeway:
                        // another wake may service it after its soft deadline.
                        const auto urgency = note.event.fflags & (timer_critical | timer_background);
                        const uint64_t slack = urgency == timer_background ? note.event.ext[1] : 0;
                        const auto wake = deadline + std::min(slack, UINT64_MAX - deadline);
                        if (!next || wake < *next) next = wake;
                    }
                }
                if (fired && q->watched && !notify_event_queues() && !process_.exiting) {
                    // A parent queue's EVFILT_READ on this kqueue became ready.
                    lock.unlock();
                    process_.record_fault(Fault{"EVFILT_TIMER could not schedule nested kqueue worker"});
                    process_.request_exit(134);
                    return;
                }
                if (fired) {
                    const auto id = it->second;
                    const bool scheduled = q == workq_events_ ? redrive_workq() :
                        !id || redrive_workloop(process_, id, *q);
                    cv_.notify_queue(q->scan);
                    if (!scheduled && !process_.exiting) {
                        lock.unlock();
                        process_.record_fault(Fault{"EVFILT_TIMER could not schedule event worker"});
                        process_.request_exit(134);
                        return;
                    }
                }
            }
            if (armed) ++it;
            else it = timer_queues_.erase(it);
        }
        if (!next) {
            timer_sleeps_until_ = UINT64_MAX;
            timer_cv_.wait(lock, nullptr);
        } else {
            const auto current = Cpu::counter_ticks();
            if (*next <= current) continue;
            // 24 MHz, 125/3 ns per tick. Bound the host wait to avoid
            // duration overflow for distant unsigned Mach deadlines.
            const auto ticks = std::min<uint64_t>(*next - current, 86400ull * 24000000);
            const auto wake = std::chrono::steady_clock::now() + std::chrono::nanoseconds((ticks * 125 + 2) / 3);
            timer_sleeps_until_ = *next;
            timer_cv_.wait(lock, &wake);
        }
        timer_sleeps_until_ = 0;
    }
}

// kq_count: knotes on the kqueue's queue, i.e. activated, enabled and not yet
// delivered. Callers refresh level-triggered descriptor notes first.
static int64_t queued_events(const Kqueue& q) {
    int64_t pending = 0;
    for (const auto& note : q.notes)
        if (note.active && !note.disabled && !note.sync_ipc) ++pending;
    return pending;
}

std::pair<int64_t, int32_t> Kernel::kqueue_stat(Kqueue& q) {
    std::lock_guard lock(mutex_);
    refresh_event_notes(q);
    const int64_t pending = queued_events(q);
    // kern_event.c kqueue_stat: KQ_KEV_QOS / KQ_KEV64 / user64_kevent.
    const int32_t block = int32_t(event_size(q.first_abi.value_or(EventABI::Legacy)));
    return {pending, block};
}

bool Kernel::refresh_event_notes(Kqueue& q, EventSource source, const Kevent* registration) {
    // xnu-10002.81.5 ipc_mqueue_post and kern_event.c filt_kqueue:
    // only Mach knotes and nested queues can observe a Mach post. Both
    // set this sticky bit on attach, even if the child is still empty.
    if (source == EventSource::Mach && !q.scan.may_watch_mach) return false;
    if (source == EventSource::Network && !q.scan.may_watch_network) return false;
    bool changed = false;
    for (auto it = q.notes.begin(); it != q.notes.end();) {
        auto current = it++;
        auto& note = *current;
        // XNU 10002.81.5 bsd/kern/kern_event.c kevent_register and
        // kq_find_knote_and_kq_lock: attach/touch concerns the matching
        // knote, not every descriptor on the kqueue. FD reuse can invalidate
        // several udata-specific registrations, so recheck all for this key.
        if (registration && (note.event.filter != registration->filter ||
                             note.event.ident != registration->ident)) continue;
        // XNU 10002.81.5 ipc_mqueue_post posts to the receive port's
        // ip_klist and its sets. A Mach post cannot change socket, pipe,
        // vnode or process state. Propagate through nested kqueues, but
        // leave unrelated network probes to their own event or a full scan.
        // XNU 10002.81.5 bsd/kern/uipc_socket2.c sowakeup and
        // soevent: post to socket/receive/send knotes. Do not poll pipes,
        // vnodes or Mach ports when only network readiness has changed.
        if ((source == EventSource::Mach && note.event.filter != mach_port_filter) ||
            (source == EventSource::Network && !note.socket_token && note.read_source.expired())) {
            if (note.event.filter == read_filter && !note.deferred_delete) {
                if (auto child = note.nested.lock()) {
                    refresh_event_notes(*child, source);
                    const bool ready = queued_events(*child) > 0;
                    changed |= ready != note.active;
                    note.active = ready;
                }
            }
            continue;
        }
        if ((note.event.filter == read_filter || note.event.filter == write_filter || note.event.filter == except_filter ||
             note.event.filter == vnode_filter || note.event.filter == socket_filter) && !note.deferred_delete) {
            // necp_fd_knrprocess rechecks POLLIN before delivery. Ordinary
            // client ADD primes its own result without posting to this fd.
            if (const auto state = note.event.filter == socket_filter ?
                    process_.files.socket_state(note) : std::nullopt) {
                const bool ready = socket_status(note, *state, note.event);
                changed |= ready != note.active;
                note.active = ready;
            } else if (const auto socket = note.socket_token && note.event.filter != socket_filter ?
                    process_.files.socket_event(note, note.event.filter == write_filter) : std::nullopt) {
                const bool ready = socket->ready && note.socket_delivered != socket->sequence;
                changed |= ready != note.active;
                note.active = ready;
                note.event.data = socket->bytes;
                note.event.fflags = socket->error;
                if (socket->eof) note.event.flags |= eof;
            } else if (note.vnode_watch && !note.vnode_watch->descriptor.expired()) {
                bool ready = note.vnode_watch->pending != 0;
                if (note.event.filter != vnode_filter) // level triggered, but for EV_CLEAR
                    ready = (ready || !(note.event.flags & clear)) &&
                        process_.files.file_data(*note.vnode_watch, note.event.filter == write_filter) != 0;
                changed |= ready != note.active;
                note.active = ready;
            } else if (const auto pipe = note.pipe_watch.state ? KernelFiles::pipe_event(
                       note.pipe_watch, note.event.filter == write_filter, note.pipe_watermark) : std::nullopt) {
                const bool ready = pipe->ready && note.pipe_delivered != pipe->sequence;
                changed |= ready != note.active;
                note.active = ready;
                note.event.data = pipe->bytes;
                if (pipe->eof) note.event.flags |= eof;
            } else if (auto source = note.read_source.lock()) {
                if (note.active && !source->file->unread_count) { note.active = false; changed = true; }
            } else if (auto child = note.nested.lock()) {
                // kern_event.c filt_kqueue: active while the watched queue has
                // queued events. Levels bound this recursion (no cycles).
                refresh_event_notes(*child);
                const bool ready = queued_events(*child) > 0;
                changed |= ready != note.active;
                note.active = ready;
            } else if (note.event.flags & vanish) {
                changed |= !note.active;
                note.active = note.vanished = true;
            } else {
                q.notes.erase(current); // kern_event.c::knote_fdclose, no KN_REQVANISH
                changed = true;
            }
            continue;
        }
        if (note.event.filter == proc_filter && !note.deferred_delete) {
            // kern_event.c filt_proc(NOTE_EXIT) from proc_exit: the requested
            // NOTE_EXIT, EV_EOF and EV_ONESHOT; kn_data stays 0 without
            // NOTE_EXITSTATUS. The target left live_tasks in terminate_space.
            if (!note.active && note.proc_exit_status && note.proc_exit_status->has_value()) {
                note.event.fflags = note.proc_interest & (note_exit | note_exit_status);
                if (note.event.fflags & note_exit_status) note.event.data = **note.proc_exit_status;
                if (note.event.fflags) note.active = changed = true;
                note.event.flags |= eof | once;
            }
            continue;
        }
        if (note.event.filter == memory_filter && !note.deferred_delete) {
            if (note.signal_seen != footprint_warnings_) {
                note.signal_seen = footprint_warnings_;
                // kern_memorystatus_notify.c memorystatus_warn_process, not macOS: the first of these that is asked for.
                for (const uint32_t bit : {0x10u /* PROC_LIMIT_WARN */, 4u /* PRESSURE_CRITICAL */, 2u /* PRESSURE_WARN */})
                    if (note.event.fflags & bit) { note.memory_event = bit; break; }
            }
            const bool ready = note.memory_event != 0;
            changed |= ready != note.active;
            note.active = ready;
        }
        if (note.event.filter == signal_filter && !note.deferred_delete && note.event.ident < signal_posts_.size()) {
            // kern_sig.c filt_signal: kn_hook32 increments for every matching post.
            const bool ready = note.signal_seen != signal_posts_[note.event.ident];
            changed |= ready != note.active;
            note.active = ready;
        }
        if (note.event.filter != mach_port_filter || note.deferred_delete) continue;
        const auto name = uint32_t(note.event.ident);
        const auto* e = entry(name);
        // xnu-10002.81.5 ipc_mqueue_changed -> kern_event.c knote_vanish:
        // a kqfile may not scan until a moved receiver has returned under
        // the same send name. The old attachment is still terminal.
        const bool dead = !e || e->receive_id != note.receive_id ||
                          (!e->is_pset && (!e->receive || !e->port->active));
        if (dead) {
            // xnu bsd/kern/kern_event.c knote_vanish: requested VANISHED
            // produces a terminal dispatch2 event; legacy listeners see EOF.
            if (note.event.flags & vanish) note.vanished = true;
            else note.event.flags |= eof | once;
        }
        // ipc_pset.c filt_machport_filter_result peeks at the prepost.
        // Delivery looks up and rotates the member under the same lock.
        const bool ready = dead || (e->is_pset ? !e->ready_members.empty() : !e->port->queue.empty());
        changed |= ready != note.active;
        note.active = ready;
    }
    return changed;
}

void Kernel::notify_event_queues(Cpu& cpu, EventSource source) {
    // An exiting process starts no workers; its threads are being stopped.
    if (!notify_event_queues(source) && !process_.exiting)
        cpu.fault("kevent could not schedule event worker", cpu.pc() - 4, 0);
}

void Kernel::file_events_changed(Cpu& cpu) {
    std::lock_guard lock(mutex_);
    notify_event_queues(cpu);
}

void Kernel::route_events_changed(Cpu& cpu) {
    // raw_input/sorwakeup can activate a different task's route socket.
    std::lock_guard lock(mutex_);
    for (const auto& [pid, task] : domain_->live_tasks)
        if (!task->exiting && task->files.watches_routes()) task->kernel.notify_event_queues(cpu);
}

void Kernel::peer_files_closed() {
    std::lock_guard lock(mutex_);
    for (const auto& [pid, task] : domain_->live_tasks)
        if (!task->exiting) task->kernel.notify_event_queues(EventSource::All);
}

void Kernel::async_events_changed(const char* source, EventSource event) {
    bool failed;
    {
        std::lock_guard lock(mutex_);
        failed = !process_.exiting && !notify_event_queues(event);
    }
    if (failed) {
        process_.record_fault({std::string(source) + " kevent could not schedule event worker", 0, 0});
        process_.request_exit(134);
    }
}

bool Kernel::notify_event_queues(EventSource source) {
    bool scheduled = true;
    for (auto& [id, q] : workloops_) {
        if (refresh_event_notes(*q, source) && !redrive_workloop(process_, id, *q))
            scheduled = false;
    }
    if (workq_events_ && refresh_event_notes(*workq_events_, source) && !redrive_workq())
        scheduled = false;
    // XNU 10002.81.5 ipc_mqueue.c ipc_mqueue_post and kern_event.c
    // knote_post / knote_activate: a Mach post can wake port, set and
    // nested queue subscribers, not an unrelated socket-only scanner.
    cv_.notify_all(source);
    return scheduled;
}

// kern_event.c kevent_process, filt_userprocess: consume each deliverable
// note once in this scan, applying its removal, clear or dispatch disposition.
// Both callers refresh under mutex_ before sizing / collecting the batch.
// The delivered descriptor is still rechecked below for concurrent I/O.
int Kernel::collect_events(Kqueue& queue, Kevent* out, int capacity, EventData& data, unsigned bucket) {
    auto& notes = queue.notes;
    int count = 0;
    for (auto it = notes.begin(); it != notes.end() && count < capacity;) {
        auto current = it++;
        if (current->disabled || !current->active) continue;
        if (bucket && Kqueue::bucket_for(current->event.qos) != bucket) continue;
        const bool dispatch2 = (current->event.flags & (dispatch | specific)) == (dispatch | specific);
        if (current->deferred_delete || current->vanished) {
            // kern_event.c knote_process: the terminal event has no payload.
            Kevent ev{};
            ev.ident = current->event.ident;
            ev.filter = current->event.filter;
            ev.udata = current->event.udata;
            ev.qos = current->event.qos;
            ev.flags = dispatch | specific | once | (current->deferred_delete ? remove_note : vanish);
            out[count++] = ev;
            notes.erase(current);
            continue;
        }
        Kevent output = current->event;
        output.flags &= ~vanish; // registration request, only set on the terminal event
        if (output.filter == socket_filter) {
            // filt_sockprocess calls filt_sockev_common again with the
            // socket locked. Do not pair stale flags with a new sequence
            // if close, dup2 or shutdown intervened after the queue scan.
            const auto state = process_.files.socket_state(*current);
            if (!state || !socket_status(*current, *state, output)) continue;
            current->socket_states |= output.fflags;
            current->socket_delivered = state->write_sequence;
        } else if (current->socket_token) {
            auto socket = process_.files.socket_event(*current, output.filter == write_filter);
            if (!socket || !socket->ready) continue;
            output.data = socket->bytes;
            output.fflags = socket->error;
            if (socket->eof) output.flags |= eof;
            if (output.flags & clear) current->socket_delivered = socket->sequence;
        } else if (current->vnode_watch && output.filter != vnode_filter) {
            output.data = process_.files.file_data(*current->vnode_watch, output.filter == write_filter);
            if (!output.data) { current->active = false; continue; }
            if (output.flags & clear) current->vnode_watch->pending = 0;
        } else if (current->pipe_watch.state) {
            const auto pipe = KernelFiles::pipe_event(current->pipe_watch, output.filter == write_filter,
                                                      current->pipe_watermark);
            if (!pipe || !pipe->ready) continue;
            output.data = pipe->bytes;
            if (pipe->eof) output.flags |= eof;
            if (output.flags & clear) current->pipe_delivered = pipe->sequence;
        } else if (auto child = current->nested.lock()) {
            // kern_event.c filt_kqprocess: data is the watched kq_count.
            output.data = queued_events(*child);
            output.fflags = 0;
            if (!output.data) { current->active = false; continue; }
        } else if (output.filter == vnode_filter) {
            auto& pending = current->vnode_watch->pending;
            output.fflags = (output.flags & clear) ? pending.exchange(0) : pending.load();
        } else if (output.filter == memory_filter) {
            output.fflags = std::exchange(current->memory_event, 0u); // knote_fill_kevent, EV_CLEAR
        } else if (output.filter == signal_filter) {
            // kern_sig.c filt_signalprocess: read and clear this knote's count.
            const uint32_t posted = signal_posts_[output.ident];
            output.data = uint32_t(posted - current->signal_seen);
            current->signal_seen = posted;
        } else if (output.filter == timer_filter) {
            // kern_event.c filt_timerprocess: report all elapsed periods.
            // The next deadline stays aligned to the original arm time.
            if (process_.opts.trace_kernel)
                std::fprintf(stderr, "[timer] ident=%llu deadline=%llu delivered=%llu\n",
                    (unsigned long long)output.ident, (unsigned long long)output.data,
                    (unsigned long long)Cpu::counter_ticks());
            const uint64_t deadline = uint64_t(output.data), interval = output.ext[0];
            output.ext[0] = output.fflags = 0;
            output.data = 1;
            if (interval) {
                const uint64_t now = Cpu::counter_ticks();
                const uint64_t elapsed = now > deadline ? now - deadline : 0;
                output.data = int64_t(1 + elapsed / interval);
                if (!(output.flags & once)) {
                    const uint64_t until_next = interval - elapsed % interval;
                    current->event.data = int64_t(now + std::min(until_next, UINT64_MAX - now));
                    timer_armed(uint64_t(current->event.data));
                }
            } else current->event.data = 0;
        } else if (output.filter == mach_port_filter) {
            if (output.flags & eof) { output.fflags = 0; output.data = 0; }
            else if (!deliver_port_event(output, data)) {
                current->active = false;
                continue;
            }
        }
        out[count++] = output;
        if ((current->event.flags & once) && dispatch2) {
            current->deferred_delete = current->disabled = true;
            current->active = false;
        } else if (current->event.flags & once) notes.erase(current);
        else {
            if (current->event.flags & clear) current->active = false;
            if (current->event.flags & dispatch) current->disabled = true;
        }
    }
    return count;
}

void Kqueue::SyncWait::wake() {
    woken = true;
    if (loan) loan->end();
}

void Kernel::lend_workloop(Kqueue& q) {
    if (!q.active_sync_waits) return;
    for (const auto& note : q.notes)
        if (note.sync && note.sync->loan) note.sync->loan->pass(q.owner ? q.owner->host_schedule : q.bound_schedule);
}

// kern_event.c kevent_internal: copy in each change before writing its receipt.
// Parking and ordinary syscalls share the same registration and copyout order.
int Kernel::apply_changes(Cpu& c, const std::shared_ptr<Kqueue>& q, uint64_t id, bool dynamic, bool workq,
                          uint64_t changes, int nchanges, uint64_t outputs, int capacity, int& count,
                          IpcLock* wait_lock, EventABI abi, WorkloopTraceContext* trace) {
    const size_t stride = event_size(abi);
    for (int i = 0; i < nchanges; ++i) {
        Kevent ev{};
        const auto address = changes + uint64_t(i) * stride;
        if (abi != EventABI::Qos) {
            WideEvent record{};
            if (!c.proc.mem.read(address, &record, stride)) return 14;
            const auto& rec = record.base;
            ev.ident = rec.ident; ev.filter = rec.filter; ev.flags = rec.flags;
            ev.fflags = rec.fflags; ev.data = rec.data; ev.udata = rec.udata;
            ev.ext[0] = record.ext[0]; ev.ext[1] = record.ext[1];
        } else if (!c.proc.mem.read(address, &ev, sizeof ev)) return 14;
        const uint32_t raw_flags = ev.flags;
        const uint32_t raw_fflags = ev.fflags;
        const bool trace_change = dynamic && ev.filter == workloop_filter && workloop_trace_enabled();
        if (c.proc.opts.trace_kernel)
            std::fprintf(stderr, "[kevent] id=%llx ident=%llx filter=%d flags=%#x fflags=%#x qos=%#x data=%lld\n",
                         (unsigned long long)id, (unsigned long long)ev.ident, int(ev.filter),
                         unsigned(ev.flags), ev.fflags, unsigned(ev.qos), (long long)ev.data);
        ev.flags &= ~0xf000; // kevent_modern_copyin: strip EV_SYSFLAGS
        std::shared_ptr<Kqueue::SyncWait> previous_wait;
        if (trace_change) {
            const auto old = std::find_if(q->notes.begin(), q->notes.end(), [&](const auto& note) {
                return matching_workloop_note(note, ev);
            });
            if (old != q->notes.end()) previous_wait = old->sync;
        }
        std::shared_ptr<Kqueue::SyncWait> wait;
        int error = change_note(c, *q, ev, id, dynamic, dynamic || workq, wait);
        if (trace_change) {
            const int notes_after = matching_workloop_notes(*q, &ev);
            WorkloopTraceRecord record{};
            record.id = id; record.queue = trace_queue_token(q.get()); record.pid = c.proc.pid;
            record.tid = c.thread.pthread_self(); record.index = uint32_t(i);
            record.call_id = trace ? trace->call_id : 0;
            record.ident = ev.ident; record.filter = ev.filter; record.flags = ev.flags;
            record.fflags = ev.fflags; record.raw_flags = raw_flags; record.raw_fflags = raw_fflags;
            record.qos = uint32_t(ev.qos); record.result = error; record.nchanges = nchanges; record.outputs = capacity;
            record.matching_notes = notes_after; record.present = notes_after != 0;
            record.kind = uint8_t(WorkloopTraceKind::change);
            record.owner = q->owner ? q->owner->pthread_self() : 0; record.bound = q->bound_thread;
            record.params_live = q->params_live();
            const auto mapped = workloops_.find(id);
            record.map_present = mapped != workloops_.end() && mapped->second == q;
            const auto& traced_wait = wait ? wait : previous_wait;
            if (traced_wait) { record.sync_waiting = traced_wait->waiting; record.sync_woken = traced_wait->woken; }
            record_workloop(record);
        }
        if (trace_change && trace && error == 2) trace->dump = true;
        if (error == unsupported) {
            c.fault("kevent filter " + std::to_string(ev.filter) + " flags " + std::to_string(ev.flags)
                    + " fflags " + std::to_string(ev.fflags) + " is not implemented", c.pc() - 4, 0);
            return -1;
        }
        refresh_event_notes(*q, EventSource::All, &ev);
        if (workq && !redrive_workq()) {
            c.fault("kevent_qos could not schedule workqueue worker", c.pc() - 4, 0);
            return -1;
        }
        auto erase_workloop = [&] {
            if (!workloops_.erase(id) || !workloop_trace_enabled()) return;
            WorkloopTraceRecord record{};
            record.id = id; record.queue = trace_queue_token(q.get()); record.pid = c.proc.pid;
            record.tid = c.thread.pthread_self(); record.index = uint32_t(i);
            record.call_id = trace ? trace->call_id : 0;
            record.kind = uint8_t(WorkloopTraceKind::map_erase);
            record.owner = q->owner ? q->owner->pthread_self() : 0;
            record_workloop(record);
        };
        if (dynamic) {
            // A registered knote retains its workloop; the syscall drops its
            // lookup reference on return. A bare lookup has no lasting ref.
            if (!redrive_workloop(c.proc, id, *q)) {
                c.fault(workqueue_open ? "kevent_id could not create a bound workloop worker (" + worker_error_ + ")"
                                       : "kevent_id armed a workloop before workq_open", c.pc() - 4, id);
                return -1;
            }
            if (!q->workloop_in_use()) {
                erase_workloop();
            } else {
                const bool inserted = !workloops_.contains(id);
                workloops_[id] = q;
                if (inserted && workloop_trace_enabled()) {
                    WorkloopTraceRecord record{};
                    record.id = id; record.queue = trace_queue_token(q.get()); record.pid = c.proc.pid;
                    record.tid = c.thread.pthread_self(); record.index = uint32_t(i);
                    record.call_id = trace ? trace->call_id : 0;
                    record.kind = uint8_t(WorkloopTraceKind::map_insert); record.result = 0;
                    record.matching_notes = int(q->notes.size()); record.present = 1; record.map_present = 1;
                    record.bound = q->bound_thread; record.owner = q->owner ? q->owner->pthread_self() : 0;
                    record.params_live = q->params_live();
                    record_workloop(record);
                }
            }
        }
        if (!error && ev.filter == timer_filter) {
            timer_queues_[q] = dynamic ? id : 0;
            timer_cv_.notify_one();
        }
        // xnu-10002.81.5 bsd/kern/kern_event.c filt_wlupdate:
        // NOTE_WL_SYNC_WAKE / FILT_WLDROP need a wake only for an
        // installed waiter. An unbound dynamic workloop has no scanning
        // servicer (kevent_id requires a binding). redrive_workloop above
        // already notifies when it posts a worker request. Do not make
        // unrelated file kqueues reacquire the IPC mutex for this update.
        // active_sync_waits includes a waiter retained across knote removal.
        if (!dynamic || ev.filter != workloop_filter || q->bound_thread || q->active_sync_waits) {
            if (q->watched) cv_.notify_all(); // nested EVFILT_READ
            else cv_.notify_queue(q->scan);
        }
        bool registered = false;
        WaitCleanup release_wait{[&] {
            // kevent_register_wait_return releases the lookup after copyout.
            if (!registered) return;
            --q->active_sync_waits;
            if (!q->workloop_in_use()) erase_workloop();
        }};
        if (wait) {
            // xnu-10002.81.5 kern_event.c kevent_internal, FILTER_REGISTER_WAIT:
            // last change, space for an error receipt, ordinary workloop syscall.
            // Retain the wait state across deletion/re-creation of the same name.
            if (!wait_lock || i + 1 != nchanges || count >= capacity) {
                error = 45;
                wait.reset();
            } else {
                HostLoan loan(c.thread.host_schedule);
                WaitCleanup cleanup{[&] {
                    wait->loan = nullptr;
                    wait->waiting = false;
                }};
                wait->loan = &loan;
                wait->waiting = true;
                ++q->active_sync_waits;
                registered = true;
                if (trace_change) {
                    WorkloopTraceRecord record{};
                    record.id = id; record.queue = trace_queue_token(q.get()); record.pid = c.proc.pid;
                    record.tid = c.thread.pthread_self(); record.index = uint32_t(i);
                    record.call_id = trace ? trace->call_id : 0;
                    record.ident = ev.ident; record.filter = ev.filter; record.flags = ev.flags;
                    record.fflags = ev.fflags; record.raw_flags = raw_flags; record.raw_fflags = raw_fflags;
                    record.qos = uint32_t(ev.qos); record.nchanges = nchanges; record.outputs = capacity;
                    record.kind = uint8_t(WorkloopTraceKind::wait_begin);
                    record.matching_notes = matching_workloop_notes(*q, &ev);
                    record.present = record.matching_notes != 0;
                    const auto mapped = workloops_.find(id);
                    record.map_present = mapped != workloops_.end() && mapped->second == q;
                    record.sync_waiting = 1; record.sync_woken = wait->woken;
                    record.owner = q->owner ? q->owner->pthread_self() : 0;
                    record.bound = q->bound_thread; record.params_live = q->params_live();
                    record_workloop(record);
                }
                // filt_wlwait: turnstile_prepare, and the owner or else the servicer inherits (kqworkloop_update_threads_qos).
                loan.pass(q->owner ? q->owner->host_schedule : q->bound_schedule);
                // kern_event.c filt_wlwait: THREAD_ABORTSAFE.
                cv_.wait(*wait_lock, [&] { return wait->woken || c.proc.exiting || c.thread.safe_abort_pending(); });
                wait->waiting = false;
                if (!wait->woken) error = 4; // filt_wlwait_continue: EINTR
                if (trace_change) {
                    WorkloopTraceRecord record{};
                    record.id = id; record.queue = trace_queue_token(q.get()); record.pid = c.proc.pid;
                    record.tid = c.thread.pthread_self(); record.index = uint32_t(i);
                    record.call_id = trace ? trace->call_id : 0;
                    record.ident = ev.ident; record.filter = ev.filter; record.flags = ev.flags;
                    record.fflags = ev.fflags; record.raw_flags = raw_flags; record.raw_fflags = raw_fflags;
                    record.qos = uint32_t(ev.qos); record.result = error; record.nchanges = nchanges; record.outputs = capacity;
                    record.kind = uint8_t(WorkloopTraceKind::wait_end);
                    record.matching_notes = matching_workloop_notes(*q, &ev);
                    record.present = record.matching_notes != 0;
                    const auto mapped = workloops_.find(id);
                    record.map_present = mapped != workloops_.end() && mapped->second == q;
                    record.sync_waiting = 0; record.sync_woken = wait->woken;
                    record.owner = q->owner ? q->owner->pthread_self() : 0;
                    record.bound = q->bound_thread; record.params_live = q->params_live();
                    record_workloop(record);
                }
            }
        }
        if (count < capacity && (error || (ev.flags & receipt))) {
            ev.flags |= ev_error;
            ev.data = error;
            if (write_event(c.proc.mem, outputs + uint64_t(count)*stride, ev, abi)) {
                ++count;
                error = 0; // reported in the receipt
            } else error = 14;
        }
        if (error) return error;
    }
    return 0;
}

bool Kernel::kevent(Cpu& c, bool dynamic, EventABI abi) {
    WorkloopCallTrace call_trace(c, dynamic, abi);
    const bool legacy = abi != EventABI::Qos;
    // xnu-10002.81.5 bsd/kern/kern_event.c kevent_qos, kevent_id,
    // kevent_get_kqfile/kqwq, kqworkloop_get_or_create and kevent_internal.
    auto reply = [&](int error, int count = 0) {
        call_trace.exit.result = error;
        call_trace.exit.outputs = count;
        c.set_x(0, error ? error : count);
        c.set_pstate(error ? c.pstate() | (1u << 29) : c.pstate() & ~(1u << 29));
        return true;
    };
    constexpr uint32_t workq = 0x20, workloop = 0x400, must_exist = 0x20000, must_create = 0x40000;
    // kern_event.c kevent64 -> kevent_legacy_internal: flags in x5, timeout in x6.
    const uint32_t flags = abi == EventABI::Legacy ? 0 : uint32_t(c.x(legacy ? 5 : 7)) &
                           (1 | 2 | 8 | workq | workloop | must_exist | must_create);
    const int outputs = int32_t(c.x(4));
    const bool scan = outputs > 0 && !(flags & 2);
    if (dynamic ? (flags & (workq | workloop)) != workloop :
                  (flags & (workloop | must_exist | must_create)) != 0) return reply(22);
    std::optional<std::chrono::steady_clock::time_point> deadline;
    const uint64_t timeout = legacy ? c.x(abi == EventABI::Wide ? 6 : 5) : 0;
    if (timeout && !(flags & 1)) {
        // kevent_legacy_get_deadline -> kern_time.c::timespec_is_valid.
        // The upper nanosecond bound is inclusive in this XNU release.
        const auto ts = c.proc.mem.load<std::array<int64_t,2>>(timeout);
        if (!ts) return reply(14);
        const auto [sec,nsec] = *ts;
        if (sec < 0 || sec > INT32_MAX || nsec < 0 || nsec > 1000000000) return reply(22);
        deadline = std::chrono::steady_clock::now() + std::chrono::seconds(sec) + std::chrono::nanoseconds(nsec);
    }
    EventData data{legacy ? 0 : c.x(5), 0, bool(flags & 8)};
    if (!legacy && c.x(5) && c.x(6)) {
        auto size = c.proc.mem.load<uint64_t>(c.x(6));
        if (!size) return reply(14);
        data.remaining = *size;
    }
    const auto original_size = data.remaining;
    const auto id = c.x(0);
    std::shared_ptr<Kqueue> q;
    if (!dynamic && !(flags & workq)) {
        q = c.proc.files.get_kqueue(int32_t(id));
        if (!q) return reply(9);
    }
    std::unique_lock lock(mutex_, std::defer_lock);
    acquire_ipc(lock);
    if (q) {
        if (!q->first_abi) q->first_abi = abi;
        if ((*q->first_abi == EventABI::Legacy) != (abi == EventABI::Legacy)) return reply(22);
    }
    if (dynamic) {
        if (scan && (!c.thread.bound_workloop || c.thread.bound_workloop != id)) return reply(18);
        if (!id || id == UINT64_MAX) return reply(22);
        auto it = workloops_.find(id);
        if (it != workloops_.end() && (flags & must_create)) return reply(17);
        if (it == workloops_.end() && (flags & must_exist)) {
            if (call_trace.context.enabled) {
                WorkloopTraceRecord lookup{};
                lookup.id = id; lookup.pid = c.proc.pid; lookup.tid = c.thread.pthread_self();
                lookup.flags = flags; lookup.kind = uint8_t(WorkloopTraceKind::lookup);
                lookup.raw_flags = call_trace.context.raw_flags; lookup.call_id = call_trace.context.call_id;
                lookup.result = 2; lookup.present = 0;
                record_workloop(lookup);
                call_trace.context.dump = true;
            }
            return reply(2);
        }
        if (workloop_trace_enabled() && (flags & (must_exist | must_create))) {
            WorkloopTraceRecord lookup{};
            lookup.id = id; lookup.pid = c.proc.pid; lookup.tid = c.thread.pthread_self();
            lookup.flags = flags; lookup.kind = uint8_t(WorkloopTraceKind::lookup);
            lookup.raw_flags = call_trace.context.raw_flags; lookup.call_id = call_trace.context.call_id;
            lookup.result = 0; lookup.present = it != workloops_.end();
            if (it != workloops_.end()) lookup.queue = trace_queue_token(it->second.get());
            record_workloop(lookup);
        }
        q = it != workloops_.end() ? it->second : std::make_shared<Kqueue>();
    } else if (flags & workq) {
        if (scan && !c.thread.bound_bucket) return reply(22);
        if (!workq_events_) workq_events_ = std::make_shared<Kqueue>();
        q = workq_events_;
    }
    int count = 0;
    const int err = apply_changes(c, q, id, dynamic, flags & workq, c.x(1), int32_t(c.x(2)), c.x(3), outputs, count,
                                  dynamic && (flags & 2) ? &lock : nullptr, abi,
                                  call_trace.context.enabled ? &call_trace.context : nullptr);
    if (err < 0) return true; // unsupported operation already faulted
    if (q->watched && c.x(2)) notify_event_queues(c); // parents watching this kqueue
    if (err) return reply(err);
    if (!scan || count) return reply(0, count);
    auto ready = [&] {
        refresh_event_notes(*q);
        // kern_event.c kevent_scan: a file kqueue sleeps THREAD_ABORTSAFE.
        return q->draining || c.proc.exiting || c.thread.safe_abort_pending() || std::any_of(q->notes.begin(), q->notes.end(),
                                      [](const auto& n) { return n.active && !n.disabled; });
    };
    if (deadline) cv_.wait_scan_until(lock, q->scan, *deadline, ready);
    else if (!(flags & 1)) cv_.wait_scan(lock, q->scan, ready);
    else refresh_event_notes(*q);
    if (q->draining) return reply(9);
    if (c.proc.exiting) return reply(4);
    // Keep an invalid destination from consuming the event. A scan visits
    // at most the current number of notes even for a large user buffer.
    const int capacity = int(std::min<size_t>(outputs, q->notes.size()));
    const size_t available = std::count_if(q->notes.begin(), q->notes.end(),
                              [](const auto& n) { return n.active && !n.disabled; });
    if (!available && !(flags & 1) && c.thread.safe_abort_pending()) return reply(4);
    const size_t stride = event_size(abi);
    const size_t bytes = std::min<size_t>(available, capacity) * stride;
    if (bytes && !c.proc.mem.check(c.x(3), bytes, kProtWrite)) return reply(14);
    std::vector<Kevent> events(std::min<size_t>(available, capacity));
    count = collect_events(*q, events.data(), int(events.size()), data, (flags & workq) ? c.thread.bound_bucket : 0);
    if (legacy) {
        for (int i = 0; i < count; ++i)
            if (!write_event(c.proc.mem, c.x(3) + size_t(i)*stride, events[i], abi)) return reply(14);
    } else if (count && !c.proc.mem.write(c.x(3), events.data(), size_t(count) * sizeof(Kevent))) return reply(14);
    if (data.remaining != original_size && !c.proc.mem.store<uint64_t>(c.x(6), data.remaining)) return reply(14);
    return reply(0, count);
}
std::optional<Kernel::TaskExecutable> Kernel::live_task_executable(uint32_t pid) {
    std::lock_guard lock(mutex_);
    const auto live = domain_->live_tasks.find(pid);
    if (live == domain_->live_tasks.end() || live->second->exiting) return std::nullopt;
    return TaskExecutable{live->second->unique_id, live->second->executable_uuid};
}
}
