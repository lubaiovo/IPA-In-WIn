// Blocking on kernel state guarded by one mutex.
//
// A waiter registers the condition it waits for. notify_all(), called with the
// mutex held, evaluates the conditions and wakes only the threads that can
// proceed: one event does not send every blocked guest thread after the lock.
#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <list>
#include <mutex>
#include "ipc_mutex.h"
#include <optional>
#ifdef _WIN32
#include <memory>
#endif

namespace ipa {
#ifdef _WIN32
// Per host thread: an auto-reset event and a high resolution timer. Condition
// variables round a timeout up to the next scheduler tick.
class PreciseWait {
public:
    explicit PreciseWait(bool timer_service = false);
    ~PreciseWait();
    static PreciseWait& current();
    // Returns on signal() or when the deadline passes.
    void wait(const std::chrono::steady_clock::time_point* deadline);
    void signal();
    // The same in two steps. Any thread may set the timer of one that waits.
    bool set_timer(const std::chrono::steady_clock::time_point& deadline);
    void advance_timer(const std::chrono::steady_clock::time_point& earlier);
    void wait_for_timer();
    void interrupt_timer();
private:
    void* event_;
    void* timer_;
    const bool precise_alarm_;
    std::atomic<std::chrono::steady_clock::time_point> alarm_{};
};
#endif


// Declare after the stack waiter and its lock. Registration can throw
// before block releases the lock. On a grant the queue may already be
// gone, so cleanup must first check the stack record, not the queue.
template<class F>
struct WaitCleanup {
    F unlink;
    ~WaitCleanup() { unlink(); }
};

class WaitSet {
    struct Waiter;
public:
    using Time = std::chrono::steady_clock::time_point;

    // A queue which has already chosen a recipient can wake it directly.
    // Both grant and registration are protected by the IPC mutex. Keep the
    // ordinary predicate registered as well for abort, exit and destruction.
    class Grant {
        friend class WaitSet;
        Waiter* current = nullptr;
        bool granted = false;
    public:
        void give();
        explicit operator bool() const { return granted; }
    };
    template<class Interrupted>
    void wait_grant(IpcLock& lock, Grant& grant, Interrupted interrupted, const Time* deadline = nullptr) {
        auto ready = [&] { return grant || interrupted(); };
        while (!ready()) {
            if (deadline && std::chrono::steady_clock::now() >= *deadline) return;
            Waiter waiter{condition(ready), nullptr, nullptr, true};
            grant.current = &waiter;
            WaitCleanup reset{[&] { grant.current = nullptr; }};
            block(lock, waiter, deadline);
        }
    }

    // `ready` must only read state guarded by the mutex: it also runs on the
    // thread that calls notify_all().
    template<class Lock, class Ready>
    void wait(Lock& lock, Ready ready) {
        while (!ready()) block(lock, condition(ready), nullptr);
    }
    template<class Lock, class Ready>
    bool wait_until(Lock& lock, Time deadline, Ready ready) {
        while (!ready()) {
            if (std::chrono::steady_clock::now() >= deadline) return ready();
            block(lock, condition(ready), &deadline);
        }
        return true;
    }
    template<class Lock, class Rep, class Period, class Ready>
    bool wait_for(Lock& lock, std::chrono::duration<Rep, Period> time, Ready ready) {
        return wait_until(lock, std::chrono::steady_clock::now() + time, ready);
    }
    // A kqueue scan can change state and must run on the scanner. The
    // registration lives as long as the queue; read it under the same
    // domain lock as the knotes so a concurrent attach is visible.
    struct Scan {
        bool may_watch_mach = false;
        bool may_watch_network = false;
    };
    template<class Lock, class Ready>
    void wait_scan(Lock& lock, const Scan& scan, Ready ready) {
        while (!ready()) block(lock, {}, nullptr, nullptr, &scan);
    }
    template<class Lock, class Ready>
    bool wait_scan_until(Lock& lock, const Scan& scan, Time deadline, Ready ready) {
        while (!ready()) {
            // xnu-10002.81.5 bsd/kern/kern_event.c kqueue_scan: process
            // once for an immediate poll. No wake or unlock has occurred
            // since the failed scan, so do not run its side effects again.
            if (std::chrono::steady_clock::now() >= deadline) return false;
            block(lock, {}, &deadline, nullptr, &scan);
        }
        return true;
    }
    // Interchangeable threads, such as idle workers: an event wakes the most
    // recent one. After consuming its work a thread can notify the group again.
    // `ready` stays the caller's object: notify_waiter finds the thread by it.
    template<class Lock, class Ready>
    void wait_any(Lock& lock, const void* group, Ready&& ready) {
        while (!ready()) block(lock, condition(ready), nullptr, group);
    }
    // Only this group's work changed. The mutex still protects the waiter
    // list; leave pending wakes, unrelated groups and self-checks alone.
    void notify_any(const void* group);
    // The thread that waits with this condition object, whatever its group does.
    void notify_waiter(const void* ready);
    // Ordinary predicate waiters always recheck. Restrict only the
    // side-effecting scans. Interrupts and unclassified events use All.
    enum class Source { All, Mach, Network, Sync };
    void notify_all(Source source = Source::All) { notify(source, nullptr); }
    void notify_queue(const Scan& scan) { notify(Source::All, &scan); }

private:
    struct Condition {
        bool (*evaluate)(void*) = nullptr;
        void* context = nullptr;
    };
    template<class Ready>
    static Condition condition(Ready& ready) {
        return {[](void* context) { return bool((*static_cast<Ready*>(context))()); }, &ready};
    }
    struct Waiter {
        Condition condition;
        const void* group;
        const Scan* scan;
        void signal();
        bool interested(Source source, const Scan* target) const {
            if (!scan) return true;
            if (target) return target == scan;
            return source == Source::All || (source == Source::Mach && scan->may_watch_mach)
                || (source == Source::Network && scan->may_watch_network);
        }
        bool direct = false;
        std::atomic<bool> signaled{false};
#ifdef _WIN32
        PreciseWait* thread;
#else
        std::condition_variable_any wake;
#endif
    };
    template<class Lock>
    void block(Lock& lock, Condition ready, const Time* deadline, const void* group = nullptr,
               const Scan* scan = nullptr);
    template<class Lock>
    void block(Lock& lock, Waiter& waiter, const Time* deadline);
    void notify(Source, const Scan*);
    std::list<Waiter*> waiters_;
};

// One service thread sleeping until a deadline or a notification.
class AlarmClock {
public:
    void wait(IpcLock& lock, const std::chrono::steady_clock::time_point* deadline);
    void notify_one(); // mutex held
    // Mutex held. The thread that waits wakes at this time instead of a later one.
    void wake_at(const std::chrono::steady_clock::time_point& earlier);
private:
#ifdef _WIN32
    PreciseWait* thread_ = nullptr;
#else
    std::condition_variable_any wake_;
#endif
};
} // namespace ipa
