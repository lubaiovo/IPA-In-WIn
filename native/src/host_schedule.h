#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace ipa {
class HostLoan;
// Each guest pthread has a dedicated Windows thread, even across workq
// batches. Keep the last successful settings separate from the next request.
class HostSchedule {
public:
    enum class Role { normal, background, interactive, main };
    // Of all threads, for IPA_CHECK_LOANS=1: loans so far, and those that did not end.
    static inline std::atomic<uint64_t> made = 0;
    static inline std::atomic<int64_t> lent = 0;
    // Kernel calls that this thread began while it was realtime (psynch_condition.cpp).
    std::atomic<uint32_t> realtime_calls = 0;
    // Somebody looks at what this thread does: it, or the thread that waits for it, draws the picture.
    bool urgent() const { return foreground_ || loans_; }
#ifdef _WIN32
    ~HostSchedule() { if (thread_) CloseHandle(thread_); }
    void bind(bool main, bool foreground) {
        std::lock_guard lock(mutex_);
        if (!thread_) {
            thread_ = OpenThread(THREAD_SET_INFORMATION | THREAD_QUERY_LIMITED_INFORMATION, FALSE, GetCurrentThreadId());
            main_ = main;
            foreground_ = main && foreground;
        }
        apply();
    }
    void request(Role role, bool defer) {
        std::lock_guard lock(mutex_);
        requested_ = role;
        if (!defer) apply();
    }
    // One reference per active incoming wait, independent of policy changes.
    void inherit(bool add) {
        std::lock_guard lock(mutex_);
        if (add) ++loans_, ++made, ++lent;
        else --loans_, --lent;
        apply();
    }
    // A depression timer can still restore its snapshot until the last
    // callback has returned. Do not let that overwrite a concurrent override.
    void pause(bool value) {
        std::lock_guard lock(mutex_);
        paused_ = value;
        if (!paused_) apply();
    }
    void multimedia(bool value) {
        std::lock_guard lock(mutex_);
        multimedia_ = value;
        if (!value) priority_ = THREAD_PRIORITY_ERROR_RETURN;
        apply();
    }
private:
    struct Sets {
        std::vector<ULONG> fast, slow;
        Sets() {
            ULONG size = 0;
            GetSystemCpuSetInformation(nullptr, 0, &size, GetCurrentProcess(), 0);
            std::vector<uint8_t> bytes(size);
            if (!size || !GetSystemCpuSetInformation(reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(bytes.data()),
                                                      size, &size, GetCurrentProcess(), 0)) return;
            DWORD_PTR allowed = ~DWORD_PTR{}, system;
            if (GetActiveProcessorGroupCount() == 1) GetProcessAffinityMask(GetCurrentProcess(), &allowed, &system);
            BYTE fastest = 0, slowest = 255;
            for (size_t at = 0; at < size;) {
                auto info = reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(bytes.data() + at);
                at += info->Size;
                if (info->Type != CpuSetInformation) continue;
                const auto& cpu = info->CpuSet;
                if (cpu.Allocated && !cpu.AllocatedToTargetProcess) continue;
                if (!(allowed & (DWORD_PTR(1) << cpu.LogicalProcessorIndex))) continue;
                if (cpu.EfficiencyClass > fastest) { fastest = cpu.EfficiencyClass; fast.clear(); }
                if (cpu.EfficiencyClass < slowest) { slowest = cpu.EfficiencyClass; slow.clear(); }
                if (cpu.EfficiencyClass == fastest) fast.push_back(cpu.Id);
                if (cpu.EfficiencyClass == slowest) slow.push_back(cpu.Id);
            }
            if (fastest == slowest) { fast.clear(); slow.clear(); }
        }
    };
    void apply() {
        if (!thread_ || paused_) return;
        const Role role = main_ ? Role::main : multimedia_ ? Role::normal : requested_;
        const int priority = loans_ || role == Role::main ? THREAD_PRIORITY_HIGHEST :
                             role == Role::interactive ? THREAD_PRIORITY_ABOVE_NORMAL : THREAD_PRIORITY_NORMAL;
        if (!multimedia_ && priority != priority_ && SetThreadPriority(thread_, priority)) priority_ = priority;
        static const Sets sets;
        // A thread with a loan leaves the slow processors too, as the inheritor of a turnstile joins the P cluster.
        const auto* ids = loans_ || role == Role::main ? &sets.fast : role == Role::background ? &sets.slow : nullptr;
        if (ids && ids->empty()) ids = nullptr;
        if (ids != selected_ && SetThreadSelectedCpuSets(thread_, ids ? ids->data() : nullptr, ids ? ULONG(ids->size()) : 0))
            selected_ = ids;
    }
    std::mutex mutex_;
    HANDLE thread_ = nullptr;
    Role requested_ = Role::normal;
    bool main_ = false, multimedia_ = false, paused_ = false;
    int priority_ = THREAD_PRIORITY_NORMAL;
    const std::vector<ULONG>* selected_ = nullptr;
#else
    void inherit(bool) {}
    void bind(bool, bool) {}
    void request(Role, bool) {}
private:
#endif
    std::atomic<unsigned> loans_ = 0;
    std::atomic<bool> foreground_ = false;
    friend class HostLoan;
    HostLoan* waiting_ = nullptr; // one blocking operation per thread, under HostLoan::graph_
    HostLoan* incoming_ = nullptr;
    bool retired_ = false;
};

// xnu-10002.81.5 osfmk/kern/turnstile.c turnstile_update_inheritor. What an urgent thread that waits lends to the
// thread it waits for: a mutex or a workloop has another owner at times, and a request reaches its server later.
class HostLoan {
    // IPC and unfair-lock buckets can be on the same chain. Never acquire
    // either under this lock, and take just one schedule lock at a time.
    static inline std::mutex graph_;
    std::shared_ptr<HostSchedule> source_, holder_;
    HostLoan* next_ = nullptr;
    HostLoan** link_ = nullptr; // incoming list, no allocation on handoff or exit
    bool active_ = false;

    // After dropping an outside loan, a cycle with just one incoming
    // reference per thread must not keep itself urgent. A path entering
    // a different active cycle stops at its first multiply-backed thread.
    static bool unsupported_cycle(HostSchedule* start) {
        auto* node = start;
        do {
            if (node->foreground_ || node->loans_ != 1 || !node->waiting_ || !node->waiting_->active_) return false;
            node = node->waiting_->holder_.get();
        } while (node != start);
        return true;
    }
    void propagate(bool add) {
        for (auto* edge = this; edge && edge->active_ != add;) {
            edge->active_ = add;
            auto* target = edge->holder_.get();
            target->inherit(add);
            if (!add && target->urgent() && !unsupported_cycle(target)) break;
            edge = target->waiting_;
        }
    }
    void detach() {
        if (!holder_) return;
        source_->waiting_ = nullptr;
        propagate(false);
        *link_ = next_;
        if (next_) next_->link_ = link_;
        link_ = nullptr;
        next_ = nullptr;
        holder_.reset();
    }
public:
    // For IPA_TRACE_REQUESTS (kernel.cpp RequestLoan).
    struct Trace {
        int32_t id = 0;
        uint32_t pid = 0, server = 0;
        std::chrono::steady_clock::time_point sent, taken, answered;
    } trace;
    explicit HostLoan(const std::shared_ptr<HostSchedule>& source) : source_(source) {}
    HostLoan(const HostLoan&) = delete;
    HostLoan& operator=(const HostLoan&) = delete;
    ~HostLoan() { end(); }
    static void retire(HostSchedule& thread) {
        std::lock_guard lock(graph_);
        thread.retired_ = true;
        if (thread.waiting_) thread.waiting_->detach();
        while (thread.incoming_) thread.incoming_->detach();
    }
    void pass(const std::shared_ptr<HostSchedule>& next) {
        std::lock_guard lock(graph_);
        if (!source_ || holder_ == next) return;
        detach();
        if (!next || source_ == next || source_->waiting_ || source_->retired_ || next->retired_) return;
        holder_ = next;
        link_ = &holder_->incoming_;
        next_ = *link_;
        if (next_) next_->link_ = &next_;
        *link_ = this;
        source_->waiting_ = this;
        if (source_->urgent()) propagate(true);
    }
    void end() {
        std::lock_guard lock(graph_);
        detach();
        source_.reset();
    }
};
}
