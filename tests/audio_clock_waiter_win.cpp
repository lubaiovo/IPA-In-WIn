// Exact reusable private waiter under real CPU threads; no audio/drivers/devices.
#include "audio_clock.h"
#include "owned_audio_clock_wait_win.h"

#include <atomic>
#include <cstdio>
#include <semaphore>
#include <string_view>
#include <thread>

namespace {
using namespace ipa::audio_clock_detail;
using owned_audio_timer::Lock;
using owned_audio_timer::Provision;
using owned_audio_timer::Waiter;
using owned_audio_timer::WaitKind;
using Ns=std::chrono::nanoseconds;
using Time=Steady::time_point;
constexpr uint64_t kFrames=16'384,kRate=48'000,kStep=8'192'000;
constexpr int64_t kThreeWrapNs=1'024'000'000;
constexpr auto guard=std::chrono::seconds(5);

void require(bool ok,const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

unsigned factory_calls=0;
Provision unsupported() {
    ++factory_calls;
    Provision p;
    p.error=ERROR_NOT_SUPPORTED;
    return p;
}
HANDLE staged_partial=nullptr;
Provision unusable() {
    Provision p;
    staged_partial=CreateWaitableTimerExW(nullptr,nullptr,CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,TIMER_MODIFY_STATE|SYNCHRONIZE);
    if(!staged_partial) throw owned_audio_timer::failure("create owned partial-construction timer",GetLastError());
    p.timer=owned_audio_timer::Handle(staged_partial);
    p.error=ERROR_NOT_ENOUGH_MEMORY; // Inject failure before acquiring the second object.
    return p;
}

enum class Scenario {Timed, Race, HookFailure};

class Cycle {
    Waiter& adapter_;
    const uint64_t host_;
    const Scenario test_;
    std::mutex mutex_;
    std::condition_variable observer_;
    std::thread worker_;
    std::binary_semaphore kernel_ready_{0}, proceed_{0};
    std::atomic_bool release_once_{false};
    EngineStatus sample_{};
    Epoch epoch_{};
    std::exception_ptr failure_;
    uint64_t published_wrap_=0;
    unsigned now_reads_=0,page_reads_=0,waits_=0,positive_=0,early_=0,resets_=0,kernel_proof_=0;
    bool running_=false, ready_to_stop_=false, done_=false, active_error_preserved_=false;
    Time goal_{};

    void permit() {
        if (!release_once_.exchange(true)) proceed_.release();
    }

    void worker_body() {
        Lock lock(mutex_);
        bool announced=false;
        Time deadline{};
        try {
            run_wraps_locked<kFrames,kRate>(running_,epoch_,[&]() -> EngineStatus& {
                ++page_reads_;
                return sample_;
            },[&](Time due) {
                ++waits_;
                require(sample_.sample_time.load()==published_wrap_*kFrames &&
                        sample_.host_time.load()==host_+published_wrap_*kStep,"unexpected published phase");
                require(published_wrap_<200,"private phase observation too long");
                const auto offset=Ns{(static_cast<int64_t>(published_wrap_+1)*kThreeWrapNs+2)/3};
                require(due==epoch_.steady+offset,"next deadline not anchored to this worker epoch");
                deadline=due;
                if (test_==Scenario::Timed && positive_) {
                    // Observe a real next wait after the stamp, but use a private
                    // far terminal deadline to leave headroom for stop handshake.
                    goal_=Steady::now()+std::chrono::seconds(3);
                    ready_to_stop_=true;
                    observer_.notify_all();
                    require(adapter_.wait_until(lock,goal_,[&]{return !running_;}),"terminal did not honor stop");
                    return true;
                }
                return adapter_.wait_until(lock,due,[&]{return !running_;},[&](DWORD code) {
                    if (test_==Scenario::Timed) {
                        if (code==WAIT_OBJECT_0+1) ++kernel_proof_;
                        return;
                    }
                    require(code==WAIT_OBJECT_0+1,"test hook did not witness a real timer result");
                    ++kernel_proof_;
                    if (test_==Scenario::HookFailure) throw std::runtime_error("owned post-wake hook failure");
                    require(!announced,"unexpected multiple kernel wakes");
                    announced=true;
                    kernel_ready_.release(); // before adapter reacquires the shared mutex
                    require(proceed_.try_acquire_for(guard),"controller missed controlled kernel turn");
                });
            },[&] {
                ++now_reads_;
                const auto now=Steady::now();
                if (now<deadline) {
                    ++early_;
                    return now;
                }
                require(test_==Scenario::Timed,"controlled negative lane called helper Now");
                const auto elapsed=(now-epoch_.steady).count();
                require(elapsed>0&&elapsed<30'000'000'000,"real phase arithmetic outside fixture band");
                published_wrap_=static_cast<uint64_t>(3*elapsed/kThreeWrapNs);
                require(published_wrap_>=1,"nonpositive actual wrap");
                ++positive_;
                return now;
            });
        } catch (...) {
            try { throw; }
            catch(const std::runtime_error& err) {
                if (test_==Scenario::HookFailure && lock.owns_lock() &&
                    std::string_view(err.what())=="owned post-wake hook failure") active_error_preserved_=true;
                else failure_=std::current_exception();
            } catch (...) { failure_=std::current_exception(); }
        }
        done_=true;
        observer_.notify_all();
        if(test_==Scenario::Race && !announced) kernel_ready_.release();
    }

public:
    Cycle(Waiter& adapter,uint64_t host,Scenario test) : adapter_(adapter),host_(host),test_(test) {
        sample_.seed.store(45);
        sample_.hal_read.store(21);
        sample_.hal_written.store(64);
    }

    ~Cycle() {
        if (!worker_.joinable()) return;
        try {
            Lock lock(mutex_);
            running_=false;
            adapter_.notify_stopped(lock);
        } catch (...) {}
        permit();
        worker_.join();
    }

    void run() {
        {
            Lock lock(mutex_);
            const auto result=try_start_locked(sample_,epoch_,running_,Epoch{host_,Steady::now()},[&] {
                worker_=std::thread([this]{worker_body();});
            },[&]() noexcept{++resets_;});
            require(result==LaunchResult::Started && sample_.sample_time.load()==0 &&
                    sample_.host_time.load()==host_ && sample_.seed.load()==46,"startup state wrong");
        }
        if (test_==Scenario::Race) {
            require(kernel_ready_.try_acquire_for(guard),"exact adapter did not reach kernel stop witness");
            Lock lock(mutex_);
            require(!done_ && running_ && kernel_proof_==1 && now_reads_==0,"pre-stop witness inconsistent");
            running_=false;
            adapter_.notify_stopped(lock);
            lock.unlock();
            permit();
        } else {
            Lock lock(mutex_);
            const bool heard=observer_.wait_for(lock,guard,[&]{return done_||ready_to_stop_;});
            require(heard,"private adapter timeout");
            if(test_==Scenario::Timed) {
                require(!done_ && ready_to_stop_ && Steady::now()<goal_,"timed case not pending at stop");
            } else {
                require(done_,"post-wake exception did not terminate");
            }
            running_=false;
            adapter_.notify_stopped(lock);
        }
        worker_.join();
        if(failure_) std::rethrow_exception(failure_);
        require(done_&&resets_==1&&page_reads_==1&&now_reads_==positive_+early_ &&
                sample_.sample_time.load()==published_wrap_*kFrames &&
                sample_.host_time.load()==host_+published_wrap_*kStep &&
                sample_.seed.load()==46&&sample_.hal_read.load()==21&&sample_.hal_written.load()==64,
                "adapter phase, fields or teardown mismatch");
        switch(test_) {
        case Scenario::Timed:
            require(positive_==1&&waits_>=2&&(adapter_.mode()==WaitKind::HighResolution ? kernel_proof_>=1 : kernel_proof_==0),
                    "ordinary timed case missing exact wait or native mode witness");
            break;
        case Scenario::Race: require(!now_reads_&&!published_wrap_&&waits_==1,"race published after stop");break;
        case Scenario::HookFailure:
            require(!now_reads_&&!published_wrap_&&waits_==1&&kernel_proof_==1&&active_error_preserved_&&
                    adapter_.mode()==WaitKind::HighResolution,"hook failure did not preserve active mode and lock");
            break;
        }
    }
};

void twice(Waiter& waiter,uint64_t start) {
    Cycle first(waiter,start,Scenario::Timed);
    first.run();
    waiter.reset_after_join();
    Cycle next(waiter,start+2'000'001,Scenario::Timed);
    next.run();
    waiter.reset_after_join();
}
} // namespace

int main() {
    try {
        Waiter normal(WaitKind::Cv,unsupported);
        require(normal.mode()==WaitKind::Cv&&!normal.fallback_reason()&&!factory_calls,"default tried to create a timer");
        twice(normal,90'000);
        Waiter unavailable(WaitKind::HighResolution,unsupported);
        require(unavailable.mode()==WaitKind::Cv&&unavailable.fallback_reason()==ERROR_NOT_SUPPORTED&&factory_calls==1,
                "explicit unsupported mode didn't keep its reason");
        twice(unavailable,300'000);
        bool thrown=false;
        try { Waiter rejected(WaitKind::HighResolution,unusable); }
        catch(const std::runtime_error& err) {
            thrown=std::string_view(err.what())=="create private clock waiter Windows error 8";
        }
        DWORD handle_info=0;
        const BOOL still_open=staged_partial ? GetHandleInformation(staged_partial,&handle_info) : TRUE;
        const DWORD close_result=still_open ? ERROR_SUCCESS : GetLastError();
        require(thrown && !still_open && close_result==ERROR_INVALID_HANDLE,
                "partial resource error fell back or its owned handle survived");
        Waiter native(WaitKind::HighResolution);
        require(native.mode()==WaitKind::HighResolution&&!native.fallback_reason(),"actual high-resolution mode unavailable");
        twice(native,920'000);
        Cycle race(native,1'500'000,Scenario::Race);
        race.run();
        native.reset_after_join();
        Cycle failure(native,1'900'000,Scenario::HookFailure);
        failure.run();
        native.reset_after_join();
        std::puts("audio-clock-waiter: default_cv_runs=2 default_factory_calls=0 unavailable_cv_runs=2 unavailable_code=50 resource_error_reported=1 partial_timer_closed=1");
        std::puts("audio-clock-waiter: actual_highres_runs=2 same_pair_reused_after_join=1 kernel_stop_witness=1 active_hook_error_preserved=1 workers_joined=8");
        std::puts("audio-clock-waiter: phase_exact=1 failed_cases_helper_reads=0 seed_hal_unchanged=1 product_wiring=0 audio_device=0");
        return 0;
    } catch(const std::exception& err) {
        std::fprintf(stderr,"audio-clock-waiter failed: %s\n",err.what());
        return 1;
    }
}
