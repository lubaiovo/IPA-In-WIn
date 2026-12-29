#include "wait_set.h"
#include "main_svc_trace.h"

#include <algorithm>
#include <stdexcept>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
#endif

namespace ipa {
void WaitSet::Grant::give() {
    // xnu-10002.81.5 kern/sync_sema.c semaphore_wait_internal can
    // signal the very semaphore being waited on before we go to sleep.
    // An interrupt can also have posted the host event already.
    granted = true;
    if (current && !current->signaled) current->signal();
}

template<class Lock>
void WaitSet::block(Lock& lock, Condition ready, const Time* deadline, const void* group, const Scan* scan) {
    Waiter waiter{ready, group, scan};
    block(lock, waiter, deadline);
}

void WaitSet::notify_any(const void* group) {
    if (!group) return;
    Waiter* recent = nullptr;
    for (auto* w : waiters_) {
        if (w->group != group) continue;
        if (w->signaled) return;
        if (!recent) recent = w;
    }
    if (!recent || !recent->condition.evaluate(recent->condition.context)) return;
    recent->signal();
}

void WaitSet::Waiter::signal() {
    signaled.store(true, std::memory_order_relaxed);
#ifdef _WIN32
    thread->signal();
#else
    wake.notify_one();
#endif
}

#ifdef _WIN32
PreciseWait::PreciseWait(bool timer_service)
    : event_(CreateEventW(nullptr, FALSE, FALSE, nullptr)),
      timer_(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS)),
      // xnu-10002.81.5 bsd/kern/kern_event.c filt_timerattach and
      // osfmk/kern/thread_call.c thread_call_setup: high priority callouts.
      precise_alarm_(timer_service && timer_ && SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL)) {
    if (!timer_) timer_ = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS); // before Windows 10 1803
    if (!event_ || !timer_) {
        if (event_) CloseHandle(event_);
        if (timer_) CloseHandle(timer_);
        throw std::runtime_error("cannot create a guest wait object");
    }
}
PreciseWait::~PreciseWait() {
    CloseHandle(event_);
    CloseHandle(timer_);
}
PreciseWait& PreciseWait::current() {
    thread_local PreciseWait instance;
    return instance;
}
void PreciseWait::signal() { SetEvent(event_); }
void PreciseWait::wait(const std::chrono::steady_clock::time_point* deadline) {
    if (!deadline) {
        WaitForSingleObject(event_, INFINITE);
        return;
    }
    const auto remaining = std::chrono::duration_cast<std::chrono::nanoseconds>(*deadline - std::chrono::steady_clock::now()).count();
    if (remaining <= 0) {
        WaitForSingleObject(event_, 0);
        return;
    }
    LARGE_INTEGER due;
    due.QuadPart = -std::max<long long>(1, remaining / 100); // relative, 100 ns units
    if (!SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE)) {
        WaitForSingleObject(event_, DWORD(std::min<long long>(remaining / 1000000 + 1, 60000)));
        return;
    }
    const HANDLE handles[] = {event_, timer_};
    WaitForMultipleObjects(2, handles, FALSE, INFINITE);
    CancelWaitableTimer(timer_);
}

template<class Lock>
void WaitSet::block(Lock& lock, Waiter& waiter, const Time* deadline) {
    waiter.thread = &PreciseWait::current();
    const auto position = waiters_.insert(waiters_.begin(), &waiter);
    lock.unlock();
    auto* timing = main_svc_timing;
    const auto start = timing ? MainSvcTiming::Clock::now() : Time{};
    // Only an indefinite, directed handoff on a high-priority host thread
    // gets a short spin. The flag is just a hint: always consume the event
    // and reacquire the mutex before inspecting any queue or guest state.
    if (waiter.direct && !deadline && GetThreadPriority(GetCurrentThread()) == THREAD_PRIORITY_HIGHEST) {
        const auto stop = std::chrono::steady_clock::now() + std::chrono::microseconds(5);
        while (!waiter.signaled.load(std::memory_order_relaxed) && std::chrono::steady_clock::now() < stop)
            YieldProcessor();
    }
    waiter.thread->wait(deadline);
    if (timing) timing->cv_ns += MainSvcTiming::elapsed(start);
    acquire_ipc(lock);
    waiters_.erase(position);
}
void WaitSet::notify(Source source, const Scan* target) {
    // A group whose previous wakeup has not been consumed needs no other one.
    constexpr size_t fast_groups = 8;
    const void* pending[fast_groups];
    size_t groups = 0;
    const auto handled = [&](const void* group) {
        if (std::find(pending, pending + groups, group) != pending + groups) return true;
        // The stack cache is an optimization, not a limit on coalescing.
        // With the mutex held, the waiter flags cover every uncached group,
        // including groups signaled during this notification.
        return groups == fast_groups && std::any_of(waiters_.begin(), waiters_.end(),
            [=](const Waiter* waiter) { return waiter->group == group && waiter->signaled; });
    };
    for (auto* waiter : waiters_)
        if (groups < fast_groups && waiter->group && waiter->signaled && !handled(waiter->group))
            pending[groups++] = waiter->group;
    for (auto* waiter : waiters_) {
        if (waiter->signaled || !waiter->interested(source, target) || (waiter->group && handled(waiter->group))) continue;
        if (waiter->condition.evaluate && !waiter->condition.evaluate(waiter->condition.context)) continue;
        waiter->signal();
        if (waiter->group && groups < fast_groups) pending[groups++] = waiter->group;
    }
}

// Only the timer service uses the split arm/wait protocol. Windows can
// deliver even a high-resolution timer late. Sleep for at least half of
// each interval and finish a short tail outside the IPC lock.
static constexpr auto alarm_lead = std::chrono::microseconds(200);
bool PreciseWait::set_timer(const std::chrono::steady_clock::time_point& deadline) {
    using namespace std::chrono;
    alarm_.store(deadline, std::memory_order_relaxed);
    const auto remaining = duration_cast<nanoseconds>(deadline - steady_clock::now());
    const auto sleep = precise_alarm_ ? remaining - std::min(remaining / 2, nanoseconds(alarm_lead)) : remaining;
    LARGE_INTEGER due;
    due.QuadPart = -std::max<long long>(1, sleep.count() / 100); // relative, 100 ns units
    if (SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE)) return true;
    alarm_.store({}, std::memory_order_relaxed);
    return false;
}
void PreciseWait::advance_timer(const std::chrono::steady_clock::time_point& earlier) {
    // A failed arm may be waiting on just the event. Do not reprogram
    // the timer concurrently with that fallback or undo an interrupt.
    if (alarm_.load(std::memory_order_relaxed) == std::chrono::steady_clock::time_point{} || !set_timer(earlier))
        interrupt_timer();
}
void PreciseWait::interrupt_timer() {
    alarm_.store({}, std::memory_order_relaxed);
    signal();
}
void PreciseWait::wait_for_timer() {
    const HANDLE handles[] = {event_, timer_};
    if (WaitForMultipleObjects(2, handles, FALSE, INFINITE) != WAIT_OBJECT_0 + 1 || !precise_alarm_) return;
    // Rearms and interrupts can race the timer. This is only a hint:
    // service_timers rechecks every arm under the lock before delivery
    // (xnu-10002.81.5 kern/mk_timer.c and kern_event.c filt_timerexpire).
    const auto due = alarm_.load(std::memory_order_relaxed);
    auto now = std::chrono::steady_clock::now();
    if (due > now + alarm_lead) return;
    while (now < due && alarm_.load(std::memory_order_relaxed) == due) {
        YieldProcessor();
        now = std::chrono::steady_clock::now();
    }
}

void AlarmClock::wait(IpcLock& lock, const std::chrono::steady_clock::time_point* deadline) {
    thread_local PreciseWait service(true);
    thread_ = &service;
    // Set before the mutex is free: wake_at then changes this one. Without a
    // deadline too, which clears a timer that has gone off unnoticed.
    if (thread_->set_timer(deadline ? *deadline : std::chrono::steady_clock::now() + std::chrono::hours(24))) {
        lock.unlock();
        thread_->wait_for_timer();
    } else {
        lock.unlock();
        thread_->wait(deadline);
    }
    lock.lock();
    thread_ = nullptr;
}
void AlarmClock::notify_one() { if (thread_) thread_->interrupt_timer(); }
void AlarmClock::wake_at(const std::chrono::steady_clock::time_point& earlier) {
    if (thread_) thread_->advance_timer(earlier);
}
#else
template<class Lock>
void WaitSet::block(Lock& lock, Waiter& waiter, const Time* deadline) {
    const auto position = waiters_.insert(waiters_.begin(), &waiter);
    WaitCleanup cleanup{[&] { waiters_.erase(position); }};
    // std::condition_variable returns with the lock held, so the portable
    // path includes reacquisition in the sleep time.
    auto* timing = main_svc_timing;
    const auto start = timing ? MainSvcTiming::Clock::now() : Time{};
    if (deadline) waiter.wake.wait_until(lock, *deadline);
    else waiter.wake.wait(lock);
    if (timing) timing->cv_ns += MainSvcTiming::elapsed(start);
}
void WaitSet::notify(Source source, const Scan* target) {
    for (auto* waiter : waiters_) {
        if (waiter->signaled || !waiter->interested(source, target) ||
            (waiter->condition.evaluate && !waiter->condition.evaluate(waiter->condition.context))) continue;
        waiter->signal();
    }
}
void AlarmClock::wake_at(const std::chrono::steady_clock::time_point&) { notify_one(); }
void AlarmClock::wait(IpcLock& lock, const std::chrono::steady_clock::time_point* deadline) {
    if (deadline) wake_.wait_until(lock, *deadline);
    else wake_.wait(lock);
}
void AlarmClock::notify_one() { wake_.notify_one(); }
#endif
void WaitSet::notify_waiter(const void* ready) {
    for (auto* waiter : waiters_) {
        if (waiter->condition.context != ready || waiter->signaled) continue;
        waiter->signal();
        return;
    }
}
template void WaitSet::block(IpcLock&, Waiter&, const Time*);
// The same wait protocol is used by the IPC domain and independent ulock buckets.
template void WaitSet::block(IpcLock&, Condition, const Time*, const void*, const Scan*);
template void WaitSet::block(std::unique_lock<std::mutex>&, Condition, const Time*, const void*, const Scan*);
} // namespace ipa
