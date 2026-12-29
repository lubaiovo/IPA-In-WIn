#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <new>
#include <limits>
#include <system_error>
#include <type_traits>

namespace ipa::audio_clock_detail {

// The first three words of the mapped status page describe the clock.
// The last two are HAL-owned; starting or advancing the clock never writes them.
struct EngineStatus {
    std::atomic<uint64_t> sample_time, host_time, seed, hal_read, hal_written;
};
static_assert(std::is_standard_layout_v<EngineStatus>);
static_assert(std::is_trivially_destructible_v<EngineStatus>);
static_assert(std::is_nothrow_default_constructible_v<EngineStatus>);
static_assert(std::atomic<uint64_t>::is_always_lock_free);
static_assert(sizeof(EngineStatus) == 40 && offsetof(EngineStatus, sample_time) == 0 &&
              offsetof(EngineStatus, host_time) == 8 && offsetof(EngineStatus, seed) == 16 &&
              offsetof(EngineStatus, hal_read) == 24 && offsetof(EngineStatus, hal_written) == 32);

using Steady = std::chrono::steady_clock;
struct Epoch {
    uint64_t host_ticks = 0;
    Steady::time_point steady{};
};

inline uint64_t elapsed_ticks(Epoch epoch, uint64_t now) noexcept {
    return now > epoch.host_ticks ? now - epoch.host_ticks : 0;
}

enum class LaunchResult { Started, NoResources, NoMemory };

// Caller holds the device mutex and has checked !running. The launched worker
// must acquire that same mutex before accessing state. Only launch can fail;
// the epoch and seed belong to a successfully launched clock.
template<class Launch, class ResetCycles>
LaunchResult try_start_locked(EngineStatus& status, Epoch& epoch, bool& running,
                              Epoch candidate, Launch launch, ResetCycles reset) {
    static_assert(std::is_nothrow_invocable_v<ResetCycles&>);
    try {
        launch();
    } catch (const std::bad_alloc&) {
        return LaunchResult::NoMemory;
    } catch (const std::system_error&) {
        return LaunchResult::NoResources;
    }
    reset();
    epoch = candidate;
    status.sample_time.store(0, std::memory_order_relaxed);
    status.host_time.store(epoch.host_ticks, std::memory_order_release);
    status.seed.fetch_add(1, std::memory_order_release);
    running = true;
    return LaunchResult::Started;
}

// Caller owns the mutex. wait_stopped releases it only while waiting, and
// returns true if the current start was stopped. The caller serializes starts
// with stop/join; this routine does not manage concurrent device lifecycle.
struct SteadyNow {
    Steady::time_point operator()() const noexcept { return Steady::now(); }
};

// 24 MHz ticks are exactly 125/3 nanoseconds. Group three wraps
// rather than multiplying running nanoseconds by three or rounding each wrap.
template<unsigned Frames,unsigned Rate>
struct WrapTiming {
    static_assert(Frames>0 && Rate>0 && (uint64_t(Frames)*24'000'000)%Rate==0);
    static constexpr uint64_t host_ticks_per_wrap=(uint64_t(Frames)*24'000'000)/Rate;
    static constexpr uint64_t ns_for_three=host_ticks_per_wrap*125;
    static_assert(ns_for_three>=3 && ns_for_three/3<=uint64_t(std::chrono::nanoseconds::max().count())/2);
    static constexpr uint64_t local_ns(unsigned wrap) noexcept {
        return uint64_t(wrap)*(ns_for_three/3)+(uint64_t(wrap)*(ns_for_three%3)+2)/3;
    }
    static constexpr std::chrono::nanoseconds offset(uint64_t wrap) noexcept {
        const uint64_t tail=local_ns(unsigned(wrap%3)), groups=wrap/3;
        constexpr uint64_t ceiling=uint64_t(std::chrono::nanoseconds::max().count());
        if (groups>(ceiling-tail)/ns_for_three) return std::chrono::nanoseconds::max();
        return std::chrono::nanoseconds(groups*ns_for_three+tail);
    }
    static constexpr uint64_t due(std::chrono::nanoseconds elapsed) noexcept {
        if (elapsed.count()<0) return 0;
        const uint64_t count=uint64_t(elapsed.count());
        const uint64_t tail=count%ns_for_three;
        return (count/ns_for_three)*3+uint64_t(tail>=local_ns(1))+uint64_t(tail>=local_ns(2));
    }
};

template<unsigned Frames, unsigned Rate, class ReadStatus, class WaitStopped, class Now=SteadyNow>
void run_wraps_locked(bool running, Epoch epoch, ReadStatus read_status, WaitStopped wait_stopped, Now now={}) {
    if (!running) return; // A late worker after immediate stop must not touch the status page.
    auto& status = read_status();
    if constexpr (std::is_same_v<Steady::duration,std::chrono::nanoseconds>) {
        using Timing=WrapTiming<Frames,Rate>;
        for (uint64_t wrap=1;;) {
            const auto relative=Timing::offset(wrap);
            const auto last_epoch=Steady::time_point::max()-relative;
            if (epoch.steady>last_epoch ||
                (relative==std::chrono::nanoseconds::max() && Timing::due(relative)<wrap)) {
                // The next boundary is outside the monotonic time_point range.
                (void)wait_stopped(Steady::time_point::max());
                return;
            }
            const auto deadline=epoch.steady+relative;
            if (wait_stopped(deadline)) return;
            const auto current=now();
            if (current<deadline) continue;
            // Protect the elapsed representation if an epoch precedes zero
            // and a far-future current would exceed its signed range.
            const auto max_elapsed=std::chrono::nanoseconds::max();
            const auto elapsed=(epoch.steady<Steady::time_point{} &&
                                current>epoch.steady+max_elapsed)
                ? max_elapsed : current-epoch.steady;
            // Skip obsolete publications without moving the exact phase from epoch.
            wrap=Timing::due(elapsed);
            status.sample_time.store(wrap * Frames, std::memory_order_relaxed);
            status.host_time.store(epoch.host_ticks + wrap * Timing::host_ticks_per_wrap, std::memory_order_release);
            ++wrap;
        }
    } else {
        // Other steady-clock representations retain their original schedule.
        constexpr uint64_t ticks = uint64_t(Frames) * 24'000'000;
        static_assert(Frames > 0 && Rate > 0 && ticks % Rate == 0);
        constexpr auto period = std::chrono::nanoseconds{uint64_t(Frames) * 1'000'000'000 / Rate};
        static_assert(period.count() > 0);
        for (int64_t wrap=1;;) {
            const auto deadline=epoch.steady+period*wrap;
            if (wait_stopped(deadline)) return;
            const auto current=now();
            if (current<deadline) continue;
            // Only the newest stamp is observable as a destination, not a queue.
            // Skip obsolete publications without moving the original epoch.
            wrap+=(current-deadline)/period;
            status.sample_time.store(uint64_t(wrap) * Frames, std::memory_order_relaxed);
            status.host_time.store(epoch.host_ticks + uint64_t(wrap) * (ticks / Rate), std::memory_order_release);
            ++wrap;
        }
    }
}
} // namespace ipa::audio_clock_detail
