#pragma once
#include <atomic>
#include <cstdint>

namespace ipa {
// IPA_TRACE_STALLS: who keeps a lock that every kernel call needs for 5 ms or longer, and where; and how often some
// things are done, and for how long in all. ipc_mutex.cpp sets the functions, when the variable is set.
struct HoldTrace {
    struct Start { uint64_t time = 0, cycles = 0; int priority = 0; unsigned processor = 0; unsigned long thread = 0; };
    static inline Start (*begin)() = nullptr;
    static inline void (*watch)(bool taken, const Start& since) = nullptr; // the kernel lock
    static inline std::atomic<unsigned long> map_writer{0}; // the last thread that locked the map of the App to change it
    static inline std::atomic<uint64_t> map_writes{0};
    static inline std::atomic<const void*> map{nullptr};
    static inline void (*end)(const char* lock, const Start& since) = nullptr; // just before the lock is released
    static inline void (*add)(const char* what, const Start& since) = nullptr;
    struct Timed {
        const char* what;
        Start since = begin ? begin() : Start{};
        ~Timed() { if (since.time) add(what, since); }
    };
};
}
