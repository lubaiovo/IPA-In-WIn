#include "guest_process.h"
#include "ulock_trace.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <memory>

namespace ipa {
namespace {
enum class UlockTraceKind : uint8_t { enter, queued, cv_return, exit };
enum class UlockTraceReason : uint8_t {
    unfinished, presyscall_cancel, invalid_flags, invalid_opcode, unaligned,
    invalid_key, invalid_wake_flags, invalid_target, no_queue, opcode_mismatch,
    not_owner, no_target_waiter, wake_none, wake_selected, wake_all, unreadable, value_changed, owner_dead,
    woken, timeout, interrupted, count
};
constexpr const char* ulock_reason_names[] = {
    "unfinished", "presyscall_cancel", "invalid_flags", "invalid_opcode", "unaligned",
    "invalid_key", "invalid_wake_flags", "invalid_target", "no_queue", "opcode_mismatch",
    "not_owner", "no_target_waiter", "wake_none", "wake_selected", "wake_all", "unreadable", "value_changed", "owner_dead",
    "woken", "timeout", "interrupted"
};
static_assert(std::size(ulock_reason_names) == size_t(UlockTraceReason::count));
constexpr size_t kUlockTraceCapacity = 2048, kUlockTraceWindow = 256, kUlockTraceAggregates = 1024;
using UlockClock = std::chrono::steady_clock;
struct UlockTraceRecord {
    uint64_t sequence = 0, call = 0, pthread = 0, pc = 0, lr = 0, address = 0, key = 0;
    uint64_t value = 0, current = 0, owner = 0, owner_before = 0, resolved_owner = 0, selected = 0;
    uint64_t timeout_raw = 0, value2 = 0, result = 0, wall_ns = 0, mutex_ns = 0, cv_ns = 0;
    uint32_t pid = 0, pid_version = 0, syscall = 0, operation = 0, owner_name = 0, waiters = 0, selected_count = 0;
    int32_t error = 0;
    UlockTraceKind kind = UlockTraceKind::enter;
    UlockTraceReason reason = UlockTraceReason::unfinished;
    bool current_valid = false, key_valid = false, queue_present = false, result_valid = false, carry = false;
};
struct UlockTraceAggregate {
    uint64_t address = 0, calls = 0, reasons[size_t(UlockTraceReason::count)]{};
    uint64_t wall_sum = 0, wall_max = 0, mutex_sum = 0, mutex_max = 0, cv_sum = 0, cv_max = 0;
    uint32_t pid = 0, pid_version = 0;
};
struct UlockTraceRing {
    std::mutex mutex;
    std::array<UlockTraceRecord, kUlockTraceCapacity> records{};
    std::array<UlockTraceAggregate, kUlockTraceAggregates> aggregates{};
    uint64_t next = 0, next_call = 0, completed_calls = 0, aggregate_overflow_calls = 0;
    size_t aggregate_count = 0;
};
bool ulock_trace_enabled() {
    static const bool enabled = [] {
        const char* value = std::getenv("IPA_TRACE_ULOCK");
        return value && value[0] == '1' && value[1] == '\0';
    }();
    return enabled;
}
UlockTraceRing& ulock_trace_ring() {
    static UlockTraceRing ring;
    return ring;
}
uint64_t ulock_elapsed(UlockClock::time_point begin, UlockClock::time_point end) {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(end - begin).count());
}
// Only this short mutex protects diagnostics. Never acquire a Kernel lock or
// touch guest memory here. Callers may hold Kernel::mutex_ while copying state.
void record_ulock(UlockTraceRecord& record) {
    auto& ring = ulock_trace_ring();
    std::lock_guard lock(ring.mutex);
    if (record.kind == UlockTraceKind::enter) record.call = ++ring.next_call;
    record.sequence = ring.next;
    ring.records[ring.next++ % kUlockTraceCapacity] = record;
    if (record.kind != UlockTraceKind::exit) return;
    ++ring.completed_calls;
    auto end = ring.aggregates.begin() + ring.aggregate_count;
    auto item = std::find_if(ring.aggregates.begin(), end, [&](const auto& a) {
        return a.pid == record.pid && a.pid_version == record.pid_version && a.address == record.address;
    });
    if (item == end) {
        if (ring.aggregate_count == kUlockTraceAggregates) {
            ++ring.aggregate_overflow_calls;
            return;
        }
        item = ring.aggregates.begin() + ring.aggregate_count++;
        item->pid = record.pid; item->pid_version = record.pid_version; item->address = record.address;
    }
    ++item->calls;
    ++item->reasons[size_t(record.reason)];
    item->wall_sum += record.wall_ns; item->wall_max = std::max(item->wall_max, record.wall_ns);
    item->mutex_sum += record.mutex_ns; item->mutex_max = std::max(item->mutex_max, record.mutex_ns);
    item->cv_sum += record.cv_ns; item->cv_max = std::max(item->cv_max, record.cv_ns);
}
// Construct before the Kernel lock. Destruction records the exit after that
// lock is released, including all early returns. No guest reads are added.
struct UlockCallTrace {
    bool enabled = ulock_trace_enabled();
    UlockTraceRecord record;
    UlockClock::time_point begin{}, mutex_begin{}, cv_begin{};
    UlockCallTrace(Cpu& c, int64_t syscall) {
        if (!enabled) return;
        begin = UlockClock::now();
        record.pid = c.proc.pid; record.pid_version = c.proc.pid_version;
        record.pthread = c.thread.pthread_self(); record.pc = c.pc() - 4; record.lr = c.x(30);
        record.syscall = uint32_t(syscall); record.operation = uint32_t(c.x(0));
        record.address = c.x(1); record.value = c.x(2); record.timeout_raw = c.x(3);
        if (syscall == 544) record.value2 = c.x(4);
        record_ulock(record);
    }
    ~UlockCallTrace() {
        if (!enabled) return;
        record.kind = UlockTraceKind::exit;
        record.wall_ns = ulock_elapsed(begin, UlockClock::now());
        record_ulock(record);
    }
    void mutex_start() { if (enabled) mutex_begin = UlockClock::now(); }
    void mutex_acquired() { if (enabled) record.mutex_ns = ulock_elapsed(mutex_begin, UlockClock::now()); }
    void queue(bool present, uint64_t owner, size_t count) {
        if (!enabled) return;
        record.queue_present = present; record.owner = owner; record.waiters = uint32_t(count);
    }
    void event(UlockTraceKind kind) {
        if (!enabled) return;
        record.kind = kind; record.wall_ns = ulock_elapsed(begin, UlockClock::now());
        record_ulock(record);
    }
    void wait_start() {
        if (!enabled) return;
        event(UlockTraceKind::queued);
        cv_begin = UlockClock::now();
    }
    void wait_end() { if (enabled) record.cv_ns = ulock_elapsed(cv_begin, UlockClock::now()); }
    void result(UlockTraceReason reason, int error, uint64_t value, bool carry) {
        if (!enabled) return;
        record.reason = reason; record.error = error; record.result = value; record.carry = carry;
        record.result_valid = true;
    }
};
}

void dump_ulock_trace() {
    if (!ulock_trace_enabled()) return; // Do not instantiate/access the ring when disabled.
    struct Snapshot {
        std::array<UlockTraceRecord, kUlockTraceWindow> records{};
        std::array<UlockTraceAggregate, kUlockTraceAggregates> aggregates{};
        uint64_t written = 0, calls = 0, completed = 0, overflow = 0;
        size_t count = 0, aggregate_count = 0;
    };
    // The aggregate table grows independently of the bounded event window.
    // Keep the snapshot off the caller's stack, and allocate before taking the ring lock.
    auto storage = std::make_unique<Snapshot>();
    auto& snapshot = *storage;
    {
        auto& ring = ulock_trace_ring();
        std::lock_guard lock(ring.mutex);
        snapshot.written = ring.next; snapshot.calls = ring.next_call;
        snapshot.completed = ring.completed_calls;
        snapshot.count = size_t(std::min<uint64_t>(ring.next, kUlockTraceWindow));
        snapshot.aggregate_count = ring.aggregate_count; snapshot.aggregates = ring.aggregates;
        snapshot.overflow = ring.aggregate_overflow_calls;
        const uint64_t first = ring.next - snapshot.count;
        for (size_t i = 0; i < snapshot.count; ++i)
            snapshot.records[i] = ring.records[(first + i) % kUlockTraceCapacity];
    }
    // Snapshot contains values only. Printing never holds the ring or Kernel lock.
    const uint64_t retained = std::min<uint64_t>(snapshot.written, kUlockTraceCapacity);
    std::fprintf(stderr, "[ulock-trace] started_calls=%llu completed_calls=%llu written=%llu capacity=%zu retained=%llu overwritten=%llu "
        "window=%zu omitted_retained=%llu aggregate_capacity=%zu aggregate_count=%zu aggregate_overflow_calls=%llu\n",
        (unsigned long long)snapshot.calls, (unsigned long long)snapshot.completed,
        (unsigned long long)snapshot.written, kUlockTraceCapacity,
        (unsigned long long)retained, (unsigned long long)(snapshot.written - retained), snapshot.count,
        (unsigned long long)(retained - snapshot.count), kUlockTraceAggregates, snapshot.aggregate_count,
        (unsigned long long)snapshot.overflow);
    constexpr const char* kinds[] = {"enter", "queued", "cv-return", "exit"};
    for (size_t i = 0; i < snapshot.count; ++i) {
        const auto& r = snapshot.records[i];
        std::fprintf(stderr, "[ulock-trace] seq=%llu call=%llu kind=%s pid=%u version=%u pthread=%#llx "
            "sys=%u op=%#x pc=%#llx lr=%#llx addr=%#llx key_valid=%u key=%#llx value=%#llx "
            "current_valid=%u current=%#llx queue=%u owner_name=%#x resolved_owner=%#llx owner_before=%#llx owner=%#llx "
            "selected=%#llx selected_count=%u waiters=%u timeout_raw=%llu value2=%#llx reason=%s errno=%d result_valid=%u result=%#llx carry=%u "
            "wall_ns=%llu mutex_ns=%llu cv_ns=%llu\n",
            (unsigned long long)r.sequence, (unsigned long long)r.call, kinds[size_t(r.kind)], r.pid, r.pid_version,
            (unsigned long long)r.pthread, r.syscall, r.operation, (unsigned long long)r.pc, (unsigned long long)r.lr,
            (unsigned long long)r.address, unsigned(r.key_valid), (unsigned long long)r.key, (unsigned long long)r.value,
            unsigned(r.current_valid), (unsigned long long)r.current, unsigned(r.queue_present), r.owner_name,
            (unsigned long long)r.resolved_owner, (unsigned long long)r.owner_before, (unsigned long long)r.owner,
            (unsigned long long)r.selected, r.selected_count, r.waiters,
            (unsigned long long)r.timeout_raw, (unsigned long long)r.value2, ulock_reason_names[size_t(r.reason)],
            r.error, unsigned(r.result_valid), (unsigned long long)r.result, unsigned(r.carry), (unsigned long long)r.wall_ns,
            (unsigned long long)r.mutex_ns, (unsigned long long)r.cv_ns);
    }
    for (size_t i = 0; i < snapshot.aggregate_count; ++i) {
        const auto& a = snapshot.aggregates[i];
        std::fprintf(stderr, "[ulock-total] pid=%u version=%u addr=%#llx calls=%llu wall_sum_ns=%llu wall_max_ns=%llu "
            "mutex_sum_ns=%llu mutex_max_ns=%llu cv_sum_ns=%llu cv_max_ns=%llu",
            a.pid, a.pid_version, (unsigned long long)a.address, (unsigned long long)a.calls,
            (unsigned long long)a.wall_sum, (unsigned long long)a.wall_max, (unsigned long long)a.mutex_sum,
            (unsigned long long)a.mutex_max, (unsigned long long)a.cv_sum, (unsigned long long)a.cv_max);
        for (size_t reason = 0; reason < size_t(UlockTraceReason::count); ++reason)
            if (a.reasons[reason]) std::fprintf(stderr, " %s=%llu", ulock_reason_names[reason], (unsigned long long)a.reasons[reason]);
        std::fputc('\n', stderr);
    }
}

// xnu-10002.81.5 bsd/pthread/pthread_shims.c psynch_mutexwait/drop forward
// to libpthread-519 kern/kern_synch.c _psynch_mutexwait/_psynch_mutexdrop_internal.
// Sequence arithmetic and the K/E bits are defined in kern/synch_internal.h.
void Kernel::drop_mutex_locked(uint64_t address, uint32_t next, bool firstfit) {
    auto& q = mutex_queues_[address];
    auto it = std::find_if(q.waiters.begin(), q.waiters.end(),
                           [&](auto* w) { return firstfit || w->sequence == next; });
    if (it == q.waiters.end()) {
        if (firstfit || !q.preposts) {
            ++q.preposts;
            q.expected = next;
        }
        return;
    }
    auto high = q.waiters.front()->sequence;
    for (auto* w : q.waiters)
        if (int32_t(w->sequence - high) > 0) high = w->sequence;
    (*it)->result = high | 3;
    q.waiters.erase(it);
    cv_.notify_all();
    if (!q.preposts && q.waiters.empty()) mutex_queues_.erase(address);
}

bool Kernel::sync_key(Cpu& c, uint64_t addr, uint64_t& key) {
    // libpthread-519 kern/kern_synch.c ksyn_wqfind / ksyn_findobj and
    // xnu-10002.81.5 sys_ulock.c uaddr_findobj: a process-shared queue is
    // found by the VM object and offset behind the address. Private memory
    // is its own object, so its address is the key. Others get a stable id
    // above the guest address space.
    const auto identity = c.proc.mem.object_identity(addr);
    if (!identity) return false;
    if (identity->first == &c.proc.mem) { key = addr; return true; }
    key = shared_sync_keys_.try_emplace(*identity, (uint64_t{1} << 63) | shared_sync_keys_.size()).first->second;
    return true;
}

bool Kernel::psynch_mutex(Cpu& c, bool drop) {
    const auto sequence = uint32_t(c.x(1)) & 0xffffff00u;
    const auto next = uint32_t(c.x(2)) + 0x100u;
    const auto flags = uint32_t(c.x(4));
    const bool firstfit = (flags & 0x1c0) == 0x80;
    auto reply = [&](uint32_t value, bool error = false) {
        c.set_x(0, value);
        c.set_pstate(error ? c.pstate() | (1u << 29) : c.pstate() & ~(1u << 29));
        return true;
    };
    std::unique_lock lock(mutex_);
    // synch_internal.h PTHREAD_PROCESS_SHARED within PTHREAD_PSHARED_FLAGS_MASK.
    uint64_t address = c.x(0);
    if ((flags & 0x30) == 0x10 && !sync_key(c, c.x(0), address)) return reply(22, true);
    if (drop) {
        drop_mutex_locked(address, next, firstfit);
        return reply(0);
    }
    auto& q = mutex_queues_[address];
    auto high = q.waiters.empty() ? sequence : q.waiters.front()->sequence;
    for (auto* w : q.waiters) {
        // is_seqhigher considers wraparound on the 24-bit sequence counter.
        if (int32_t(w->sequence - high) > 0) high = w->sequence;
    }
    if (q.preposts && (firstfit || sequence == q.expected)) {
        --q.preposts;
        if (!q.preposts && q.waiters.empty()) mutex_queues_.erase(address);
        return reply(high | 3);
    }
    if (!firstfit && std::any_of(q.waiters.begin(), q.waiters.end(),
                                 [&](auto* w) { return w->sequence == sequence; })) return reply(16, true);
    MutexWaiter waiter{sequence};
    q.waiters.push_back(&waiter);
    cv_.wait(lock, [&] { return waiter.result || c.proc.exiting.load(); });
    if (waiter.result) return reply(waiter.result);
    std::erase(q.waiters, &waiter);
    if (!q.preposts && q.waiters.empty()) mutex_queues_.erase(address);
    return reply(4, true);
}

// xnu-10002.81.5 bsd/kern/sys_ulock.c sys_ulock_wait[2], ulock_wait_cleanup,
// ulock_resolve_owner and ulock_wake. Opcode/flag values: bsd/sys/ulock.h.
bool Kernel::ulock(Cpu& c, int64_t syscall) {
    UlockCallTrace trace(c, syscall);
    const uint32_t operation = uint32_t(c.x(0)), op = operation & 255, flags = operation & ~255u;
    const uint64_t addr = c.x(1), value = c.x(2);
    const bool wake = syscall == 516;
    // sys_ulock_wait2 calls __pthread_testcancel(1) before flag validation
    // and before ULF_NO_ERRNO conversion; the raw presyscall error has carry.
    const bool cancel_point = !wake && (flags & 0x20000); // bsd/sys/ulock.h ULF_WAIT_CANCEL_POINT
    if (cancel_point && c.thread.cancellation_requested()) {
        c.set_x(0, 4);
        c.set_pstate(c.pstate() | (1u << 29));
        trace.result(UlockTraceReason::presyscall_cancel, 4, 4, true);
        return true;
    }
    constexpr uint32_t no_errno = 0x01000000, wake_all = 0x100, wake_thread = 0x200, non_owner = 0x400;
    auto reply = [&](int error, UlockTraceReason reason, uint32_t remaining = 0) {
        // xnu bsd/dev/arm/systemcalls.c: int and uint32 results are zero extended.
        const bool carry = error && !(flags & no_errno);
        c.set_x(0, !error ? remaining : carry ? uint32_t(error) : uint32_t(-error));
        c.set_pstate(carry ? c.pstate() | (1u << 29) : c.pstate() & ~(1u << 29));
        if (trace.enabled) trace.result(reason, error, c.x(0), carry);
        return true;
    };
    if (!addr || (flags & ~(no_errno | (wake ? 0x700u : 0x70000u)))) return reply(22, UlockTraceReason::invalid_flags);
    // UL_COMPARE_AND_WAIT_SHARED / UL_COMPARE_AND_WAIT64_SHARED key the
    // queue by VM object and offset (uaddr_findobj; failure is EINVAL).
    const bool shared = op == 3 || op == 6;
    if (op != 1 && op != 2 && op != 5 && !shared) return reply(22, UlockTraceReason::invalid_opcode);
    const bool unfair = op == 2;
    const size_t width = op == 5 || op == 6 ? 8 : 4;
    if (!wake && (addr & (width - 1))) return reply(22, UlockTraceReason::unaligned);
    trace.mutex_start();
    std::unique_lock lock(mutex_);
    trace.mutex_acquired();
    uint64_t key = addr;
    if (shared && !sync_key(c, addr, key)) return reply(22, UlockTraceReason::invalid_key);
    if (trace.enabled) { trace.record.key = key; trace.record.key_valid = true; }
    auto& queues = user_locks_;
    auto found = queues.find(key);
    if (trace.enabled && found != queues.end()) {
        trace.record.owner_before = found->second.owner;
        trace.queue(true, found->second.owner, found->second.waiters.size());
    }
    const uint64_t self = c.thread.pthread_self();
    auto resolve = [&](uint32_t name) -> uint64_t {
        auto* right = entry(name);
        if (!right || !right->send_refs || !right->port || !right->port->active ||
            right->port->kind != PortKind::Thread || right->port->object == self) return 0;
        return right->port->object;
    };
    if (wake) {
        if (((flags & wake_thread) && (unfair || (flags & wake_all))) ||
            ((flags & non_owner) && !unfair)) return reply(22, UlockTraceReason::invalid_wake_flags);
        const auto target = (flags & wake_thread) ? resolve(uint32_t(value)) : 0;
        if (trace.enabled) trace.record.resolved_owner = target;
        if ((flags & wake_thread) && !target) return reply(3, UlockTraceReason::invalid_target); // ESRCH
        if (found == queues.end()) return reply(2, UlockTraceReason::no_queue); // ENOENT
        auto& queue = found->second;
        if (queue.opcode != op) return reply(33, UlockTraceReason::opcode_mismatch); // EDOM
        if (unfair && !(flags & non_owner) && queue.owner != self) return reply(0, UlockTraceReason::not_owner);
        LockWaiter* selected = nullptr;
        for (auto* w : queue.waiters) {
            if (w->ready || (target && target != w->thread.pthread_self())) continue;
            if (flags & wake_all) {
                w->ready = true;
                if (trace.enabled) ++trace.record.selected_count;
            }
            else if (!selected || w->thread.effective_priority() > selected->thread.effective_priority()) selected = w;
        }
        if (target && !selected) return reply(37, UlockTraceReason::no_target_waiter); // EALREADY
        if (selected) selected->ready = true;
        if (unfair) queue.owner = selected ? selected->thread.pthread_self() : 0;
        if (trace.enabled) {
            trace.record.selected = selected ? selected->thread.pthread_self() : 0;
            if (selected) trace.record.selected_count = 1;
            trace.queue(true, queue.owner, queue.waiters.size());
        }
        cv_.notify_all();
        return reply(0, (flags & wake_all) ? UlockTraceReason::wake_all :
                     selected ? UlockTraceReason::wake_selected : UlockTraceReason::wake_none);
    }
    if (found != queues.end() && found->second.opcode != op) return reply(33, UlockTraceReason::opcode_mismatch);
    const auto current = c.proc.mem.read_atomic(addr, width);
    if (trace.enabled && current) { trace.record.current = *current; trace.record.current_valid = true; }
    if (!current) return reply(14, UlockTraceReason::unreadable);
    if (*current != value) return reply(0, UlockTraceReason::value_changed, found == queues.end() ? 0 : uint32_t(found->second.waiters.size()));
    const uint32_t owner_name = uint32_t(value) | 3;
    const auto owner = unfair ? resolve(owner_name) : 0;
    if (trace.enabled) { trace.record.owner_name = owner_name; trace.record.resolved_owner = owner; }
    if (unfair && !owner && owner_name != UINT32_MAX) return reply(105, UlockTraceReason::owner_dead); // EOWNERDEAD

    auto& queue = queues[key];
    queue.opcode = op;
    queue.owner = owner;
    LockWaiter waiter{c.thread, false};
    queue.waiters.push_back(&waiter);
    auto interrupted = [&] { return cancel_point && c.thread.cancellation_requested(); };
    auto ready = [&] { return waiter.ready || c.proc.exiting.load() || interrupted(); };
    uint64_t ns = syscall == 515 ? uint64_t(uint32_t(c.x(3))) * 1000 : c.x(3);
    int error = 0;
    if (trace.enabled) trace.queue(true, queue.owner, queue.waiters.size());
    trace.wait_start();
    if (ns) {
        using namespace std::chrono;
        const auto now = steady_clock::now();
        const auto limit = duration_cast<nanoseconds>(steady_clock::time_point::max() - now).count();
        if (!cv_.wait_until(lock, now + nanoseconds(std::min<uint64_t>(ns, limit)), ready)) error = 60;
    } else {
        cv_.wait(lock, ready);
    }
    trace.wait_end();
    if (c.proc.exiting || (!waiter.ready && interrupted())) error = 4; // EINTR
    if (trace.enabled) {
        trace.queue(true, queue.owner, queue.waiters.size());
        trace.record.reason = error == 4 ? UlockTraceReason::interrupted : error == 60 ? UlockTraceReason::timeout : UlockTraceReason::woken;
        trace.record.error = error;
        trace.event(UlockTraceKind::cv_return);
    }
    std::erase(queue.waiters, &waiter);
    const auto remaining = uint32_t(queue.waiters.size());
    if (trace.enabled) trace.queue(remaining != 0, remaining ? queue.owner : 0, remaining);
    if (!remaining) queues.erase(key);
    return reply(error, error == 4 ? UlockTraceReason::interrupted : error == 60 ? UlockTraceReason::timeout : UlockTraceReason::woken, remaining);
}
}
