#pragma once
#include <atomic>
#include <chrono>
#include <exception>
#include <thread>

namespace ipa {
struct GpuCancelled : std::exception {
    const char* what() const noexcept override { return "GPU wait cancelled"; }
};

// Admission and closing share one modification order. The last caller
// must finish even its unlocked driver work before the process can retire.
class GpuCalls {
    friend struct GpuCall;
    static constexpr unsigned closed = 1u << 31;
    std::atomic<unsigned> state{0};
public:
    void close() noexcept {
        auto n = state.fetch_or(closed) | closed;
        while (n != closed) {
            state.wait(n);
            n = state.load();
        }
    }
};

struct GpuCall {
    using Clock = std::chrono::steady_clock;
    inline static thread_local GpuCall* current = nullptr;
    GpuCall* const previous = current;
    GpuCalls& calls;
    const std::atomic<bool>& exiting;
    const unsigned pid;
    const bool capture;
    const Clock::time_point deadline;

    template<class Process>
    explicit GpuCall(Process& proc, bool screenshot = false)
        : calls(proc.gpu_calls), exiting(proc.exiting), pid(proc.pid), capture(screenshot),
          deadline(capture ? Clock::now() + std::chrono::seconds(2) : Clock::time_point{}) {
        if (!capture && exiting.load()) throw GpuCancelled();
        auto n = calls.state.load(std::memory_order_relaxed);
        do {
            if (n & GpuCalls::closed) throw GpuCancelled();
        } while (!calls.state.compare_exchange_weak(n, n + 1));
        current = this;
    }
    GpuCall(const GpuCall&) = delete;
    ~GpuCall() {
        current = previous;
        if (calls.state.fetch_sub(1) == GpuCalls::closed + 1) calls.state.notify_all();
    }
    static bool cancelled() {
        if (!current) return false; // standalone probes
        return current->capture ? Clock::now() >= current->deadline : current->exiting.load();
    }
    // A queued frame or synchronous blit can be waiting for the GPU.
    // Share the screenshot budget across both locks and the readback.
    template<class Lock> void capture_lock(Lock& lock) const {
        while (Clock::now() < deadline) {
            if (lock.try_lock()) return;
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        throw GpuCancelled();
    }
};
} // namespace ipa
