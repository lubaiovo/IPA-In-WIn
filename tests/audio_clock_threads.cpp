// Real private mutex/condition_variable/worker, entirely synthetic audio clock values.
#include "audio_clock.h"

#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <stdexcept>
#include <thread>

namespace {
using namespace ipa::audio_clock_detail;
using Ns = std::chrono::nanoseconds;
static_assert(std::is_same_v<Steady::duration, Ns>);
constexpr unsigned kFrames = 16'384, kRate = 48'000, kRounds = 24;
constexpr auto kFirst = Ns{341'333'334}, kSecond = Ns{682'666'667};
constexpr auto kEightHours = Ns{28'800'000'000'000};
constexpr uint64_t kRoundTicks = 8'192'000, kEightHourTicks = 691'200'000'000, kEightHourSamples = 1'382'400'000;
constexpr uint64_t kHalRead = 53, kHalWritten = 97, kSeed = 42;
constexpr auto kGuard = std::chrono::seconds(5);

void require(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

struct Fixture {
    std::mutex mutex;
    std::condition_variable changed;
    std::thread worker;
    EngineStatus status{};
    Epoch epoch{};
    Steady::time_point synthetic_now{}, deadline{};
    unsigned turns = 0, waits = 0, clock_reads = 0, page_reads = 0, resets = 0;
    bool running = false, finished = false, guard_hit = false, worker_error = false;

    Fixture() {
        status.seed.store(kSeed);
        status.hal_read.store(kHalRead);
        status.hal_written.store(kHalWritten);
    }

    ~Fixture() {
        if (!worker.joinable()) return;
        {
            std::lock_guard hold(mutex);
            stop_locked();
        }
        worker.join();
    }

    void start_locked(Epoch next) {
        require(!running && !worker.joinable(), "fixture tried to overlap starts");
        turns = waits = clock_reads = page_reads = 0;
        finished = guard_hit = worker_error = false;
        synthetic_now = next.steady;
        const auto launched = try_start_locked(status,epoch,running,next,[&] {
            worker = std::thread([&] {
                std::unique_lock hold(mutex);
                unsigned consumed = 0;
                try {
                    run_wraps_locked<kFrames,kRate>(running,epoch,[&]() -> EngineStatus& {
                        ++page_reads;
                        return status;
                    },[&](Steady::time_point expected) {
                        deadline = expected;
                        ++waits;
                        changed.notify_all();
                        if (!changed.wait_for(hold,kGuard,[&] { return !running || turns != consumed; })) {
                            guard_hit = true;
                            running = false;
                            return true;
                        }
                        consumed = turns;
                        return !running;
                    },[&] { ++clock_reads; return synthetic_now; });
                } catch (...) {
                    worker_error = true;
                }
                finished = true;
                changed.notify_all();
            });
        },[&]() noexcept { ++resets; });
        require(launched == LaunchResult::Started && running, "ordinary fixture start failed");
    }

    void wait_exact(std::unique_lock<std::mutex>& hold, unsigned count, Steady::time_point expected) {
        const bool caught = changed.wait_for(hold,kGuard,[&] {
            return waits >= count || finished || guard_hit;
        });
        require(caught && waits == count && !finished && !guard_hit && !worker_error &&
                deadline == expected, "private worker could not wait at exact synthetic boundary");
    }

    void tick_locked(Steady::time_point value) {
        synthetic_now = value;
        ++turns;
        changed.notify_all();
    }

    void stop_locked() {
        running = false;
        changed.notify_all();
    }

    void expect_state(uint64_t sample, uint64_t host, uint64_t seed) const {
        // We read under the same fixture lock or after join. This is not
        // an assertion of a generally atomic multi-field HAL snapshot.
        require(status.sample_time.load() == sample && status.host_time.load() == host &&
                status.seed.load() == seed && status.hal_read.load() == kHalRead &&
                status.hal_written.load() == kHalWritten, "audio clock fields changed out of contract");
    }
};

void cases() {
    Fixture f;
    uint64_t seed = kSeed;
    for (unsigned i = 0; i < kRounds; ++i) {
        const auto base = Steady::time_point{} + Ns{(i + 1) * 1'000'000};
        const uint64_t host = 1'000'000 + i * 10'000;
        {
            std::unique_lock hold(f.mutex);
            f.start_locked(Epoch{host,base});
            f.expect_state(0,host,++seed);
            // The actual thread cannot acquire the mutex before this stop.
            f.stop_locked();
        }
        f.worker.join();
        require(f.finished && !f.guard_hit && !f.worker_error && !f.page_reads && !f.waits &&
                !f.clock_reads && f.resets == seed - kSeed, "stopped late worker did not return cleanly");
        f.expect_state(0,host,seed);

        const auto new_base = base + Ns{700};
        const uint64_t new_host = host + 91;
        {
            // Restart the same status and clock only after the previous worker is joined.
            std::unique_lock hold(f.mutex);
            f.start_locked(Epoch{new_host,new_base});
            f.expect_state(0,new_host,++seed);
            f.wait_exact(hold,1,new_base+kFirst);
            f.tick_locked(new_base+kFirst-Ns{1});
            f.wait_exact(hold,2,new_base+kFirst);
            f.expect_state(0,new_host,seed);
            f.tick_locked(new_base+kFirst);
            f.wait_exact(hold,3,new_base+kSecond);
            f.expect_state(kFrames,new_host+kRoundTicks,seed);
            f.tick_locked(new_base+kEightHours);
            f.wait_exact(hold,4,new_base+kEightHours+kFirst);
            f.expect_state(kEightHourSamples,new_host+kEightHourTicks,seed);
            // One queued tick and a stop become visible together. Stop must win.
            f.tick_locked(f.deadline);
            f.stop_locked();
        }
        f.worker.join();
        require(f.finished && !f.guard_hit && !f.worker_error && f.waits == 4 && f.page_reads == 1 &&
                f.clock_reads == 3 && f.resets == seed - kSeed, "queued tick won against stop or unexpected reads");
        f.expect_state(kEightHourSamples,new_host+kEightHourTicks,seed);
    }
}
} // namespace

int main() {
    try {
        cases();
        std::puts("audio-clock-thread-cpu: rounds=24 worker_joined=48 immediate_stop_no_reads=24 restarted=24");
        std::puts("audio-clock-thread-cpu: early_no_publish=24 exact_first_publish=24 catchup_84375=24 stopped_before_tick=24");
        std::puts("audio-clock-thread-cpu: guarded_wait_entries=96 fake_now_reads=72 preserved_hal=1 guard_timeouts=0 actual_audio_device=0");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr,"audio-clock-thread-cpu failed: %s\n",error.what());
        return 1;
    }
}
