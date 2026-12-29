#include "guest_process.h"
#include "host_schedule.h"
#include <algorithm>
#include <chrono>
#include <thread>

namespace ipa {
namespace {
// libpthread-519 kern/synch_internal.h: PTHRW_COUNT_MASK, PTHRW_INC,
// PTH_RWS_CV_CBIT/PBIT and is_seqlower, including sequence wraparound.
constexpr uint32_t mask = 0xffffff00, step = 0x100, cleared = 1, preposted = 2;
bool before(uint32_t a, uint32_t b) {
    a &= mask;
    b &= mask;
    return a < b ? b - a < mask / 2 : a - b > mask / 2;
}

// A signal that finds nobody waiting is lost, and code that signals without a
// predicate counts on the time that a wakeup takes. AudioQueueObject::
// PlaySliceComplete (AudioToolbox) runs on the I/O thread: it queues the buffer
// that was played and signals the converter thread, which returns all that are
// queued and waits again. When the last buffer is a few frames long, both it and
// the one before it end in one I/O cycle, a microsecond apart, long before the
// converter thread runs. Here the end of the last slice is code that may run for
// the first time, and loading or translating it takes longer than a wakeup: the
// second signal found the converter thread at work, the last buffer never came
// back, and a speech never ended. So a thread that a realtime one wakes (sched_prim.c
// TH_MODE_REALTIME) goes on when that one has reached its next kernel call, where it
// would wait, or after half a millisecond. Realtime threads do not wait for each other.
void after_signaller(const HostSchedule& signaller, uint32_t signalled) {
    using namespace std::chrono;
    const auto start = steady_clock::now();
    while (signaller.realtime_calls.load(std::memory_order_relaxed) == signalled) {
        const auto waited = steady_clock::now() - start;
        if (waited >= microseconds(500)) return;
        if (waited >= microseconds(50)) std::this_thread::yield();
#if defined(_M_X64) || defined(__x86_64__)
        else _mm_pause();
#endif
    }
}
}

void Kernel::ConditionQueue::wake(Entry& e) {
    if (e.realtime) *e.realtime = signaller;
    e.awakened->give();
}

auto Kernel::ConditionQueue::position(uint32_t sequence) -> std::list<Entry>::iterator {
    return std::find_if(entries.begin(), entries.end(), [&](const Entry& e) { return !before(e.sequence, sequence); });
}

// libpthread-519 kern/kern_synch.c: UPDATE_CVKWQ and ksyn_cvupdate_fixup.
void Kernel::ConditionQueue::update(uint32_t l, uint32_t s, bool fresh) {
    if (fresh || before(latest, l)) latest = l & mask;
    if (fresh || ((s & cleared) && before(served, s))) served = s & mask;
}

uint32_t Kernel::ConditionQueue::finish(uint32_t increment) {
    served += increment;
    if (served == latest) {
        entries.remove_if([&](const Entry& e) { return !e.awakened && !before(latest, e.sequence); });
        return increment | cleared;
    }
    if (!entries.empty() && std::none_of(entries.begin(), entries.end(), [](auto& e) { return e.awakened; }))
        return increment | preposted;
    return increment;
}

// ksyn_handle_cvbroad retains a broadcast marker for threads which incremented
// their L generation in userspace but have yet to enter the syscall.
uint32_t Kernel::ConditionQueue::broadcast(uint32_t upto) {
    uint32_t count = 0;
    auto it = entries.begin();
    while (it != entries.end() && !before(upto, it->sequence)) {
        if (it->awakened) {
            wake(*it);
            count += step;
        }
        it = entries.erase(it);
    }
    if (latest != served) entries.insert(it, Entry{upto, nullptr, 0});
    return count;
}

// ksyn_queue_find_signalseq and _ksyn_cvsignal_any prefer an exact or later
// eligible waiter. Waking an older generation converts the signal to a broadcast.
uint32_t Kernel::ConditionQueue::signal(uint32_t first, uint32_t upto, uint64_t thread) {
    if (latest == served) return 0;
    if (thread) {
        // _ksyn_cvsignal_thread broadens the signal if the targeted waiter
        // already moved off this condition, or its generation is out of range.
        auto match = std::find_if(entries.begin(), entries.end(), [&](const Entry& e) { return e.thread == thread; });
        if (match == entries.end()) return broadcast(upto);
        const auto seq = match->sequence;
        wake(*match);
        entries.erase(match);
        if (before(seq, first) || before(upto, seq)) return broadcast(upto);
        return step;
    }
    bool older = false;
    auto it = entries.begin();
    for (; it != entries.end(); ++it) {
        if (!it->awakened) {
            if (before(it->sequence, upto)) continue;
            if (it->sequence == upto || !it->preposts) {
                if (it->preposts) ++it->preposts;
                return 0;
            }
            break;
        }
        if (before(upto, it->sequence)) break;
        if (before(it->sequence, first)) { older = true; continue; }
        wake(*it);
        entries.erase(it);
        return step;
    }
    if (older) return broadcast(upto);
    entries.insert(it, Entry{upto, nullptr, 1});
    return 0;
}

bool Kernel::psynch_condition(Cpu& c, int64_t number) {
    // xnu-10002.81.5 bsd/kern/syscalls.master 303-305 and 312;
    // bsd/pthread/pthread_shims.c delegates to libpthread-519 kern/kern_synch.c
    // _psynch_cv{wait,signal,broad,clrprepost}.
    const bool wait = number == 305, broad = number == 303, clear = number == 312;
    const auto flags = uint32_t(c.x(wait ? 5 : broad ? 3 : clear ? 6 : 7));
    auto reply = [&](uint32_t value, bool error = false) {
        c.set_x(0, value);
        c.set_pstate(error ? c.pstate() | (1u << 29) : c.pstate() & ~(1u << 29));
        return true;
    };
    std::unique_lock lock(mutex_);
    // ksyn_wqfind: PTHREAD_PROCESS_SHARED finds the queue by VM object.
    const bool shared = (flags & 0x30) == 0x10;
    uint64_t addr = c.x(0);
    if (shared && !sync_key(c, c.x(0), addr)) return reply(22, true);
    if (clear) {
        // _psynch_cvclrprepost is also used by first-fit pthread mutex destroy.
        if (flags & 0x2000) {
            auto it = mutex_queues_.find(addr);
            if (it != mutex_queues_.end() && (flags & 0x1c0) == 0x80 && !before(uint32_t(c.x(1)), it->second.expected)) {
                it->second.preposts = 0;
                if (it->second.waiters.empty()) mutex_queues_.erase(it);
            }
        } else {
            auto it = conditions_.find(addr);
            if (it != conditions_.end()) {
                it->second->entries.remove_if([&](const auto& e) { return !e.awakened && !before(uint32_t(c.x(5)), e.sequence); });
                if (it->second->entries.empty() && it->second->latest == it->second->served) conditions_.erase(it);
            }
        }
        return reply(0);
    }
    const uint32_t l = uint32_t(c.x(1)) & mask, s = uint32_t(c.x(1) >> 32);
    const uint32_t first = (uint32_t(broad ? c.x(2) >> 32 : c.x(2)) & mask) + step;
    if (broad && (uint32_t(c.x(2)) >> 8) > Process::kMaxCpus) return reply(16, true); // task thread limit
    const auto target = number == 304 ? uint32_t(c.x(3)) : 0;
    uint64_t target_thread = 0;
    if (wait ? !before(s, l) : (before(l, s) || (!target && before(l, first)))) return reply(22, true);
    if (target) {
        auto* t = entry(target);
        if (!t || !t->send_refs || !t->port || !t->port->active || t->port->kind != PortKind::Thread) return reply(3, true);
        target_thread = t->port->object;
    }
    // Do not publish a null queue if allocation fails.
    auto it = conditions_.lower_bound(addr);
    const bool fresh = it == conditions_.end() || it->first != addr;
    if (fresh) it = conditions_.emplace_hint(it, addr, std::make_shared<ConditionQueue>());
    auto q = it->second;
    q->update(l, s, fresh);
    auto advance = [&](uint32_t increment) {
        const auto result = q->finish(increment);
        if ((result & cleared) && q->entries.empty()) conditions_.erase(addr);
        return result;
    };
    auto finish = [&](uint32_t increment) { return reply(advance(increment)); };
    if (!wait) {
        if (c.thread.time_constraint) q->signaller = {c.thread.host_schedule, c.thread.host_schedule->realtime_calls.load(std::memory_order_relaxed)};
        const auto woken = broad ? q->broadcast(l) : q->signal(first, l, target_thread);
        q->signaller = {};
        return finish(woken);
    }
    if (c.x(3)) {
        const auto next = uint32_t(c.x(4) >> 32) + step;
        uint64_t mutex = c.x(3);
        if (shared && !sync_key(c, c.x(3), mutex)) return reply(22, true);
        drop_mutex_locked(mutex, next, (flags & 0x1c0) == 0x80);
    }
    auto pos = q->position(l);
    if (pos != q->entries.end() && !pos->awakened) {
        uint32_t granted = step;
        if (pos->preposts) {
            if (pos->sequence != l) granted += q->broadcast(pos->sequence);
            else if (--pos->preposts == 0) q->entries.erase(pos);
        }
        return finish(granted);
    }
    if (pos != q->entries.end() && pos->sequence == l) return reply(16, true);
    WaitSet::Grant awakened;
    ConditionQueue::Signaller realtime;
    const auto token = q->entries.insert(pos, ConditionQueue::Entry{l, &awakened, 0, c.thread.pthread_self(),
                                                                    c.thread.time_constraint ? nullptr : &realtime});
    // _psynch_cvwait calls __pthread_testcancel(0). An interrupted wait goes
    // through psynch_cvcontinue, which advances S before returning EINTR.
    // bsd/pthread/pthread_shims.c psynch_wait_prepare: THREAD_ABORTSAFE.
    auto interrupted = [&] { return c.thread.safe_abort_pending() || c.thread.cancellation_requested() || c.proc.exiting.load(); };
    uint32_t result = 0;
    {
        WaitCleanup cleanup{[&] {
            if (awakened) return; // signal/broadcast owns the S-word increment
            q->entries.erase(token);
            result = advance(step);
        }};
        const uint64_t seconds = c.x(6), nanos = uint32_t(c.x(7)) & 0x3fffffff;
        if (seconds || nanos) {
            using namespace std::chrono;
            const auto now = steady_clock::now();
            const uint64_t max = duration_cast<nanoseconds>(steady_clock::time_point::max() - now).count();
            const auto interval = seconds > (max - nanos) / 1000000000 ? max : seconds * 1000000000 + nanos;
            const auto deadline = now + nanoseconds(interval);
            cv_.wait_grant(lock, awakened, interrupted, &deadline);
        } else cv_.wait_grant(lock, awakened, interrupted);
    }
    if (awakened) {
        if (realtime.thread) {
            lock.unlock();
            after_signaller(*realtime.thread, realtime.calls);
        }
        return reply(0);
    }
    // psynch_cvcontinue reports EINTR or ETIMEDOUT plus ECVCLEARED or
    // ECVPREPOST (libpthread-519 kern/kern_internal.h).
    return reply((interrupted() ? 4 : 60) | ((result & (cleared | preposted)) << 8), true);
}
}
