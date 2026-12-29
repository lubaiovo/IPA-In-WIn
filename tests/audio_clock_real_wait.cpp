// Real monotonic-time condition-variable smoke test, no audio adapter or physical audio.
#include "audio_clock.h"

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <stdexcept>
#include <thread>

namespace {
using namespace ipa::audio_clock_detail;
using Ns = std::chrono::nanoseconds;
using Time = Steady::time_point;
static_assert(std::is_same_v<Steady::duration,Ns> && Steady::is_steady);
constexpr int64_t kThreeWrapNs = 1'024'000'000;
constexpr uint64_t kFrames = 16'384, kRate = 48'000, kWrapTicks = 8'192'000, kHost = 3'000'000;
constexpr auto kWatchdog = std::chrono::seconds(6);
constexpr uint64_t kHalRead = 17, kHalWrite = 41;

void require(bool ok,const char* error) {
    if (!ok) throw std::runtime_error(error);
}

struct Step {
    Time entered{}, deadline{}, woke{}, read_now{};
    uint64_t before_samples=0, before_host=0;
    bool stopped=false, sampled=false;
};

struct Test {
    std::mutex mutex;
    std::condition_variable timer, observed;
    std::thread worker;
    EngineStatus state{};
    Epoch epoch{};
    std::array<Step,16> steps{};
    std::size_t seen=0, clock_reads=0, due_reads=0, page_reads=0, resets=0;
    bool running=false, finished=false, overflow=false, worker_error=false, notified=false;

    Test() {
        state.seed.store(2);
        state.hal_read.store(kHalRead);
        state.hal_written.store(kHalWrite);
    }
    ~Test() {
        if (!worker.joinable()) return;
        {
            std::lock_guard hold(mutex);
            running=false;
            timer.notify_all();
        }
        worker.join();
    }

    void start() {
        std::lock_guard hold(mutex);
        const auto result=try_start_locked(state,epoch,running,Epoch{kHost,Steady::now()},[&] {
            worker=std::thread([&] {
                std::unique_lock lock(mutex);
                try {
                    run_wraps_locked<kFrames,kRate>(running,epoch,[&]() -> EngineStatus& {
                        ++page_reads;
                        return state;
                    },[&](Time deadline) {
                        if (seen==steps.size()) {
                            overflow=true;
                            return true;
                        }
                        auto& row=steps[seen++];
                        row.entered=Steady::now();
                        row.deadline=deadline;
                        row.before_samples=state.sample_time.load();
                        row.before_host=state.host_time.load();
                        observed.notify_all();
                        row.stopped=timer.wait_until(lock,deadline,[&]{return !running;});
                        row.woke=Steady::now();
                        return row.stopped;
                    },[&] {
                        ++clock_reads;
                        auto& last=steps[seen-1];
                        last.sampled=true;
                        last.read_now=Steady::now();
                        if (last.read_now>=last.deadline) ++due_reads;
                        return last.read_now;
                    });
                } catch (...) {
                    worker_error=true;
                }
                finished=true;
                observed.notify_all();
            });
        },[&]() noexcept { ++resets; });
        require(result==LaunchResult::Started && running && resets==1,"private monotonic worker did not start");
    }

    void controller() {
        start();
        {
            std::unique_lock lock(mutex);
            for (std::size_t wanted=1;;wanted=seen+1) {
                const bool woke=observed.wait_for(lock,kWatchdog,[&]{return seen>=wanted || finished;});
                require(woke && seen>=wanted && !finished && !worker_error,"private timed clock did not advance");
                if (!notified && Steady::now()<steps[seen-1].deadline) {
                    notified=true;
                    timer.notify_all(); // Predicate remains false; a notify is not a due frame.
                }
                // Reacquiring the lock after the next wait also witnesses the
                // previous eligible read's publication. Early reads don't count.
                if (notified && due_reads>=2) break;
            }
            running=false;
            timer.notify_all(); // The real wait must return stop without another Now read.
        }
        worker.join();
    }

    void check() const {
        require(finished && !worker_error && !overflow && !running && notified &&
                resets==1 && page_reads==1 && seen>=3 && seen<=steps.size(),
                "private condition-variable, notification or teardown mismatch");
        uint64_t wrap=0, catchup_skipped=0;
        std::size_t stop_waits=0, early_returns=0, published=0;
        int64_t max_lateness_ns=0;
        for (std::size_t i=0;i<seen;++i) {
            const auto row=steps[i];
            // Independently invert 1,024,000,000/3 ns per 16,384 frames.
            const auto until=Ns{(static_cast<int64_t>(wrap+1)*kThreeWrapNs+2)/3};
            require(row.deadline==epoch.steady+until && row.woke>=row.entered &&
                    row.before_samples==wrap*kFrames && row.before_host==kHost+wrap*kWrapTicks,
                    "real wait timestamp or previously published stamp out of phase");
            if (row.stopped) {
                ++stop_waits;
                require(!row.sampled && i+1==seen,"real stop did not terminate before clock sample");
                continue;
            }
            require(row.sampled && row.read_now>=row.woke,"real monotonic now not sampled after wait");
            if (row.read_now<row.deadline) {
                ++early_returns; // Later row must still see the same stamp/deadline.
                continue;
            }
            const auto elapsed=(row.read_now-epoch.steady).count();
            require(elapsed>=0 && elapsed<=std::chrono::duration_cast<Ns>(std::chrono::seconds(60)).count(),
                    "test runtime beyond arithmetic/observation bound");
            const auto due=static_cast<uint64_t>(3*elapsed/kThreeWrapNs);
            require(due>wrap,"real clock published a non-advancing wrap");
            catchup_skipped+=due-wrap-1;
            wrap=due;
            max_lateness_ns=std::max(max_lateness_ns,(row.read_now-row.deadline).count());
            ++published;
        }
        require(stop_waits==1 && published>=2 && published==due_reads && clock_reads==seen-stop_waits &&
                state.sample_time.load()==wrap*kFrames && state.host_time.load()==kHost+wrap*kWrapTicks &&
                state.seed.load()==3 && state.hal_read.load()==kHalRead && state.hal_written.load()==kHalWrite,
                "real clock final sample, stop or HAL state mismatch");
        std::printf("audio-clock-real: wait_calls=%zu clock_reads=%zu publications=%zu stop_waits=%zu notify_before_deadline=%d\n",
                    seen,clock_reads,published,stop_waits,notified);
        std::printf("audio-clock-real: discarded_early=%zu real_lateness_ns_max=%lld observed_last_wrap=%llu skipped_wraps=%llu\n",
                    early_returns,static_cast<long long>(max_lateness_ns),static_cast<unsigned long long>(wrap),
                    static_cast<unsigned long long>(catchup_skipped));
        std::puts("audio-clock-real: rational_deadlines_exact=1 phase_consistent=1 seed_hal_ok=1 no_device=1");
    }
};
} // namespace

int main() {
    try {
        Test test;
        test.controller();
        test.check();
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr,"audio-clock-real failed: %s\n",error.what());
        return 1;
    }
}
