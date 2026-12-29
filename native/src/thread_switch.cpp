#include "guest_process.h"
#ifdef _WIN32
#include <windows.h>
#include <avrt.h>
#include "host_schedule.h"
#endif

namespace ipa {
#ifdef _WIN32
namespace {
// The Windows task handle is local to its registered thread, including
// during process shutdown when guest thread objects can be destroyed elsewhere.
struct MultimediaRegistration {
    HANDLE handle = nullptr;
    ~MultimediaRegistration() { if (handle) AvRevertMmThreadCharacteristics(handle); }
};
thread_local MultimediaRegistration multimedia;
constexpr const wchar_t* multimedia_task = L"Pro Audio";
}
#endif
// Windows MMCSS schedules a registered host thread in its high-priority
// multimedia band and reserves processor time for other applications.
// Registration and reversion both belong to the calling host thread.
int GuestThread::set_time_constraint(GuestThread& caller, std::optional<TimeConstraint> policy) {
    if (!time_constraint && !policy) return 0;
    if (this != &caller) return 46; // KERN_NOT_SUPPORTED: cross-thread MMCSS registration
#ifdef _WIN32
    if (policy && !multimedia.handle) {
        DWORD task_index = 0;
        host_schedule->multimedia(true);
        multimedia.handle = AvSetMmThreadCharacteristicsW(multimedia_task, &task_index);
        if (!multimedia.handle) {
            host_schedule->multimedia(false);
            return 5; // KERN_FAILURE
        }
    } else if (!policy && multimedia.handle) {
        if (!AvRevertMmThreadCharacteristics(multimedia.handle)) return 5;
        multimedia.handle = nullptr;
        host_schedule->multimedia(false);
    }
    time_constraint = policy;
    return 0;
#else
    return 46;
#endif
}

#ifdef _WIN32
namespace {
struct RestorePriority {
    HANDLE thread;
    int previous;
};
void CALLBACK restore_priority(PTP_CALLBACK_INSTANCE, void* data, PTP_TIMER) {
    const auto& state = *static_cast<RestorePriority*>(data);
    SetThreadPriority(state.thread, state.previous);
}
}
#endif

// xnu-10002.81.5 osfmk/kern/syscall_subr.c::thread_switch,
// thread_depress_ms and thread_switch_continue. For a null target this
// offers the current processor to another runnable thread. Priority
// depression ends on resumption or expiration, whichever comes first.
bool Kernel::scheduler_yield(Cpu& c, bool depress) {
#ifdef _WIN32
    // xnu-10002.81.5 syscall_sw.c #59/#60; syscall_subr.c swtch[_pri]:
    // no runnable competitor -> FALSE. After a yield, swtch_pri_continue
    // undepresses, then both continuations test scheduler eligibility again.
    // SwitchToThread reports exactly that: whether another thread was ready
    // for this processor and ran. This is a yield hint only.
    (void)depress;
    c.set_x(0, SwitchToThread() ? 1 : 0);
#else
    c.fault("swtch: host scheduler state unavailable",c.pc()-4,0);
#endif
    return true;
}

bool Kernel::thread_switch(Cpu& c) {
    const auto option = uint32_t(c.x(1)), milliseconds = uint32_t(c.x(2));
    if (option > 5) { c.set_x(0, 4); return true; } // KERN_INVALID_ARGUMENT
    // xnu-10002.81.5 syscall_subr.c thread_switch: the target is a
    // best-effort handoff hint. Even a stale, self, or non-thread name
    // proceeds to the yield path. Our guest threads run independently on
    // Windows; its ready queue cannot be dequeued by this guest. For
    // OSLOCK_DEPRESS every supported guest thread already uses the same
    // default I/O tier, with no throttle_lowpri_io wait to interrupt.
    constexpr uint32_t oslock_depress = 4; // mach/thread_switch.h
    if (option == 2 || option == 3) {
        // syscall_subr.c: SWITCH_OPTION_WAIT uses milliseconds.
        // DISPATCH_CONTENTION uses microseconds and THREAD_WAIT_NOREPORT.
        std::unique_lock lock(mutex_);
        auto duration = option == 2 ? std::chrono::milliseconds(milliseconds)
                                    : std::chrono::microseconds(milliseconds);
        // xnu-10002.81.5 syscall_subr.c: both waits are THREAD_ABORTSAFE.
        // thread_switch_continue returns KERN_SUCCESS even after an abort.
        cv_.wait_for(lock, duration, [&] { return c.proc.exiting || c.thread.safe_abort_pending(); });
        c.set_x(0, 0);
        return true;
    }
    if (option > 1 && option != oslock_depress) {
        c.fault("thread_switch target " + std::to_string(uint32_t(c.x(0))) +
                " option " + std::to_string(option) + " is not implemented", c.pc()-4, 0);
        return true;
    }
    if (!option) {
        std::this_thread::yield();
        c.set_x(0, 0);
        return true;
    }
#ifdef _WIN32
    // The scheduler and expiration callback must run while the guest kernel
    // lock is free. Keep an actual handle so the callback restores the caller.
    // A time-constraint thread is in the MMCSS band, whose priority
    // SetThreadPriority cannot restore. thread_depress_abstime lowers a
    // realtime thread too: leave MMCSS for the depression, rejoin after it.
    const bool mmcss = multimedia.handle != nullptr;
    c.thread.host_schedule->pause(true);
    const char* step = nullptr;
    if (mmcss) {
        if (AvRevertMmThreadCharacteristics(multimedia.handle)) multimedia.handle = nullptr;
        else step = "AvRevertMmThreadCharacteristics";
    }
    RestorePriority state{OpenThread(THREAD_SET_INFORMATION | THREAD_QUERY_INFORMATION,
                                     FALSE, GetCurrentThreadId()), 0};
    if (state.thread) state.previous = GetThreadPriority(state.thread);
    PTP_TIMER timer = milliseconds ? CreateThreadpoolTimer(restore_priority, &state, nullptr) : nullptr;
    if (!step) step = !state.thread ? "OpenThread" : state.previous == THREAD_PRIORITY_ERROR_RETURN ? "GetThreadPriority" :
                      milliseconds && !timer ? "CreateThreadpoolTimer" : nullptr;
    bool ok = !step && SetThreadPriority(state.thread, THREAD_PRIORITY_IDLE);
    if (!step && !ok) step = "SetThreadPriority(IDLE)";
    if (ok) {
        if (timer) {
            LARGE_INTEGER relative;
            relative.QuadPart = -int64_t(milliseconds) * 10000; // Win32 relative time, 100 ns
            FILETIME due{relative.LowPart, DWORD(relative.HighPart)};
            SetThreadpoolTimer(timer, &due, 0, 0);
        }
        SwitchToThread();
        ok = SetThreadPriority(state.thread, state.previous);
        if (!ok) step = "SetThreadPriority(restore)";
    }
    DWORD error = ok ? 0 : GetLastError();
    if (timer) {
        SetThreadpoolTimer(timer, nullptr, 0, 0);
        WaitForThreadpoolTimerCallbacks(timer, TRUE);
        CloseThreadpoolTimer(timer);
    }
    if (state.thread) CloseHandle(state.thread);
    if (ok && mmcss) {
        DWORD task_index = 0;
        multimedia.handle = AvSetMmThreadCharacteristicsW(multimedia_task, &task_index);
        if (!multimedia.handle) { ok = false; step = "AvSetMmThreadCharacteristics"; error = GetLastError(); }
    }
    c.thread.host_schedule->pause(false);
    if (ok) c.set_x(0, 0);
    else c.fault(std::string("thread_switch could not set or restore host scheduling priority: ") + step +
                 " failed, previous " + std::to_string(state.previous) + ", error " + std::to_string(error) +
                 (c.thread.time_constraint ? ", MMCSS thread" : ""), c.pc()-4, 0);
#else
    c.fault("thread_switch priority depression on this host", c.pc()-4, 0);
#endif
    return true;
}
}
