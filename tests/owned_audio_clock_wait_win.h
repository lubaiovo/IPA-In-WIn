#pragma once
// Reusable private Windows audio-clock wait candidate for isolated fixtures only.
// A caller owns the same mutex for its running predicate, stop notification and wait.
// Reuse is only after join; no production hook or implicit high-resolution mode.
#include <windows.h>
#include "owned_audio_timer_relative.h"

#include <chrono>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <utility>

namespace owned_audio_timer {
using Clock=std::chrono::steady_clock;
using Ns=std::chrono::nanoseconds;
using Lock=std::unique_lock<std::mutex>;
static_assert(Clock::is_steady&&std::is_same_v<Clock::duration,Ns>);

inline std::runtime_error failure(const char* call,DWORD code) {
    return std::runtime_error(std::string(call)+" Windows error "+std::to_string(code));
}

class Handle {
    HANDLE handle_=nullptr;
public:
    explicit Handle(HANDLE handle=nullptr) noexcept : handle_(handle) {}
    Handle(Handle&& other) noexcept : handle_(std::exchange(other.handle_,nullptr)) {}
    Handle& operator=(Handle&& other) noexcept {
        if (this!=&other) {
            if (handle_) CloseHandle(handle_);
            handle_=std::exchange(other.handle_,nullptr);
        }
        return *this;
    }
    Handle(const Handle&)=delete;
    Handle& operator=(const Handle&)=delete;
    ~Handle() { if(handle_) CloseHandle(handle_); }
    HANDLE get() const noexcept {return handle_;}
};

struct Provision { Handle timer,stop; DWORD error=ERROR_SUCCESS; };
using Factory=Provision(*)();
inline Provision make_private_pair() {
    Provision result;
    result.timer=Handle(CreateWaitableTimerExW(nullptr,nullptr,CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                             TIMER_MODIFY_STATE|SYNCHRONIZE));
    if (!result.timer.get()) {
        result.error=GetLastError();
        return result;
    }
    result.stop=Handle(CreateEventW(nullptr,TRUE,FALSE,nullptr));
    if (!result.stop.get()) result.error=GetLastError();
    return result;
}

enum class WaitKind { Cv, HighResolution };
struct NoHook { void operator()(DWORD) const noexcept {} };

class Waiter {
    std::condition_variable cv_;
    Provision private_;
    WaitKind mode_=WaitKind::Cv;
    DWORD fallback_=ERROR_SUCCESS;
public:
    explicit Waiter(WaitKind requested=WaitKind::Cv, Factory factory=make_private_pair) {
        if (requested==WaitKind::Cv) return;
        auto probed=factory();
        if (probed.error==ERROR_NOT_SUPPORTED && !probed.timer.get() && !probed.stop.get()) {
            fallback_=probed.error; // Explicit and inspectable; no alternate timer.
            return;
        }
        if (probed.error || !probed.timer.get() || !probed.stop.get())
            throw failure("create private clock waiter",probed.error ? probed.error : ERROR_INVALID_HANDLE);
        private_=std::move(probed);
        mode_=WaitKind::HighResolution;
    }
    WaitKind mode() const noexcept { return mode_; }
    DWORD fallback_reason() const noexcept { return fallback_; }

    // The caller must make its stop predicate true first while holding lock.
    void notify_stopped(const Lock& lock) {
        if (!lock.owns_lock()) throw std::logic_error("stop without shared mutex");
        if (mode_==WaitKind::Cv) {
            cv_.notify_all();
        } else if (!SetEvent(private_.stop.get())) {
            throw failure("notify private clock stop",GetLastError());
        }
    }

    // The old worker is already joined. Cancel does not reset a signaled
    // kernel timer; the next one-shot arm reestablishes its state.
    void reset_after_join() {
        if (mode_==WaitKind::Cv) return;
        if (!CancelWaitableTimer(private_.timer.get()))
            throw failure("cancel private clock timer",GetLastError());
        if (!ResetEvent(private_.stop.get()))
            throw failure("reset private clock stop",GetLastError());
    }

    template<class Stop,class WakeHook=NoHook>
    bool wait_until(Lock& lock,Clock::time_point deadline,Stop stopped,WakeHook after_kernel={}) {
        if (!lock.owns_lock()) throw std::logic_error("wait without shared mutex");
        if (mode_==WaitKind::Cv) return cv_.wait_until(lock,deadline,stopped);
        while (!stopped()) {
            const auto rel=relative_100ns(deadline.time_since_epoch().count(),Clock::now().time_since_epoch().count());
            if (!rel) return false;
            LARGE_INTEGER due{};
            due.QuadPart=*rel;
            if (!SetWaitableTimer(private_.timer.get(),&due,0,nullptr,nullptr,FALSE))
                throw failure("arm private clock timer",GetLastError());
            const HANDLE handles[]{private_.stop.get(),private_.timer.get()};
            lock.unlock();
            const auto result=WaitForMultipleObjects(2,handles,FALSE,4'000);
            const auto error=result==WAIT_FAILED ? GetLastError() : ERROR_SUCCESS;
            std::exception_ptr hook_error;
            try { after_kernel(result); }
            catch (...) { hook_error=std::current_exception(); }
            lock.lock();
            if (result==WAIT_FAILED) throw failure("wait private clock timer",error);
            if (hook_error) std::rethrow_exception(hook_error);
            if (stopped()) return true;
            if (result!=WAIT_OBJECT_0+1) throw std::runtime_error("private clock wait timed out or stop predicate false");
            // Both a capped arm and an early timer signal may precede the true deadline.
        }
        return true;
    }
};
} // namespace owned_audio_timer
