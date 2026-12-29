// Real private Windows timers only. No device, renderer, system setting or playback.
#include <windows.h>
#include "audio_clock.h"
#include "owned_audio_timer_relative.h"

#include <array>
#include <atomic>
#include <cstdio>
#include <exception>
#include <mutex>
#include <semaphore>
#include <stdexcept>
#include <string>
#include <thread>

namespace {
using namespace ipa::audio_clock_detail;
using Ns=std::chrono::nanoseconds;
using Time=Steady::time_point;
static_assert(std::is_same_v<Steady::duration,Ns> && Steady::is_steady);
constexpr DWORD guard_ms=4'000;
constexpr auto guard_time=std::chrono::seconds(5);
constexpr uint64_t kFrames=16'384, kRate=48'000, kHost=81'500;
constexpr Ns kFirst{341'333'334};
constexpr unsigned kRaces=6;

void require(bool ok,const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}
std::runtime_error win(const char* label,DWORD number) {
    return std::runtime_error(std::string(label)+" Windows error "+std::to_string(number));
}
struct Handle {
    explicit Handle(HANDLE h) : h(h) {}
    ~Handle() { if (h) CloseHandle(h); }
    Handle(const Handle&)=delete;
    Handle& operator=(const Handle&)=delete;
    HANDLE h;
};
HANDLE timer(bool manual) {
    const DWORD flags=CREATE_WAITABLE_TIMER_HIGH_RESOLUTION|(manual ? CREATE_WAITABLE_TIMER_MANUAL_RESET : 0);
    const auto h=CreateWaitableTimerExW(nullptr,nullptr,flags,SYNCHRONIZE|TIMER_MODIFY_STATE);
    if (!h) throw win("private high-resolution timer unavailable; no fallback",GetLastError());
    return h;
}
HANDLE event() {
    const auto h=CreateEventW(nullptr,TRUE,FALSE,nullptr);
    if (!h) throw win("private stop event",GetLastError());
    return h;
}
void arm(HANDLE timer,int64_t relative) {
    require(relative<0,"nonnegative private timer interval");
    LARGE_INTEGER due{};
    due.QuadPart=relative;
    if (!SetWaitableTimer(timer,&due,0,nullptr,nullptr,FALSE)) throw win("private one-shot arm",GetLastError());
}
void signal(HANDLE stop) {
    if (!SetEvent(stop)) throw win("signal private stop",GetLastError());
}

void conversion_cases() {
    constexpr auto hi=(std::numeric_limits<int64_t>::max)(), lo=(std::numeric_limits<int64_t>::min)();
    struct Case {int64_t deadline,now,expected;};
    constexpr std::array<Case,14> cases{{
        {0,0,0}, {-9,-8,0}, {lo,hi,0}, {1,0,-1}, {99,0,-1}, {100,0,-1}, {101,0,-2},
        {-1,-102,-2}, {50,-51,-2}, {hi,hi-1,-1},
        {999'999'999,0,-10'000'000}, {1'000'000'000,0,-10'000'000},
        {1'000'000'001,0,-10'000'000}, {hi,lo,-10'000'000},
    }};
    for (const auto& test:cases) {
        const auto due=owned_audio_timer::relative_100ns(test.deadline,test.now);
        require(test.expected ? (due && *due==test.expected) : !due,"private relative conversion edge mismatch");
    }
}

void both_ready() {
    // Unlike the automatic timer in the candidate, manual reset here makes a
    // preliminary observation preserve the timer signal for wait-any(0).
    Handle t(timer(true)), s(event());
    arm(t.h,-10'000);
    require(WaitForSingleObject(t.h,guard_ms)==WAIT_OBJECT_0,"private manual timer did not signal");
    require(WaitForSingleObject(s.h,0)==WAIT_TIMEOUT,"new stop event not initially quiet");
    signal(s.h);
    const HANDLE handles[]{s.h,t.h};
    require(WaitForMultipleObjects(2,handles,FALSE,0)==WAIT_OBJECT_0,"stop did not win an actual both-ready wait");
    const HANDLE reverse[]{t.h,s.h};
    require(WaitForMultipleObjects(2,reverse,FALSE,0)==WAIT_OBJECT_0,"timer at index zero did not win reverse both-ready wait");
    require(WaitForSingleObject(t.h,0)==WAIT_OBJECT_0 && WaitForSingleObject(s.h,0)==WAIT_OBJECT_0,
            "both manual signals did not remain observable");
    if (!CancelWaitableTimer(t.h)) throw win("cancel observed private timer",GetLastError());
}

struct Race {
    Handle t{timer(false)},s{event()};
    std::mutex mutex;
    std::binary_semaphore arrived{0}, permit{0};
    std::atomic_bool permit_sent{false};
    std::thread worker;
    EngineStatus state{};
    Epoch epoch{};
    std::exception_ptr error;
    DWORD kernel=WAIT_FAILED;
    unsigned waits=0, arms=0, page_reads=0, product_now_reads=0, resets=0;
    bool running=false, kernel_witness=false, stopped_under_lock=false, done=false;

    Race() {
        state.seed.store(22);
        state.hal_read.store(14);
        state.hal_written.store(71);
    }
    ~Race() {
        if (!worker.joinable()) return;
        {
            std::lock_guard lock(mutex);
            running=false;
            SetEvent(s.h);
        }
        release_worker();
        worker.join();
    }

    void release_worker() {
        if (!permit_sent.exchange(true)) permit.release();
    }

    void worker_body() {
        bool announced=false;
        try {
            std::unique_lock lock(mutex);
            run_wraps_locked<kFrames,kRate>(running,epoch,[&]() -> EngineStatus& {
                ++page_reads;
                return state;
            },[&](Time deadline) {
                require(++waits==1 && deadline==epoch.steady+kFirst,"first witnessed wait or phase mismatch");
                const auto rel=owned_audio_timer::relative_100ns(deadline.time_since_epoch().count(),
                                                                 Steady::now().time_since_epoch().count());
                require(rel && *rel>=-3'413'334,"genuine first-wrap relative arm was not witnessed");
                arm(t.h,*rel);
                ++arms;
                const HANDLE handles[]{s.h,t.h};
                lock.unlock();
                kernel=WaitForMultipleObjects(2,handles,FALSE,guard_ms);
                const auto wait_error=kernel==WAIT_FAILED ? GetLastError() : ERROR_SUCCESS;
                // Gate exactly here: actual kernel result is visible, but this
                // thread cannot reacquire the publication mutex yet.
                announced=true;
                arrived.release();
                const bool may_relock=permit.try_acquire_for(guard_time);
                lock.lock();
                require(may_relock,"controller did not release the post-wake gate");
                if (kernel==WAIT_FAILED) throw win("private race wait",wait_error);
                require(kernel==WAIT_OBJECT_0+1,"controlled kernel wake was not timer index");
                stopped_under_lock=!running;
                return stopped_under_lock;
            },[&] { ++product_now_reads; return Steady::now(); });
            done=true;
        } catch (...) {
            error=std::current_exception();
        }
        if (!announced) arrived.release();
    }

    void run() {
        {
            std::lock_guard lock(mutex);
            const auto launched=try_start_locked(state,epoch,running,Epoch{kHost,Steady::now()},[&] {
                worker=std::thread([this]{worker_body();});
            },[&]() noexcept {++resets;});
            require(launched==LaunchResult::Started,"private race worker could not launch");
        }
        const bool got=arrived.try_acquire_for(guard_time);
        if (got && kernel==WAIT_OBJECT_0+1) kernel_witness=true;
        {
            std::lock_guard lock(mutex);
            if (kernel_witness) {
                require(running && WaitForSingleObject(s.h,0)==WAIT_TIMEOUT &&
                        state.sample_time.load()==0 && state.host_time.load()==kHost,
                        "stop was set or publication changed before controller won the lock");
            }
            running=false;
            signal(s.h);
        }
        release_worker();
        worker.join();
        if (error) std::rethrow_exception(error);
        require(got && kernel_witness && stopped_under_lock && done && waits==1 && arms==1 &&
                resets==1 && page_reads==1 && product_now_reads==0 &&
                state.sample_time.load()==0 && state.host_time.load()==kHost && state.seed.load()==23 &&
                state.hal_read.load()==14 && state.hal_written.load()==71,
                "post-kernel stop did not prevent clock read/publication");
    }
};
} // namespace

int main() {
    try {
        conversion_cases();
        both_ready();
        for (unsigned i=0;i<kRaces;++i) {
            Race test;
            test.run();
        }
        std::puts("audio-timer-stop: arithmetic_cases=14 actual_both_ready=1 both_ready_orders=2 index_zero_wins=2");
        std::puts("audio-timer-stop: kernel_timer_won=6 controller_stop_before_relock=6 phase_waits=6 actual_threads_joined=6");
        std::puts("audio-timer-stop: helper_now_after_stop=0 state_publications_after_stop=0 host_seed_hal_unchanged=1 global_setting=0 device=0");
        return 0;
    } catch(const std::exception& error) {
        std::fprintf(stderr,"audio-timer-stop failed: %s\n",error.what());
        return 1;
    }
}
