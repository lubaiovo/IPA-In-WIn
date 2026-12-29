#pragma once
#include <chrono>
#include <cstdint>
#include <mutex>

namespace ipa {
// Optional subintervals of the outermost main-thread SVC. Set only around
// the foreground thread's kernel call when IPA_TRACE_MAIN_SVC=1.
struct MainSvcTiming {
    uint64_t mutex_ns = 0, cv_ns = 0;
    using Clock = std::chrono::steady_clock;
    static uint64_t elapsed(Clock::time_point start) {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
    }
};
inline thread_local MainSvcTiming* main_svc_timing = nullptr;

// The caller owns a deferred lock. Include the time to rejoin the IPC
// domain after blocking, but never count the same sleep in both fields.
template<class Mutex>
inline void acquire_ipc(std::unique_lock<Mutex>& lock) {
    auto* timing = main_svc_timing;
    if (!timing) return lock.lock();
    const auto start = MainSvcTiming::Clock::now();
    lock.lock();
    timing->mutex_ns += MainSvcTiming::elapsed(start);
}
}
