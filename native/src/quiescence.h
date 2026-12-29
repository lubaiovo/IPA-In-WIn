// One quiescence counter for all CPUs executing in a simulated boot.
#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace ipa {
class Cpu;
struct CommPages;

class Quiescence {
public:
    static constexpr uint64_t idle = UINT64_MAX;
    Quiescence(std::shared_ptr<CommPages>, uint32_t interval_us);
    ~Quiescence();
    void set_interval(uint32_t interval_us);
    void attach(Cpu&);
    void detach(Cpu&);
    void join(std::atomic<uint64_t>& observed) {
        // Publish participation before executing any more guest instructions.
        // The scanner can miss a concurrent join for at most one generation.
        observed.store(generation_.load(std::memory_order_acquire), std::memory_order_seq_cst);
        if (sleeping_.load(std::memory_order_seq_cst)) wake();
    }
private:
    void wake();
    void run(std::stop_token);
    std::shared_ptr<CommPages> pages_;
    std::atomic_ref<uint64_t> generation_;
    std::atomic<bool> sleeping_{false};
    std::mutex mutex_;
    std::condition_variable changed_;
    uint32_t interval_us_;
    std::vector<Cpu*> cpus_;
    std::jthread worker_;
};
}
