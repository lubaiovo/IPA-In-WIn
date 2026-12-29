#pragma once
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include "hold_trace.h"

namespace ipa {
// Host diagnostics only. Keep the underlying mutex, including try_lock for
// std::scoped_lock with the BSD lock. No guest memory or symbols in the trace.
class IpcMutex {
public:
    enum class Kind { Host, Timer, Svc, Bridge, Hle, Network, Worker };
    struct Context {
        Kind kind = Kind::Host;
        uint32_t pid = 0;
        int64_t number = 0;
        bool foreground = false;
    };
    class Scope {
        Context previous_;
    public:
        explicit Scope(Context context);
        ~Scope();
        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;
    };
    static const bool tracing;
    // Only the socket descriptor inspection paths under an IPC lock use
    // this guard. Report acquisition separately from the query itself.
    class DescriptorLock {
        std::unique_lock<std::mutex> lock_;
        uint64_t start_ = 0;
        void timed_lock();
        void finish() noexcept;
    public:
        explicit DescriptorLock(std::mutex& mutex) : lock_(mutex, std::defer_lock) {
            if (tracing) timed_lock();
            else lock_.lock();
        }
        ~DescriptorLock() { if (start_) finish(); }
    };
    IpcMutex();
    ~IpcMutex();
    void lock() {
        if (trace_) { acquire(false); return; }
        mutex_.lock();
        if (HoldTrace::begin) HoldTrace::watch(true, since_ = HoldTrace::begin());
    }
    bool try_lock() {
        if (trace_) return acquire(true);
        const bool locked = mutex_.try_lock();
        if (locked && HoldTrace::begin) HoldTrace::watch(true, since_ = HoldTrace::begin());
        return locked;
    }
    void unlock() noexcept {
        if (trace_) release();
        else if (HoldTrace::begin) HoldTrace::end("kernel", since_), HoldTrace::watch(false, since_);
        mutex_.unlock();
    }
    void message(int32_t id) noexcept; // while locked, tags the sending interval only
    void dump();
private:
    struct Trace;
    static thread_local Trace* held_;
    std::mutex mutex_;
    std::unique_ptr<Trace> trace_;
    HoldTrace::Start since_;
    bool acquire(bool attempt);
    void release() noexcept;
};
using IpcLock = std::unique_lock<IpcMutex>;
}
