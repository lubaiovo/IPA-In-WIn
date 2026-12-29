#include "ipc_mutex.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dbghelp.h>
#include <mmsystem.h>
#pragma comment(lib, "dbghelp")
#pragma comment(lib, "winmm")
#endif

namespace ipa {
namespace {
thread_local IpcMutex::Context current;
std::atomic<uint32_t> next_thread{1};
uint64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
}
namespace {
struct Held { const char* lock; HoldTrace::Start since, until; unsigned long thread; std::vector<void*> stack; };
std::mutex held_mutex;
std::vector<Held>& held() { static auto& rows = *new std::vector<Held>; return rows; }
struct Sum { uint64_t count = 0, ns = 0, longest = 0; };
std::map<std::string, Sum>& sums() { static auto& rows = *new std::map<std::string, Sum>; return rows; }
void add_time(const char* what, const HoldTrace::Start& since) {
    const auto took = now_ns() - since.time;
    std::lock_guard guard(held_mutex);
    auto& sum = sums()[what];
    ++sum.count, sum.ns += took, sum.longest = std::max(sum.longest, took);
}
HoldTrace::Start begin_hold() {
    HoldTrace::Start start{now_ns()};
#ifdef _WIN32
    ULONG64 cycles = 0;
    QueryThreadCycleTime(GetCurrentThread(), &cycles);
    start.thread = GetCurrentThreadId(), start.cycles = cycles, start.priority = GetThreadPriority(GetCurrentThread()), start.processor = GetCurrentProcessorNumber();
#endif
    return start;
}
void end_hold(const char* lock, const HoldTrace::Start& since) {
#ifdef _WIN32
    if (!since.time || now_ns() - since.time < 5'000'000) return;
    const auto until = begin_hold();
    void* stack[24];
    const auto depth = CaptureStackBackTrace(1, 24, stack, nullptr);
    std::lock_guard guard(held_mutex);
    if (held().size() < 4096) held().push_back({lock, since, until, GetCurrentThreadId(), std::vector<void*>(stack, stack + depth)});
#else
    (void)lock; (void)since;
#endif
}
#ifdef _WIN32
// Where the holder of the kernel lock is, each 4 ms that it keeps it.
struct Seen { uint64_t since, at; unsigned long thread, writer; uint64_t writes; std::vector<void*> stack, other; };
std::vector<Seen>& seen() { static auto& rows = *new std::vector<Seen>; return rows; }
std::atomic<uint64_t> kernel_since{0};
std::atomic<unsigned long> kernel_holder{0};
std::vector<void*> stack_of(unsigned long id) {
    std::vector<void*> found;
    const HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, id);
    if (!thread) return found;
    uint64_t stack[768];
    size_t copied = 0;
    CONTEXT context{};
    context.ContextFlags = CONTEXT_CONTROL;
    if (SuspendThread(thread) != DWORD(-1)) { // nothing that can take a lock until ResumeThread
        MEMORY_BASIC_INFORMATION top{};
        if (GetThreadContext(thread, &context) && VirtualQuery(reinterpret_cast<void*>(context.Rsp), &top, sizeof top) &&
            top.State == MEM_COMMIT && !(top.Protect & PAGE_GUARD)) {
            copied = size_t(std::min<uint64_t>(sizeof stack, uint64_t(top.BaseAddress) + top.RegionSize - context.Rsp)) / 8;
            std::memcpy(stack, reinterpret_cast<const void*>(context.Rsp), copied * 8);
        }
        ResumeThread(thread);
    }
    CloseHandle(thread);
    if (!copied) return found;
    found.push_back(reinterpret_cast<void*>(context.Rip));
    for (size_t i = 0; i < copied && found.size() < 24; ++i) {
        HMODULE module = nullptr;
        if (stack[i] < 0x7ff000000000 || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                                             reinterpret_cast<LPCWSTR>(stack[i]), &module)) continue;
        const auto* p = reinterpret_cast<const uint8_t*>(stack[i]);
        MEMORY_BASIC_INFORMATION code{};
        if (!VirtualQuery(p - 8, &code, sizeof code) || !(code.Protect & (PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY))) continue;
        if (p[-5] == 0xE8 || (p[-2] == 0xFF && (p[-1] & 0x38) == 0x10) || (p[-3] == 0xFF && (p[-2] & 0x38) == 0x10) ||
            (p[-6] == 0xFF && (p[-5] & 0x38) == 0x10) || (p[-7] == 0xFF && (p[-6] & 0x38) == 0x10))
            found.push_back(reinterpret_cast<void*>(stack[i]));
    }
    return found;
}
void watch_kernel(bool taken, const HoldTrace::Start& since) {
    if (!taken) { kernel_since = 0; return; }
    kernel_holder = GetCurrentThreadId();
    kernel_since = since.time;
    static std::once_flag once;
    std::call_once(once, [] {
        std::thread([] {
            timeBeginPeriod(1);
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
            uint64_t last = 0, next = 0;
            for (;;) {
                Sleep(1);
                const uint64_t since = kernel_since, now = now_ns();
                if (!since || now < since + 4'000'000) continue;
                if (since != last) last = since, next = 0;
                if (now < next) continue;
                next = now + 4'000'000;
                const auto id = kernel_holder.load();
                const auto writer = HoldTrace::map_writer.load();
                Seen row{since, now, id, writer, HoldTrace::map_writes, stack_of(id), stack_of(writer)};
                if (kernel_since != since) continue;
                std::lock_guard guard(held_mutex);
                if (seen().size() < 8192) seen().push_back(std::move(row));
            }
        }).detach();
    });
}
std::string symbols(const std::vector<void*>& stack) {
    std::string names;
    for (void* address : stack) {
        alignas(SYMBOL_INFO) char bytes[sizeof(SYMBOL_INFO) + 256]{};
        auto* symbol = reinterpret_cast<SYMBOL_INFO*>(bytes);
        symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
        symbol->MaxNameLen = 255;
        DWORD64 offset = 0;
        if (SymFromAddr(GetCurrentProcess(), DWORD64(address), &offset, symbol)) names += std::string(symbol->Name).substr(0, 70) + " < ";
    }
    return names;
}
#endif
void dump_holds() {
#ifdef _WIN32
    if (!HoldTrace::begin) return;
    std::lock_guard guard(held_mutex);
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
    SymInitialize(GetCurrentProcess(), nullptr, TRUE);
    for (const auto& row : held()) {
        std::fprintf(stderr, "[held] lock=%s ms=%.1f thread=%lu since_us=%llu mcycles=%.1f priority=%d>%d processor=%u>%u stack=%s\n", row.lock,
                     double(row.until.time - row.since.time) / 1e6, row.thread, (unsigned long long)row.since.time / 1000,
                     double(row.until.cycles - row.since.cycles) / 1e6, row.since.priority, row.until.priority, row.since.processor,
                     row.until.processor, symbols(row.stack).c_str());
    }
    held().clear();
    for (const auto& row : seen())
        std::fprintf(stderr, "[holder] thread=%lu since_us=%llu after_ms=%.0f writes=%llu writer=%lu stack=%s | %s\n", row.thread,
                     (unsigned long long)row.since / 1000, double(row.at - row.since) / 1e6, (unsigned long long)row.writes, row.writer,
                     symbols(row.stack).c_str(), symbols(row.other).c_str());
    seen().clear();
    for (const auto& [what, sum] : sums())
        std::fprintf(stderr, "[timed] %s count=%llu ms=%.1f longest_ms=%.2f\n", what.c_str(), (unsigned long long)sum.count, double(sum.ns) / 1e6,
                     double(sum.longest) / 1e6);
#endif
}
}
const bool IpcMutex::tracing = [] {
    if (std::getenv("IPA_TRACE_STALLS")) HoldTrace::begin = begin_hold, HoldTrace::end = end_hold, HoldTrace::add = add_time, HoldTrace::watch = watch_kernel;
    const char* value = std::getenv("IPA_TRACE_IPC_HOLDS");
    return value && !std::strcmp(value, "1");
}();
IpcMutex::Scope::Scope(Context context) : previous_(current) { current = context; }
IpcMutex::Scope::~Scope() { current = previous_; }

struct IpcMutex::Trace {
    struct Interval {
        uint64_t begin, acquired, end;
        Context owner;
        uint32_t thread;
        int32_t message;
        uint64_t file_wait = 0, file_query = 0;
        uint32_t queries = 0;
    };
    static constexpr uint64_t threshold = 20000; // ns
    std::atomic<unsigned> pending{0};
    std::vector<Interval> intervals;
    Interval active{};
    Trace* previous = nullptr;
    uint64_t count = 0, lost = 0, main_wait_ns = 0;
    Trace() { intervals.reserve(524288); }
};
thread_local IpcMutex::Trace* IpcMutex::held_ = nullptr;
void IpcMutex::DescriptorLock::timed_lock() {
    if (!held_) return lock_.lock();
    const auto begin = now_ns();
    lock_.lock();
    start_ = now_ns();
    held_->active.file_wait += start_ - begin;
    ++held_->active.queries;
}
void IpcMutex::DescriptorLock::finish() noexcept {
    held_->active.file_query += now_ns() - start_;
}
IpcMutex::IpcMutex() {
    if (tracing) trace_ = std::make_unique<Trace>();
}
IpcMutex::~IpcMutex() = default;

bool IpcMutex::acquire(bool attempt) {
    thread_local const uint32_t thread = next_thread.fetch_add(1, std::memory_order_relaxed);
    auto& t = *trace_;
    const bool foreground = current.foreground && !attempt;
    if (foreground) t.pending.fetch_add(1, std::memory_order_relaxed);
    const auto begin = now_ns();
    if (attempt) {
        if (!mutex_.try_lock()) return false;
    } else {
        try { mutex_.lock(); }
        catch (...) {
            if (foreground) t.pending.fetch_sub(1, std::memory_order_relaxed);
            throw;
        }
    }
    const auto acquired = now_ns();
    if (foreground) t.pending.fetch_sub(1, std::memory_order_relaxed);
    t.active = {begin, acquired, 0, current, thread, 0};
    t.previous = held_;
    held_ = &t;
    return true;
}
void IpcMutex::message(int32_t id) noexcept {
    if (trace_) trace_->active.message = id;
}
void IpcMutex::release() noexcept {
    auto& t = *trace_;
    auto& r = t.active;
    held_ = t.previous;
    r.end = now_ns();
    ++t.count;
    const uint64_t wait = r.acquired - r.begin;
    if (r.owner.foreground) t.main_wait_ns += wait;
    // Keep short intervening owners as well when a main thread is waiting.
    if (r.end - r.acquired < Trace::threshold && !(r.owner.foreground && wait >= Trace::threshold)
        && !t.pending.load(std::memory_order_relaxed)) return;
    if (t.intervals.size() == t.intervals.capacity()) ++t.lost;
    else t.intervals.push_back(r);
}
void IpcMutex::dump() {
    dump_holds();
    if (!trace_) return;
    std::vector<Trace::Interval> rows;
    uint64_t count, lost, wait;
    {
        // Snapshot even if a late service thread still owns a reference.
        std::lock_guard lock(mutex_);
        rows.swap(trace_->intervals);
        count = trace_->count;
        lost = trace_->lost;
        wait = trace_->main_wait_ns;
    }
    std::fprintf(stderr, "[ipc-holds] version=2 count=%llu threshold_ns=%llu kept=%zu lost=%llu main_wait_ns=%llu\n",
                 count, Trace::threshold, rows.size(), lost, wait);
    static constexpr const char* kinds[] = {"host", "timer", "svc", "bridge", "hle", "network", "worker"};
    for (const auto& r : rows)
        std::fprintf(stderr, "[ipc-lock] begin=%llu acquired=%llu end=%llu thread=%u pid=%u main=%d kind=%s number=%lld message=%d queries=%u file_wait=%llu file_query=%llu\n",
                     r.begin, r.acquired, r.end, r.thread, r.owner.pid, int(r.owner.foreground),
                     kinds[unsigned(r.owner.kind)], r.owner.number, r.message, r.queries, r.file_wait, r.file_query);
}
}
