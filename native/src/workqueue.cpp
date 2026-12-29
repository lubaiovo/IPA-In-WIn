#include "guest_process.h"
#include "host_schedule.h"
#include "host_wait.h"
#include "layout.h"
#include <algorithm>
#include <bit>
#include <numeric>

namespace ipa {
namespace {
// libpthread-519 kern/kern_support.c workq_kevent, WQ_KEVENT_LIST_LEN.
constexpr int stack_event_slots = 16;
// pthread_workqueue.c WQ_STALLED_WINDOW_USECS, in 24 MHz counter ticks.
constexpr uint64_t stalled_window_ticks = 200 * 24;
// workqueue_internal.h WQ_REDUCE_POOL_WINDOW_USECS.
constexpr uint64_t reduce_pool_ticks = 5'000'000 * 24;
const bool reports_host_waits = [] {
    host_wait_changed = [](bool waiting) {
        auto* t = GuestThread::current;
        if (!t || !t->workqueue_thread) return;
        const uint64_t now = waiting ? Cpu::counter_ticks() : 0;
        t->host_blocked_at.store(now);
        if (waiting) t->proc.kernel.workqueue_worker_entered(now);
    };
    return true;
}();
// hw.ncpu of the virtual device (bsd.cpp), the pool's ml_wait_max_cpus().
// It does not change after boot. Every dispatched request asks for it, and on
// Windows hardware_concurrency() is a system call each time.
unsigned workqueue_cpus() {
    static const unsigned cpus = std::clamp(std::thread::hardware_concurrency(), 1u, 8u);
    return cpus;
}
// workq_open: wq_max_constrained_threads.
unsigned max_constrained() { return std::max(64u, 5 * workqueue_cpus()); }
unsigned cooperative_bucket(unsigned tier) {
    // xnu-10002.81.5 pthread_workqueue.c::_wq_bucket folds maintenance
    // and background together. Default through interactive have distinct slots.
    return std::max(tier, 2u) - 2;
}
uint32_t qos_class(uint32_t priority) {
    // xnu-10002.81.5 bsd/pthread/priority_private.h _pthread_priority_thread_qos.
    const uint32_t classes = (priority >> 8) & 63;
    return classes && !(priority & 0x22000000) ? std::countr_zero(classes) + 1 : 0;
}
// xnu-10002.81.5 bsd/sys/signal.h workq_threadmask,
// pthread_workqueue.c workq_thread_return and kern_fork.c uthread_alloc.
constexpr uint32_t worker_sigmask() {
    uint32_t allowed = 0;
    for (unsigned sig : {4,5,7,8,9,10,11,12,13,17,27}) allowed |= 1u << (sig - 1);
    return ~allowed;
}
}

// xnu-10002.81.5 kern_event.c kqworkloop_update_threads_qos /
// kqueue_threadreq_{bind,unbind}: one outstanding thread request per loop.
// Coalesce changes while the callback owns it and redrive on return.
unsigned Kqueue::bucket_for(uint32_t priority) {
    // xnu-10002.81.5 kern_event.c knote_reset_priority: unspecified on
    // a workqueue selects the manager bucket (KQWQ_QOS_MANAGER).
    const unsigned qos = qos_class(priority);
    return qos ? qos : 7;
}

bool Kernel::redrive_workq() {
    if (!workq_events_) return true;
    for (unsigned bucket = 1; bucket < workq_events_->bound_buckets.size(); ++bucket)
        if (!redrive_workloop(process_, 0, *workq_events_, bucket)) return false;
    return true;
}

bool Kernel::cooperative_allowed(unsigned tier) const {
    // pthread_workqueue.c::workq_cooperative_allowance, default pool width is
    // ml_wait_max_cpus(). At saturation a vacant bucket still admits a worker.
    const auto bucket = cooperative_bucket(tier);
    const auto at_or_above = std::accumulate(cooperative_scheduled_.begin() + bucket,
                                             cooperative_scheduled_.end(), 0u);
    return !cooperative_scheduled_[bucket] || at_or_above < workqueue_cpus();
}

Kernel::Parallelism Kernel::workqueue_parallelism() const {
    // pthread_workqueue.c _wq_thactive_aggregate_downto_qos: threads that
    // are running count as active; a thread blocked for less than
    // WQ_STALLED_WINDOW_USECS (200 us) still counts as busy. The manager
    // bucket sits above every QoS.
    Parallelism p;
    const uint64_t now = Cpu::counter_ticks();
    for (const auto* t : workqueue_running_) {
        if (const uint64_t waiting = t->host_blocked_at.load()) { // host_wait.h
            const uint64_t until = waiting + stalled_window_ticks;
            if (until <= now) continue;
            if (!p.stalled_until || until < p.stalled_until) p.stalled_until = until;
        } else if (t->in_kernel.load()) {
            const uint64_t entered = t->kernel_entered_at.load(std::memory_order_relaxed);
            // sys_ulock.c ULF_WAIT_WORKQ_DATA_CONTENTION does not report a
            // block to the scheduler. Its worker still counts at this QoS.
            if (entered != UINT64_MAX) {
                const uint64_t until = entered + stalled_window_ticks;
                if (until <= now) continue; // blocked
                if (!p.stalled_until || until < p.stalled_until) p.stalled_until = until;
            }
        }
        const unsigned tier = t->bound_bucket == 7 ? 7 : std::min(qos_class(t->pthread_priority), 6u);
        ++p.at_or_above[tier];
    }
    for (int tier = 6; tier >= 0; --tier) p.at_or_above[tier] += p.at_or_above[tier + 1];
    return p;
}

unsigned Kernel::constrained_allowance(unsigned tier, const Parallelism& p) const {
    // pthread_workqueue.c workq_constrained_allowance:
    // wq_max_constrained_threads = max(64, N_CPU * WORKQUEUE_CONSTRAINED_FACTOR)
    // (workqueue_internal.h:62; workq_open only raises the 512 / 8 it starts
    // from), and the parallelism of the request's QoS and above stays below ncpu.
    // With 5 * ncpu alone an App with 40 blocked workers never got another one.
    const unsigned ncpu = workqueue_cpus();
    const unsigned cap = max_constrained();
    if (workqueue_constrained_ >= cap) return 0;
    const unsigned active = p.at_or_above[std::min(tier, 7u)];
    return active >= ncpu ? 0 : std::min(cap - workqueue_constrained_, ncpu - active);
}

std::deque<Kernel::WorkRequest>::iterator Kernel::next_workqueue_request() {
    // pthread_workqueue.c workq_select_threadreq_or_park_and_unlock.
    auto best = workqueue_requests_.end();
    std::optional<Parallelism> parallelism;
    bool held = false;
    for (auto it = workqueue_requests_.begin(); it != workqueue_requests_.end(); ++it) {
        if (it->cooperative) {
            if (!cooperative_allowed(qos_class(it->priority))) continue;
        } else if (!(it->priority & 0x80000000) && it->bucket != 7) {
            if (!parallelism) {
                // Before the workers are looked at: one that blocks after that
                // sees it and schedules the recheck (_wq_thactive_dec is one
                // atomic operation with the held QoS).
                workqueue_held_.store(true);
                parallelism = workqueue_parallelism();
            }
            if (!constrained_allowance(qos_class(it->priority), *parallelism)) { held = true; continue; }
        }
        if (best == workqueue_requests_.end() || qos_class(it->priority) > qos_class(best->priority)) best = it;
    }
    // A held request waits for a constrained thread to finish (cv_), for a
    // busy worker to leave the stalled window (timer) or to enter the kernel.
    workqueue_held_.store(held);
    if (held && parallelism->stalled_until) schedule_workqueue_recheck(parallelism->stalled_until);
    return best;
}

void Kernel::schedule_workqueue_recheck(uint64_t at) {
    const uint64_t pending = workqueue_recheck_at_.load(std::memory_order_relaxed);
    if (pending && pending <= at) return;
    if (!timer_service_.joinable()) {
        // Without the timer, held requests still run when a constrained
        // worker returns.
        try { timer_service_ = std::thread(&Kernel::service_timers, this); }
        catch (const std::system_error&) { return; }
    }
    workqueue_recheck_at_.store(at, std::memory_order_relaxed);
    timer_armed(at);
}

void Kernel::workqueue_worker_blocking(uint64_t entered) {
    const uint64_t at = entered + stalled_window_ticks;
    const uint64_t pending = workqueue_recheck_at_.load(std::memory_order_relaxed);
    if (pending && pending <= at) return; // that recheck reschedules for this worker
    std::lock_guard lock(mutex_);
    if (workqueue_held_.load(std::memory_order_relaxed) && !process_.exiting) schedule_workqueue_recheck(at);
}

void Kernel::recheck_workqueue() {
    workqueue_recheck_at_.store(0, std::memory_order_relaxed);
    if (process_.exiting || next_workqueue_request() == workqueue_requests_.end()) return;
    // workq_schedule_creator: without an idle worker, create one.
    if (workqueue_busy_ == workqueue_workers_ && workqueue_workers_ < Process::kMaxCpus - 1)
        add_workqueue_worker(process_);
    cv_.notify_any(&workqueue_requests_);
}

// A worker that nobody needed for five seconds ends, as on a device. libpthread
// runs the destructors of its thread values then. QuartzCore's transaction is
// one of them: the layers that the thread let go of leave the renderer with it.
uint64_t Kernel::idle_worker_window() const {
    // pthread_workqueue.c workq_kill_delay_for_idle_thread; workq_open:
    // wq_death_max_load = fls(num_cpus) + 1.
    const unsigned idle = workqueue_workers_ - workqueue_busy_, load = std::bit_width(workqueue_cpus()) + 1;
    if (idle <= load) return reduce_pool_ticks;
    const unsigned most = max_constrained(), over = idle - load;
    return (most > over ? reduce_pool_ticks * (most - over) : reduce_pool_ticks) / most;
}

bool Kernel::park_worker(IdleWorker& worker) {
    // workq_push_idle_thread. True: too many are idle, this one ends now.
    const uint64_t now = Cpu::counter_ticks();
    worker.since = now;
    auto* oldest = workqueue_idle_.empty() ? nullptr : workqueue_idle_.back();
    if (workqueue_workers_ - workqueue_busy_ > max_constrained() ||
        (!workqueue_dying_ && oldest && now - oldest->since > idle_worker_window())) {
        // It ends in the place of the oldest, which counts as just parked.
        if (oldest) {
            oldest->since = now;
            workqueue_idle_.pop_back();
            workqueue_idle_.push_front(oldest);
        }
        ++workqueue_dying_;
        return worker.dying = true;
    }
    workqueue_idle_.push_front(&worker);
    if (!oldest) schedule_idle_reap(now + idle_worker_window());
    return false;
}

void Kernel::schedule_idle_reap(uint64_t at) {
    if (workqueue_reap_at_) return; // WQ_DEATH_CALL_SCHEDULED
    if (!timer_service_.joinable()) {
        try { timer_service_ = std::thread(&Kernel::service_timers, this); }
        catch (const std::system_error&) { return; } // they stay parked
    }
    workqueue_reap_at_ = at;
    timer_armed(at);
}

void Kernel::reap_idle_workers(unsigned ended) {
    // workq_death_policy_evaluate: one at a time, and the last idle one stays.
    // `ended` counts workers that are gone or got a request just in time.
    if ((workqueue_dying_ -= ended) || process_.exiting) return;
    if (workqueue_workers_ - workqueue_busy_ <= 1 || workqueue_idle_.empty()) return;
    auto& oldest = *workqueue_idle_.back();
    const uint64_t window = idle_worker_window();
    if (Cpu::counter_ticks() - oldest.since <= window) return schedule_idle_reap(oldest.since + window);
    ++workqueue_dying_;
    oldest.dying = true;
    cv_.notify_waiter(oldest.ready);
}

std::string Kernel::workqueue_summary() {
    std::lock_guard lock(mutex_);
    const auto p = workqueue_parallelism();
    std::string text = "workers=" + std::to_string(workqueue_workers_) + " busy=" + std::to_string(workqueue_busy_) +
                       " active=" + std::to_string(p.at_or_above[0]) +
                       " constrained=" + std::to_string(workqueue_constrained_) +
                       (workqueue_held_.load() ? " held" : "") + " requests:";
    for (const auto& r : workqueue_requests_) {
        char item[80];
        std::snprintf(item, sizeof item, " [pri=%x loop=%llx bucket=%u%s]", r.priority,
                      (unsigned long long)r.workloop, r.bucket, r.cooperative ? " coop" : "");
        text += item;
    }
    return text;
}

// xnu-10002.81.5 osfmk/kern/thread_policy.c: calculate_requested_qos_override
// takes the highest resource tier. thread_policy_update_internal applies it
// only to a thread that has opted into QoS and clears the relative priority
// when the effective tier differs from the requested tier.
bool GuestThread::effective_darwin_bg() const {
    // xnu-10002.81.5 thread_policy.c thread_policy_update_internal_spinlocked:
    // DARWIN_BG requested at either level, or an effective QoS of background
    // or maintenance (tiers 2 and 1). No task here is DARWIN_BG.
    if (darwin_bg_internal || darwin_bg_external) return true;
    if (time_constraint) return false;
    const uint32_t requested = qos_class(pthread_priority);
    uint32_t tier = requested;
    if (requested) for (const auto& [_, record] : explicit_qos) tier = std::max(tier, record.tier);
    if (requested) for (const auto& [_, override_tier] : workloop_qos) tier = std::max(tier, override_tier);
    if (workqueue_thread) tier = std::max(tier, dispatch_qos_override);
    return tier == 1 || tier == 2;
}
uint32_t GuestThread::effective_priority() const {
    if (time_constraint) return 97; // xnu-10002.81.5 kern/sched.h BASEPRI_RTQUEUES
    const uint32_t requested = qos_class(pthread_priority);
    uint32_t tier = requested;
    if (requested) for (const auto& [_, record] : explicit_qos) tier = std::max(tier, record.tier);
    if (requested) for (const auto& [_, override_tier] : workloop_qos) tier = std::max(tier, override_tier);
    // pthread_workqueue.c workq_pri_override: a workqueue thread's dispatch
    // override raises its effective bucket.
    if (workqueue_thread) tier = std::max(tier, dispatch_qos_override);
    // thread_policy.c thread_policy_update_internal_spinlocked: DARWIN_BG
    // requested at either level implies background QoS or lower, with no
    // relative priority.
    const bool darwin_bg = darwin_bg_internal || darwin_bg_external;
    if (darwin_bg && (tier > 2 || !tier)) return 4; // base[2], THREAD_QOS_BACKGROUND
    // xnu-10002.81.5 kern/thread_policy.c::thread_recompute_priority and
    // thread_qos_scaled_relative_priority. iOS clamps ordinary user tasks
    // to [MAXPRI_THROTTLE, MAXPRI_USER] (kern/sched.h).
    if (!tier) return std::clamp(int64_t{31} + importance, int64_t{4}, int64_t{63});
    constexpr int base[] = {0, 4, 4, 20, 31, 37, 46};
    const int lower = tier <= 2 ? 0 : base[tier - 1];
    const int relative = tier > requested ? 0 : int(int8_t(pthread_priority & 255)) + 1;
    return std::max(4, base[tier] - ((base[tier] - lower) * std::max(0, -relative) >> 4));
}

int Kernel::change_explicit_qos(Cpu& c, bool start) {
    // xnu-10002.81.5 bsd/pthread/pthread_workqueue.c::bsdthread_ctl,
    // bsdthread_{add,remove}_explicit_override and osfmk/kern/thread_policy.c
    // proc_thread_qos_{add,remove}_override_internal. The default fine-grained
    // mode coalesces mutex overrides only; explicit overrides retain their keys.
    const uint32_t tier = qos_class(uint32_t(c.x(2)));
    if ((start && !tier) || (!start && c.x(3))) return 22;
    std::lock_guard lock(mutex_);
    auto* right = entry(uint32_t(c.x(1)));
    if (!right || !right->send_refs || !right->port || !right->port->active ||
        right->port->kind != PortKind::Thread) return 3;
    auto target = right->port->thread_object.lock();
    if (!target || target != c.proc.find_thread(right->port->object)) return 3;
    const uint64_t resource = start ? c.x(3) : c.x(2);
    std::lock_guard priorities(target->proc.waiter_priority_mutex);
    auto& records = target->explicit_qos;
    if (start) {
        auto& record = records[resource];
        ++record.references;
        record.tier = std::max(record.tier, tier);
    } else {
        // A wildcard decrements every matching explicit record once. An
        // exhausted record disappears; removing an absent record succeeds.
        for (auto it = records.begin(); it != records.end();) {
            if (resource != UINT64_MAX && it->first != resource) { ++it; continue; }
            if (--it->second.references == 0) it = records.erase(it); else ++it;
            if (resource != UINT64_MAX) break;
        }
    }
    target->refresh_host_schedule();
    return 0;
}

int Kernel::dispatch_qos_override(Cpu& c, bool reset) {
    // xnu-10002.81.5 bsd/pthread/pthread_workqueue.c
    // workq_thread_add_dispatch_override (BSDTHREAD_CTL_QOS_OVERRIDE_DISPATCH,
    // thread port, priority, ulock address) and
    // workq_thread_reset_dispatch_override (BSDTHREAD_CTL_QOS_OVERRIDE_RESET,
    // current thread). Only workqueue threads carry this override.
    std::lock_guard lock(mutex_);
    if (reset) {
        if (!c.thread.workqueue_thread) return 1; // EPERM
        c.thread.dispatch_qos_override = 0;
        c.thread.refresh_host_schedule();
        return 0;
    }
    const uint32_t tier = qos_class(uint32_t(c.x(2)));
    if (!tier) return 22; // EINVAL
    const uint32_t name = uint32_t(c.x(1));
    auto* right = entry(name);
    if (!right || !right->send_refs || !right->port || !right->port->active ||
        right->port->kind != PortKind::Thread) return 3; // ESRCH
    auto target = right->port->thread_object.lock();
    if (!target || target != c.proc.find_thread(right->port->object)) return 3;
    if (!target->workqueue_thread) return 1; // EPERM
    if (const uint64_t ulock = c.x(3)) {
        // sys/ulock.h ulock_owner_value_to_port_name: the low two bits are
        // flags. A drainer that no longer owns the lock is left unchanged;
        // a failed copyin applies the override.
        uint32_t value = 0;
        if (c.proc.mem.read(ulock, &value, sizeof value) && (value | 3u) != name) return 0;
    }
    std::lock_guard priorities(target->proc.waiter_priority_mutex);
    target->dispatch_qos_override = std::max(target->dispatch_qos_override, tier);
    target->refresh_host_schedule();
    return 0;
}

int Kernel::workloop_ctl(Cpu& c) {
    // xnu-10002.81.5 bsd/kern/kern_event.c kqueue_workloop_ctl(_internal),
    // bsd/pthread/workqueue_syscalls.h struct kqueue_workloop_params (packed,
    // 32 bytes). The version must equal sz; KQ_WORKLOOP_CREATE validates the
    // requested scheduling (pri 1..63, TIMESHARE/RR/FIFO = 1/2/4, cpu percent
    // 1..100 with refill 1..0xffffff) and creates a workloop that must not
    // exist; KQ_WORKLOOP_DESTROY drops the creation reference once. Other
    // commands fall through the switch and return 0. The scheduling
    // parameters are recorded; the host scheduler does not apply them.
    const uint64_t cmd = c.x(0), addr = c.x(2), sz = c.x(3);
    if (sz < 4) return 22;
    uint8_t raw[32]{};
    if (!c.proc.mem.read(addr, raw, std::min<uint64_t>(sz, sizeof raw))) return 14;
    int32_t version, flags, pri, pol, percent, refill;
    uint64_t id;
    std::memcpy(&version, raw, 4); std::memcpy(&flags, raw + 4, 4); std::memcpy(&id, raw + 8, 8);
    std::memcpy(&pri, raw + 16, 4); std::memcpy(&pol, raw + 20, 4);
    std::memcpy(&percent, raw + 24, 4); std::memcpy(&refill, raw + 28, 4);
    if (uint64_t(int64_t(version)) != sz) return 22;
    std::lock_guard lock(mutex_);
    if (cmd == 1) {
        if (!flags) return 22;
        if ((flags & 1) && (pri < 1 || pri > 63)) return 22;
        if ((flags & 2) && pol != 1 && pol != 2 && pol != 4) return 22;
        if ((flags & 4) && (percent <= 0 || percent > 100 || refill <= 0 || refill > 0x00ffffff)) return 22;
        if (workloops_.contains(id)) return 17; // KEVENT_FLAG_DYNAMIC_KQ_MUST_NOT_EXIST
        auto q = std::make_shared<Kqueue>();
        q->params = Kqueue::Params{flags, pri, pol, percent, refill};
        const auto* queue = q.get();
        workloops_[id] = std::move(q);
        trace_workloop_lifecycle(WorkloopTraceKind::create, c.proc.pid, id, queue,
                                 c.thread.pthread_self(), 0, 0);
        return 0;
    }
    if (cmd == 2) {
        auto it = workloops_.find(id);
        if (it == workloops_.end()) return 2; // MUST_EXIST: ENOENT
        auto& q = *it->second;
        if (!q.params_live()) return 22;
        q.params->released = true;
        trace_workloop_lifecycle(WorkloopTraceKind::destroy, c.proc.pid, id, &q,
                                 c.thread.pthread_self(), 0, 0);
        if (!q.workloop_in_use()) {
            trace_workloop_lifecycle(WorkloopTraceKind::map_erase, c.proc.pid, id, &q,
                                     c.thread.pthread_self(), 0, 0);
            workloops_.erase(it);
        }
        return 0;
    }
    return 0;
}

int Kernel::set_self_voucher(Cpu& c, uint32_t name) {
    // xnu-10002.81.5 kern/thread.c thread_set_voucher_name and
    // ipc/ipc_voucher.c convert_port_name_to_voucher. In bsdthread_set_self
    // any lookup failure maps to ENOENT, preserving the previous voucher.
    std::lock_guard lock(mutex_);
    if (!name) { c.thread.voucher.reset(); return 0; }
    auto e = entry(name);
    if (!e || !e->send_refs || !e->port || !e->port->active || e->port->kind != PortKind::Voucher)
        return 2; // ENOENT
    c.thread.voucher = e->port;
    return 0;
}

int Kernel::unbind_workqueue_event(Cpu& c) {
    // xnu-10002.81.5 pthread_workqueue.c::bsdthread_set_self and
    // kern_event.c::kqueue_threadreq_unbind. Only a non-manager kqworkq
    // servicer may unbind here; dynamic workloops use their return path.
    std::lock_guard lock(mutex_);
    auto& th = c.thread;
    if (!th.workqueue_thread || th.bound_bucket == 7) return 22;
    if (!th.bound_bucket && !th.bound_workloop) return 37;
    if (th.bound_workloop) return 22;
    const auto bucket = th.bound_bucket;
    if (!workq_events_ || workq_events_->bound_buckets[bucket] != th.bound_event_thread) {
        c.fault("workqueue event binding ownership mismatch", c.pc()-4, 0);
        return 22;
    }
    workq_events_->bound_buckets[bucket] = th.bound_bucket = 0;
    th.bound_event_thread = 0;
    refresh_event_notes(*workq_events_);
    if (!redrive_workq()) c.fault("workqueue event unbind could not redrive pending events", c.pc()-4, 0);
    return 0;
}

int Kernel::set_self_qos(Cpu& c, uint32_t priority) {
    // xnu-10002.81.5 bsd/pthread/pthread_workqueue.c bsdthread_set_self,
    // _pthread_priority_to_policy and bsd/pthread/priority_private.h.
    const auto tier = qos_class(priority);
    const int relative = int8_t(priority) + 1;
    const bool has_override = (priority & 0x00800000) && (priority & 0x003fc000);
    if (!tier || relative > 0 || relative < -15 || has_override) return 22;
    std::lock_guard lock(mutex_);
    auto& th = c.thread;
    if (!th.workqueue_thread && !qos_class(th.pthread_priority)) return 1; // EPERM, opted out
    if (th.workqueue_thread) {
        // bsdthread_set_self permits cooperative -> cooperative only.
        if (th.bound_bucket == 7 || bool(priority & 0x08000000) != th.workqueue_cooperative) return 22;
        const bool overcommit = (priority & 0x80000000) != 0;
        if (th.workqueue_cooperative) {
            --cooperative_scheduled_[cooperative_bucket(qos_class(th.pthread_priority))];
            ++cooperative_scheduled_[cooperative_bucket(tier)];
            // bsdthread_set_self force_run -> workq_schedule_creator: a request
            // that fits now gets a thread even when no worker is idle.
            if (workqueue_busy_ == workqueue_workers_ && workqueue_workers_ < Process::kMaxCpus - 1 &&
                next_workqueue_request() != workqueue_requests_.end()) add_workqueue_worker(c.proc);
            cv_.notify_any(&workqueue_requests_);
        } else if (overcommit != th.workqueue_overcommit) {
            if (overcommit) --workqueue_constrained_; else ++workqueue_constrained_;
            th.workqueue_overcommit = overcommit;
            if (overcommit && workqueue_busy_ == workqueue_workers_ &&
                workqueue_workers_ < Process::kMaxCpus - 1 && next_workqueue_request() != workqueue_requests_.end())
                add_workqueue_worker(c.proc);
            cv_.notify_any(&workqueue_requests_);
        }
    }
    // Canonical requested policy feeds the Mach and ulock waiter ordering.
    th.pthread_priority = (1u << (tier + 7)) | (priority & 0xff);
    th.refresh_host_schedule();
    return 0;
}

bool Kernel::redrive_workloop(Process& p, uint64_t id, Kqueue& q, unsigned bucket) {
    if (!bucket && q.owner) {
        // kern_event.c::kqworkloop_override / kqworkloop_update_threads_qos:
        // an owner receives the maximum request and pending knote tier.
        // An unbound owned loop does not provision another servicer.
        uint32_t tier = 0;
        for (const auto& note : q.notes) {
            const bool thread_request_note = note.event.filter == -17 && (note.event.fflags & 1);
            if (thread_request_note || (note.active && !note.disabled))
                tier = std::max(tier, qos_class(uint32_t(note.event.qos)));
        }
        {
            std::lock_guard priorities(q.owner->proc.waiter_priority_mutex);
            if (tier) q.owner->workloop_qos[id] = tier;
            else q.owner->workloop_qos.erase(id);
            q.owner->refresh_host_schedule();
        }
        std::erase_if(workqueue_requests_, [id](const WorkRequest& r) { return r.workloop == id && !r.bucket; });
        return true;
    }
    if (bucket ? q.bound_buckets[bucket] : q.bound_thread) return true;
    uint32_t priority = 0;
    for (const auto& note : q.notes) {
        if (!note.active || note.disabled || (bucket && Kqueue::bucket_for(note.event.qos) != bucket)) continue;
        // kern_event.c kqworkq_alloc: non-manager bucket requests overcommit.
        uint32_t pri = uint32_t(note.event.qos);
        if (bucket == 7) pri = event_manager_priority_;
        else if (bucket) pri |= 0x80000000;
        priority = std::max(priority, pri);
    }
    auto it = std::find_if(workqueue_requests_.begin(), workqueue_requests_.end(),
                           [&](const WorkRequest& r) { return r.workloop == id && r.bucket == bucket; });
    if (!priority) {
        if (it != workqueue_requests_.end()) workqueue_requests_.erase(it);
        return true;
    }
    if (!workqueue_open) return false;
    if (it != workqueue_requests_.end()) it->priority = priority;
    else {
        // xnu-10002.81.5 kern_event.c kqueue_threadreq_initiate and
        // pthread_workqueue.c workq_kern_threadreq_initiate: while the
        // process is shutting down, forget that a thread was requested. The
        // registration itself succeeds. attach_pthread decides against a
        // concurrent exit, so a refused worker is checked again after it.
        if (p.exiting) return true;
        if (workqueue_workers_ < workqueue_busy_ + workqueue_requests_.size() + 1 &&
            workqueue_workers_ < Process::kMaxCpus - 1 && !add_workqueue_worker(p) && !workqueue_workers_)
            return p.exiting;
        workqueue_requests_.push_back({priority, id, bucket});
    }
    cv_.notify_any(&workqueue_requests_);
    return true;
}

int Kernel::workq_stack_events(const std::shared_ptr<Kqueue>& q, uint64_t id, unsigned bucket,
                              uint64_t user, Cpu* returning, uint64_t& sp, int& count) {
    // libpthread-519 kern/kern_support.c workq_kevent and xnu-10002.81.5
    // kern_event.c kevent_internal: stack data grows down, just below
    // the output array and (for a workloop) its kqueue_id_t.
    std::array<Kevent, stack_event_slots> batch{};
    const auto events = user - sizeof(batch);
    EventData data{events - 32768, 32768 - (id ? sizeof(id) : 0), true};
    if (id && !process_.mem.store<uint64_t>(events - sizeof(id), id)) return 14;
    count = 0;
    if (returning) {
        int err = apply_changes(*returning, q, id, bool(id), bool(bucket), returning->x(1),
                                int32_t(returning->x(2)), events, stack_event_slots, count);
        if (err) return err;
    }
    // kern_event.c::kqworkloop_begin_processing: a parking servicer
    // yields the loop while another thread owns it.
    if (!count && !(returning && id && q->owner)) {
        refresh_event_notes(*q);
        count = collect_events(*q, batch.data(), stack_event_slots, data, bucket);
        if (count && !process_.mem.write(events, batch.data(), size_t(count) * sizeof(Kevent))) return 14;
    }
    sp = (data.address + data.remaining) & ~uint64_t(15);
    return 0;
}

bool Kernel::add_workqueue_worker(Process& p) {
    // libpthread-519 kern/kern_support.c workq_create_threadstack,
    // workq_thread_allocsize, workq_thread_get_addrs and workq_setup_thread.
    constexpr uint64_t guard = GuestMemory::kPage, stack = 512 * 1024, offset = 12 * 1024;
    const auto size = guard + stack + GuestMemory::page_ceil(offset + pthread_reg.pthread_size);
    const auto base = p.mem.map_anywhere(size, layout::kThreadStackHint, GuestMemory::kPage, GuestMemory::kAddressLimit,
                                         kProtRead | kProtWrite, "workqueue stack");
    if (!base) { worker_error_ = "no address space for a " + std::to_string(size) + "-byte workqueue stack"; return false; }
    const auto low = *base + guard, user = low + stack + offset;
    if (!p.mem.protect(*base, guard, kProtNone)) {
        worker_error_ = "cannot protect the workqueue stack guard";
        p.mem.unmap(*base, size);
        return false;
    }
    auto child = p.attach_pthread(user);
    if (!child) { worker_error_ = p.exiting ? "the process is exiting" : "no free thread slot for a workqueue pthread"; p.mem.unmap(*base, size); return false; }
    const uint32_t port = thread_port_for(child);
    child->workqueue_thread = true;
    child->tpidrro_el0 = pthread_reg.tsd_offset ? user + pthread_reg.tsd_offset : 0;
    ++workqueue_workers_;
    try {
        std::thread([this, hold = p.host_thread(), child, user, low, port, base = *base, size]() mutable {
            auto& proc = child->proc;
            std::optional<IpcMutex::Scope> tag;
            if (IpcMutex::tracing) tag.emplace(IpcMutex::Context{IpcMutex::Kind::Worker, proc.pid});
#ifdef _WIN32
            std::optional<ProcessClock::Execution> executing(std::in_place, proc.cpu_clock);
#endif
            bool reuse = false;
            IdleWorker idle;
            GuestThread::current = child.get();
            const auto enter = [&](uint64_t sp, std::initializer_list<uint64_t> args) {
                try { child->start(pthread_reg.wqthread, sp, args); }
                catch (const std::exception& e) { child->fault = Fault{e.what(), pthread_reg.wqthread}; }
            };
            const auto end_on_fault = [&] {
                if (!child->fault) return;
                proc.record_fault(*child->fault);
                proc.request_exit(134);
            };
            std::unique_lock lock(mutex_);
            while (!proc.exiting) {
                auto it = workqueue_requests_.end();
                auto ready = [&] {
                    return proc.exiting || (it = next_workqueue_request()) != workqueue_requests_.end() || idle.dying;
                };
                idle.ready = &ready;
                if (!reuse) cv_.wait_any(lock, &workqueue_requests_, ready);
                else if (!ready() && !park_worker(idle)) {
                    cv_.wait_any(lock, &workqueue_requests_, ready);
                    std::erase(workqueue_idle_, &idle);
                }
                if (proc.exiting) { cv_.notify_all(); break; }
                if (it == workqueue_requests_.end()) {
                    // workq_unpark_for_death_and_unlock and libpthread-519
                    // kern/kern_support.c workq_setup_thread with
                    // WQ_SETUP_EXIT_THREAD: _pthread_wqthread runs the thread's
                    // destructors and terminates it, at the cleanup QoS or lower.
                    ++workqueue_busy_;
                    const uint32_t qos = std::min(qos_class(child->pthread_priority), 4u); // WORKQ_THREAD_QOS_CLEANUP
                    child->pthread_priority = qos ? (1u << (qos + 7)) | 0xff : 0;
                    child->refresh_host_schedule(true);
                    child->workqueue_overcommit = true; // not in the constrained count
                    child->workqueue_cooperative = false;
                    lock.unlock();
                    enter(user, {user, port, low, 0, 0x44000 | 0x20000 | qos, ~uint64_t(0)}); // WORKQ_EXIT_THREAD_NKEVENT
                    end_on_fault();
                    lock.lock();
                    --workqueue_busy_;
                    if (!child->workqueue_overcommit) --workqueue_constrained_;
                    break;
                }
                // pthread_workqueue.c workq_select_threadreq_or_park_and_unlock,
                // workq_thread_setup_and_run. New and reused workers enter the
                // registered trampoline with a freshly initialized register state.
                const auto [priority, loop_id, bucket, cooperative] = *it;
                workqueue_requests_.erase(it);
                ++workqueue_busy_;
                if (idle.dying) { // workq_pop_idle_thread
                    idle.dying = false;
                    reap_idle_workers(1);
                }
                workqueue_running_.push_back(child.get());
                child->workqueue_overcommit = (priority & 0x80000000) != 0;
                child->workqueue_cooperative = cooperative;
                if (cooperative) ++cooperative_scheduled_[cooperative_bucket(qos_class(priority))];
                else if (bucket != 7 && !child->workqueue_overcommit) ++workqueue_constrained_;
                uint32_t flags = 0x44000 | qos_class(priority); // NEWSPI | PRIO_QOS
                if (reuse) flags |= 0x20000;
                if (!reuse && pthread_reg.tsd_offset) flags |= 0x200000;
                if (priority & 0x80000000) flags |= 0x10000;
                if (cooperative) flags |= 0x01000000; // workqueue_syscalls.h WQ_FLAG_THREAD_COOPERATIVE
                uint64_t events = 0, sp = user;
                int count = 0;
                std::shared_ptr<Kqueue> loop;
                if (loop_id || bucket) {
                    // libpthread-519 kern/kern_support.c workq_kevent:
                    // WQ_KEVENT_LIST_LEN slots immediately below pthread_t.
                    // kern_event.c kevent_internal stores kqueue_id_t before them.
                    loop = bucket ? workq_events_ : workloops_.at(loop_id);
                    if (bucket) loop->bound_buckets[bucket] = user;
                    else {
                        loop->bound_thread = user;
                        loop->bound_schedule = child->host_schedule;
                        lend_workloop(*loop);
                    }
                    trace_workloop_lifecycle(WorkloopTraceKind::bind, proc.pid, loop_id,
                                             loop.get(), child->pthread_self(), bucket, 0);
                    child->bound_bucket = bucket;
                    child->bound_workloop = loop_id;
                    child->bound_event_thread = user;
                    events = user - stack_event_slots * sizeof(Kevent);
                    if (workq_stack_events(loop, loop_id, bucket, user, nullptr, sp, count))
                        child->fault = Fault{"workloop event buffer copyout failed", events};
                    flags |= loop_id ? 0x480000 : 0x80000; // WORKLOOP | KEVENT or KEVENT
                    if (bucket == 7) flags |= 0x100000; // WQ_FLAG_THREAD_EVENT_MANAGER
                }
                child->pthread_priority = priority & 0xffffff;
                child->refresh_host_schedule(true);
                child->workqueue_returned = false;
                child->sigmask = worker_sigmask();
                if (!workqueue_requests_.empty() && next_workqueue_request() != workqueue_requests_.end()) {
                    // workq_schedule_creator: the next admissible request
                    // needs an idle worker; create one if none is parked.
                    if (workqueue_busy_ == workqueue_workers_ && workqueue_workers_ < Process::kMaxCpus - 1)
                        add_workqueue_worker(proc);
                    cv_.notify_any(&workqueue_requests_);
                }
                lock.unlock();
                while (!child->fault && !proc.exiting) {
                    child->workqueue_event_count = 0;
                    enter(sp, {user, port, low, events, flags, uint64_t(count)});
                    count = child->workqueue_event_count;
                    if (!count) break;
                    // workq_thread_return: kevent returned output, and the
                    // same thread keeps ownership, port and pthread_t.
                    sp = child->workqueue_event_sp;
                    flags = (flags & ~0x200000u) | 0x20000u; // TSD already set, REUSE
                    if (bucket == 7) flags = 0x40000 | 0x20000 | 0x80000 | 0x100000;
                }
                end_on_fault();
                lock.lock();
                --workqueue_busy_;
                std::erase(workqueue_running_, child.get());
                if (cooperative) --cooperative_scheduled_[cooperative_bucket(qos_class(child->pthread_priority))];
                else if (bucket != 7 && !child->workqueue_overcommit) --workqueue_constrained_;
                // xnu-10002.81.5 pthread_workqueue.c workq_schedule_creator:
                // returning a worker changes this pool's allowance only.
                // Keep the exit wake chain and event cleanup independent.
                if (proc.exiting) cv_.notify_all();
                else if (!workqueue_requests_.empty()) cv_.notify_any(&workqueue_requests_);
                if (bucket) {
                    // SET_SELF may have unbound this worker and scheduled a
                    // successor already. The old return must not clear it.
                    if (loop->bound_buckets[bucket] == user) loop->bound_buckets[bucket] = 0;
                    child->bound_bucket = 0;
                    child->bound_event_thread = 0;
                    refresh_event_notes(*loop);
                    if (!proc.exiting) redrive_workq();
                } else if (loop) {
                    loop->bound_thread = child->bound_workloop = 0;
                    loop->bound_schedule.reset();
                    lend_workloop(*loop);
                    child->bound_event_thread = 0;
                    trace_workloop_lifecycle(WorkloopTraceKind::unbind, proc.pid, loop_id,
                                             loop.get(), child->pthread_self(), 0, 0);
                    if (!loop->workloop_in_use()) {
                        workloops_.erase(loop_id);
                        trace_workloop_lifecycle(WorkloopTraceKind::map_erase, proc.pid, loop_id,
                                                 loop.get(), child->pthread_self(), 0, 0);
                    }
                    else if (!proc.exiting) redrive_workloop(proc, loop_id, *loop);
                }
                if (!child->workqueue_returned) break;
                // pthread_workqueue.c clears ith_voucher on park or before
                // reuse of a worker for a fresh request.
                child->voucher.reset();
                reuse = true;
            }
            --workqueue_workers_;
            if (!child->terminated) port_deallocate(task_port_, port);
            if (idle.dying) reap_idle_workers(1); // workq_thread_terminate
            lock.unlock();
            // Another thread can already own these addresses after bsdthread_terminate.
            if (!child->terminated) proc.mem.unmap(base, size);
#ifdef _WIN32
            executing.reset();
#endif
            proc.forget_thread(child->pthread_self());
            if (child->terminated) {
                // workq_thread_terminate: the thread limit can have held a request back.
                lock.lock();
                if (!proc.exiting && !workqueue_requests_.empty() && workqueue_busy_ == workqueue_workers_ &&
                    workqueue_workers_ < Process::kMaxCpus - 1 && next_workqueue_request() != workqueue_requests_.end())
                    add_workqueue_worker(proc);
                lock.unlock();
            }
            GuestThread::current = nullptr;
            tag.reset();
            child.reset();
            hold.reset();
        }).detach();
    } catch (const std::system_error& e) {
        worker_error_ = std::string("host thread creation failed: ") + e.what();
        --workqueue_workers_;
        port_deallocate(task_port_, port);
        // The caller owns the IPC lock. forget_thread now releases the
        // thread's exception-action rights, after dropping threads_mutex_.
        // Restore this caller-owned lock even if retirement throws.
        mutex_.unlock();
        {
            struct Relock { IpcMutex& mutex; ~Relock() { mutex.lock(); } } relock{mutex_};
            p.forget_thread(child->pthread_self());
        }
        p.mem.unmap(*base, size);
        return false;
    }
    return true;
}

bool Kernel::workqueue_call(Cpu& c, int64_t syscall) {
    // xnu-10002.81.5 bsd/pthread/pthread_workqueue.c workq_open,
    // workq_kernreturn, workq_reqthreads and workq_thread_return.
    // Operation numbers and packed config: bsd/pthread/workqueue_syscalls.h.
    auto reply = [&](int err) {
        c.set_x(0, err);
        c.set_pstate(err ? c.pstate() | (1u << 29) : c.pstate() & ~(1u << 29));
        return true;
    };
    std::lock_guard lock(mutex_);
    if (!pthread_reg.registered) return reply(22);
    if (syscall == 367) { workqueue_open = true; return reply(0); }
    const uint32_t op = uint32_t(c.x(0));
    if (op == 0x80) { // pthread_workqueue.c WQOPS_SET_EVENT_MANAGER_PRIORITY
        if (!workqueue_open) return reply(22);
        uint32_t priority = uint32_t(c.x(2));
        // priority_private.h: scheduler priorities take precedence over QoS.
        // thread_policy_private.h: THREAD_QOS_MIN_TIER_IMPORTANCE is -15.
        if (priority & 0x20000000) priority &= 0x2000ffff;
        else {
            const int relative = int8_t(priority) + 1;
            if (!qos_class(priority) || relative > 0 || relative < -15) return reply(22);
            priority &= 0x00ffffff;
        }
        event_manager_priority_ = std::max(event_manager_priority_, priority);
        return reply(0);
    }
    if (op == 0x400) {
        struct { uint32_t version, flags; uint64_t serial, label; } cfg{};
        const size_t n = std::min<uint64_t>(sizeof cfg, uint64_t(int32_t(c.x(2))));
        if (n && !c.proc.mem.read(c.x(1), &cfg, n)) return reply(14);
        if (!cfg.version || cfg.flags) return reply(45);
        dispatch_serial_offset = cfg.serial;
        if (cfg.version >= 2) dispatch_label_offset = cfg.label;
        return reply(0);
    }
    if (op == 0x10) {
        dispatch_serial_offset = uint64_t(int32_t(c.x(2)));
        return reply(0);
    }
    if (op == 4 || op == 0x40 || op == 0x100) {
        if (!c.thread.workqueue_thread) return reply(22);
        const auto id = c.thread.bound_workloop;
        const auto bucket = c.thread.bound_bucket;
        if (!id && !bucket && c.x(1) && int32_t(c.x(2))) return reply(22);
        c.thread.sigmask = worker_sigmask();
        if (id || bucket) {
            auto q = bucket ? workq_events_ : workloops_.at(id);
            const uint64_t user = bucket ? q->bound_buckets[bucket] : q->bound_thread;
            int err = workq_stack_events(q, id, bucket, user, &c,
                                         c.thread.workqueue_event_sp, c.thread.workqueue_event_count);
            if (err < 0) return true; // the filter reported a fault
            if (err) return reply(err);
        }
        c.thread.workqueue_returned = !c.thread.workqueue_event_count;
        c.stop(Stop::ThreadExit);
        return true;
    }
    if (op == 0x20 || op == 0x30) {
        const auto priority = uint32_t(c.x(3)), count = uint32_t(c.x(2));
        if (!workqueue_open || !count || count > UINT16_MAX || !qos_class(priority)) return reply(22);
        if (op == 0x30 && count > 1) return reply(45);
        if (op == 0x30 && (priority & 0x80000000)) return reply(22);
        const bool cooperative = op == 0x30;
        const auto limit = (cooperative || (priority & 0x80000000)) ? Process::kMaxCpus - 1 :
            std::min<size_t>(Process::kMaxCpus - 1, workqueue_busy_ +
                             constrained_allowance(qos_class(priority), workqueue_parallelism()));
        const auto demand = workqueue_busy_ + workqueue_requests_.size() + count;
        if (!cooperative || cooperative_allowed(qos_class(priority))) {
            while (workqueue_workers_ < std::min<size_t>(demand, limit)) {
                if (add_workqueue_worker(c.proc)) continue;
                // workq_reqthreads: an exiting process drops the request and returns 0.
                if (!workqueue_workers_) return reply(c.proc.exiting ? 0 : 12);
                break;
            }
        }
        workqueue_requests_.insert(workqueue_requests_.end(), count, WorkRequest{priority, 0, 0, cooperative});
        // pthread_workqueue.c workq_reqthreads -> workq_schedule_creator: a
        // parked worker evaluates the request when woken. Without one, the
        // creator is started now when the request is admissible, or
        // workq_schedule_delayed_thread_creation rechecks once the busy
        // workers leave the stalled window (next_workqueue_request schedules
        // that and marks the request held for workers entering the kernel).
        if (workqueue_busy_ == workqueue_workers_ && next_workqueue_request() != workqueue_requests_.end() &&
            workqueue_workers_ < Process::kMaxCpus - 1)
            add_workqueue_worker(c.proc);
        cv_.notify_any(&workqueue_requests_);
        return reply(0);
    }
    c.fault("workq_kernreturn operation " + std::to_string(op) + " is not implemented", c.pc() - 4, 0);
    return true;
}
}
