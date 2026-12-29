#include "quiescence.h"
#include "guest_process.h"
#include "file_page.h"
#include "shared_cache.h"
#include <algorithm>
#include <chrono>

namespace ipa {
bool Kernel::map_commpage(std::string& error) {
    std::shared_ptr<CommPages> pages;
    {
        std::lock_guard lock(mutex_);
        if (!domain_->commpages)
            domain_->commpages = std::make_shared<CommPages>(ipa_device_is_m2_ipad(&process_.opts.display));
        pages = domain_->commpages;
        if (!domain_->quiescence)
            domain_->quiescence = std::make_shared<Quiescence>(pages, domain_->cpu_checkin_interval_us);
    }
    if (pages->map(process_.mem)) return true;
    error = "cannot map shared commpage";
    return false;
}

// arm/cpu_capabilities.h _COMM_PAGE_CPU_QUIESCENT_COUNTER and
// arm/commpage/commpage.c cpu_quiescent_set_storage.
Quiescence::Quiescence(std::shared_ptr<CommPages> pages, uint32_t interval_us)
    : pages_(std::move(pages)), generation_(*reinterpret_cast<uint64_t*>(pages_->data->data() + 0x180)),
      interval_us_(interval_us),
      worker_([this](std::stop_token stop) { run(stop); }) {}

Quiescence::~Quiescence() {
    std::lock_guard lock(mutex_);
    worker_.request_stop();
    changed_.notify_one();
    // The last member (jthread) joins after this lock is released.
}

void Quiescence::set_interval(uint32_t interval_us) {
    std::lock_guard lock(mutex_);
    interval_us_ = interval_us;
    changed_.notify_one();
}

void Quiescence::wake() {
    std::lock_guard lock(mutex_);
    if (sleeping_.exchange(false)) changed_.notify_one();
}

void Quiescence::attach(Cpu& cpu) {
    std::lock_guard lock(mutex_);
    cpus_.push_back(&cpu);
}

void Quiescence::detach(Cpu& cpu) {
    std::lock_guard lock(mutex_);
    std::erase(cpus_, &cpu);
}

void Quiescence::run(std::stop_token stop) {
    // XNU 10002.81.5 osfmk/kern/smr.c cpu_quiescent_{join,leave,tick,advance}.
    // Each active JIT is a participant. A syscall or leaving Run() is a
    // barrier. A long pure user loop needs an interrupt to check in. Never
    // advance past a stale CPU, even if its host thread was descheduled.
    std::unique_lock lock(mutex_);
    while (!stop.stop_requested()) {
        // The sysctl is a minimum between check-ins. Even with a zero
        // minimum, attempt at most once per virtual scheduler tick (1 ms).
        const auto interval = interval_us_;
        const std::chrono::microseconds delay(std::max(1000u, interval));
        if (changed_.wait_for(lock, delay, [&] { return stop.stop_requested() || interval_us_ != interval; }))
            continue;
        bool active = false, ready = true;
        const auto generation = generation_.load(std::memory_order_seq_cst);
        for (auto* cpu : cpus_) {
            const auto seen = cpu->observed_generation_.load(std::memory_order_seq_cst);
            if (seen == idle) continue;
            active = true;
            if (seen != generation) {
                ready = false;
                cpu->request_suspend();
            }
        }
        // Only this scheduler publishes the next generation. There
        // is no elapsed-time catch-up and no per-instruction callback.
        if (ready) generation_.store(generation + 1, std::memory_order_seq_cst);
        if (!active) {
            sleeping_.store(true);
            // Pair with join() so a CPU entering user mode during
            // this scan cannot leave the scheduler asleep.
            for (auto* cpu : cpus_)
                if (cpu->observed_generation_.load() != idle) { sleeping_.store(false); break; }
            changed_.wait(lock, [&] { return stop.stop_requested() || !sleeping_.load(); });
        }
    }
}
}
