#include "profiler.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

#include "cpu.h"
#include "guest_process.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <dbghelp.h>
#include <timeapi.h>

// scripts/patch_dynarmic.py: called by dynarmic for every block it emits.
extern "C" std::atomic<void (*)(const void* start, const void* end, uint64_t location)> ipa_block_hook;

namespace ipa::profiler {
namespace {
constexpr size_t kFrames = 14, kStackBytes = 6144;
struct Block { uint64_t start, size, location, time_us; uint32_t thread; };
// `ticks` counts the sampling periods in which the thread did not run after the sample.
struct Sample { uint64_t time_us; uint32_t thread, frames; uint64_t address[kFrames + 1]; uint32_t ticks = 1; };
struct Entry {
    HANDLE handle = nullptr;
    uint32_t id = 0, pid = 0, tid = 0;
    uint64_t stack_low = 0, stack_high = 0;
    uint64_t cycles = 0;
    size_t last = SIZE_MAX;
    GuestThread* thread = nullptr;
    std::string name;
    std::atomic<bool> live{true};
};
struct State {
    std::filesystem::path output;
    std::chrono::steady_clock::time_point epoch = std::chrono::steady_clock::now();
    std::mutex mutex;
    std::vector<std::unique_ptr<Entry>> threads;
    std::mutex block_mutex;
    std::vector<Block> blocks;
    struct Released { uint64_t base, bytes; size_t past_last; };
    std::vector<Released> released;
    std::vector<Sample> samples;
    // IPA_PROFILE_GUEST=1: the frame pointer chain of the main threads, in FILE.guest: time, pid, count, addresses.
    // With "all", the other threads too: their number is in the upper half of the pid.
    const char* const guest_choice = std::getenv("IPA_PROFILE_GUEST");
    const bool guest_stacks = guest_choice != nullptr, every_guest_stack = guest_choice && !std::strcmp(guest_choice, "all");
    std::vector<uint64_t> guest;
    std::atomic<bool> stop{false};
    std::thread worker;
    uint64_t text_low = 0, text_high = 0;
    uint64_t now() const {
        return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - epoch).count());
    }
};
State* state = nullptr;
thread_local Entry* current_entry = nullptr;

void on_block(const void* begin, const void* end, uint64_t location) {
    const auto start = reinterpret_cast<uint64_t>(begin);
    std::lock_guard lock(state->block_mutex);
    if (!end) {
        // Generation teardown. Addresses can be reused by later blocks.
        state->released.push_back({start, location, state->blocks.size()});
        return;
    }
    state->blocks.push_back({start, reinterpret_cast<uint64_t>(end) - start, location, state->now(), current_entry ? current_entry->id : 0});
}

bool after_call(uint64_t address) {
    const auto* p = reinterpret_cast<const uint8_t*>(address);
    return p[-5] == 0xE8 || (p[-2] == 0xFF && (p[-1] & 0x38) == 0x10) || (p[-3] == 0xFF && (p[-2] & 0x38) == 0x10) ||
           (p[-6] == 0xFF && (p[-5] & 0x38) == 0x10) || (p[-7] == 0xFF && (p[-6] & 0x38) == 0x10);
}

void sample_loop() {
    timeBeginPeriod(1);
    std::vector<uint8_t> stack(kStackBytes);
    while (!state->stop) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        std::lock_guard lock(state->mutex); // threads cannot leave while sampled
        for (auto& entry : state->threads) {
            if (!entry->live) continue;
            // Most threads of a game wait. Stopping each of them takes so long that
            // the busy ones would be sampled only 20 times a second.
            ULONG64 cycles = 0;
            if (QueryThreadCycleTime(entry->handle, &cycles) && cycles == entry->cycles && entry->last < state->samples.size() &&
                state->samples[entry->last].ticks < 100) {
                ++state->samples[entry->last].ticks;
                continue;
            }
            entry->cycles = cycles;
            // Nothing that can take a lock runs between suspend and resume.
            if (SuspendThread(entry->handle) == DWORD(-1)) continue;
            CONTEXT context{};
            context.ContextFlags = CONTEXT_CONTROL;
            size_t copied = 0;
            const bool ok = GetThreadContext(entry->handle, &context);
            // A new frame can start in the guard page that its thread has not touched yet.
            MEMORY_BASIC_INFORMATION top{};
            // Translated calls and returns have RSP in their return predictions for an instruction or two.
            if (ok && context.Rsp >= entry->stack_low && context.Rsp < entry->stack_high && VirtualQuery(reinterpret_cast<void*>(context.Rsp), &top, sizeof top) &&
                top.State == MEM_COMMIT && !(top.Protect & PAGE_GUARD)) {
                copied = size_t(std::min<uint64_t>(kStackBytes, entry->stack_high - context.Rsp));
                std::memcpy(stack.data(), reinterpret_cast<const void*>(context.Rsp), copied);
            }
            // The registers of translated code are in its state between blocks; x29 is seldom anywhere else.
            uint64_t chain[48];
            size_t links = 0;
            if (state->guest_stacks && (entry->thread->exec_main_thread || state->every_guest_stack))
                if (const auto* cpu = entry->thread->current_cpu()) {
                    chain[links++] = cpu->pc();
                    chain[links++] = cpu->x(30);
                    for (uint64_t fp = cpu->x(29), next[2]; links < std::size(chain) && fp && !(fp & 7); fp = next[0]) {
                        SIZE_T got = 0;
                        if (!ReadProcessMemory(GetCurrentProcess(), entry->thread->proc.mem.base() + fp, next, sizeof next, &got) || !next[1]) break;
                        chain[links++] = next[1] & 0x0000007FFFFFFFFFull;
                        if (next[0] <= fp) break;
                    }
                }
            ResumeThread(entry->handle);
            if (!ok) continue;
            if (links) {
                const uint64_t who = entry->pid | (entry->thread->exec_main_thread ? 0 : uint64_t(entry->tid) << 32);
                state->guest.insert(state->guest.end(), {state->now(), who, links});
                state->guest.insert(state->guest.end(), chain, chain + links);
            }
            Sample s{state->now(), entry->id, 1, {context.Rip}};
            for (size_t i = 0; i + 8 <= copied && s.frames <= kFrames; i += 8) {
                uint64_t value;
                std::memcpy(&value, stack.data() + i, 8);
                const bool in_module = value >= state->text_low && value < state->text_high && after_call(value);
                // Return addresses into translated code are classified offline
                // against the block table: keep plausible executable addresses.
                bool translated = false;
                // Most values are data in regions that were seen before.
                static std::unordered_set<uint64_t> data_regions;
                if (data_regions.size() > 65536) data_regions.clear();
                if (!in_module && value > 0x10000 && value < 0x7fffffffffffull && !data_regions.contains(value >> 16)) {
                    MEMORY_BASIC_INFORMATION info;
                    static uint64_t low[64], high[64];
                    static size_t known = 0;
                    for (size_t k = 0; k < known && !translated; ++k) translated = value >= low[k] && value < high[k];
                    if (!translated && known < 64 && (i % 16 == 8 || i < 256) && VirtualQuery(reinterpret_cast<void*>(value), &info, sizeof info) &&
                        info.Type == MEM_PRIVATE && info.State == MEM_COMMIT && (info.Protect & 0xF0)) {
                        low[known] = uint64_t(info.AllocationBase);
                        high[known++] = uint64_t(info.AllocationBase) + (64ull << 20);
                        translated = true;
                    }
                    if (!translated && (i % 16 == 8 || i < 256)) data_regions.insert(value >> 16);
                }
                if (in_module || translated) s.address[s.frames++] = value;
            }
            entry->last = state->samples.size();
            state->samples.push_back(s);
        }
    }
    timeEndPeriod(1);
}
} // namespace

void start(const std::filesystem::path& output) {
    if (state) return;
    state = new State;
    state->output = output;
    // Keep IPAPROF2 readable by existing tools. This one-time diagnostic line
    // supplies the epoch omitted from that format, in the same steady-clock
    // microsecond domain as metal-lock and frame timing records. Adding two
    // separately truncated microsecond values can differ by one microsecond.
    const auto epoch_us = std::chrono::duration_cast<std::chrono::microseconds>(
        state->epoch.time_since_epoch()).count();
    std::fprintf(stderr, "[profile-clock] version=1 host_pid=%lu epoch_us=%lld clock=steady_clock truncation_us=1\n",
        static_cast<unsigned long>(GetCurrentProcessId()), static_cast<long long>(epoch_us));
    const auto base = reinterpret_cast<uint64_t>(GetModuleHandleW(nullptr));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + uint64_t(dos->e_lfanew));
    const auto* section = IMAGE_FIRST_SECTION(nt);
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++section)
        if (section->Characteristics & IMAGE_SCN_MEM_EXECUTE) {
            if (!state->text_low) state->text_low = base + section->VirtualAddress;
            state->text_high = base + section->VirtualAddress + section->Misc.VirtualSize;
        }
    state->samples.reserve(4 << 20);
    ipa_block_hook = &on_block;
    state->worker = std::thread(sample_loop);
}

ThreadScope::ThreadScope(GuestThread& thread) {
    if (!state || current_entry) return;
    auto entry = std::make_unique<Entry>();
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &entry->handle, 0, FALSE, DUPLICATE_SAME_ACCESS);
    ULONG_PTR low, high;
    GetCurrentThreadStackLimits(&low, &high);
    entry->stack_low = low;
    entry->stack_high = high;
    entry->pid = thread.proc.pid;
    entry->tid = GetCurrentThreadId();
    entry->thread = &thread;
    std::lock_guard lock(state->mutex);
    entry->id = uint32_t(state->threads.size());
    current_entry = entry.get();
    entry_ = entry.get();
    state->threads.push_back(std::move(entry));
}

ThreadScope::~ThreadScope() {
    if (!entry_) return;
    auto* entry = static_cast<Entry*>(entry_);
    std::lock_guard lock(state->mutex);
    entry->name = entry->thread->exec_main_thread ? "main" : std::string(entry->thread->bsd_name.data());
    entry->live = false;
    CloseHandle(entry->handle);
    current_entry = nullptr;
}

void finish() {
    if (!state || state->stop.exchange(true)) return;
    state->worker.join();
    std::lock_guard lock(state->mutex);
    std::lock_guard blocks(state->block_mutex);
    // A release either registered its range already or has to wait until
    // the last code copy below. Do not unregister before taking the lock.
    struct Unhook {
        ~Unhook() { ipa_block_hook = nullptr; }
    } unhook;
    for (auto& entry : state->threads)
        if (entry->live) entry->name = entry->thread->exec_main_thread ? "main" : std::string(entry->thread->bsd_name.data());
    std::set<uint64_t> addresses;
    for (const auto& s : state->samples)
        for (uint32_t i = 0; i < s.frames; ++i) addresses.insert(s.address[i]);
    std::FILE* out = _wfopen(state->output.c_str(), L"wb");
    if (!out) return;
    auto number = [&](uint64_t value) { std::fwrite(&value, 8, 1, out); };
    auto text = [&](const std::string& value) { number(value.size()); std::fwrite(value.data(), 1, value.size(), out); };
    std::fwrite("IPAPROF2", 8, 1, out);
    number(state->threads.size());
    for (auto& entry : state->threads) { number(entry->id); number(entry->pid); number(entry->tid); text(entry->name); }
    number(state->blocks.size());
    for (const auto& b : state->blocks) { number(b.start); number(b.size); number(b.location); number(b.time_us); number(b.thread); }
    number(state->samples.size());
    for (const auto& s : state->samples) {
        number(s.time_us); number(s.thread); number(uint64_t(s.ticks) << 32 | s.frames);
        std::fwrite(s.address, 8, s.frames, out);
    }
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_FAIL_CRITICAL_ERRORS);
    SymInitialize(GetCurrentProcess(), nullptr, TRUE);
    std::map<uint64_t, std::string> names;
    alignas(SYMBOL_INFO) char storage[sizeof(SYMBOL_INFO) + 512];
    for (auto address : addresses) {
        auto* symbol = reinterpret_cast<SYMBOL_INFO*>(storage);
        symbol->SizeOfStruct = sizeof(SYMBOL_INFO);
        symbol->MaxNameLen = 511;
        DWORD64 offset;
        if (!SymFromAddr(GetCurrentProcess(), address, &offset, symbol)) continue;
        IMAGEHLP_MODULE64 module{sizeof(module)};
        std::string name = SymGetModuleInfo64(GetCurrentProcess(), address, &module) ? std::string(module.ModuleName) + "!" : "";
        names[address] = name + symbol->Name;
    }
    number(names.size());
    for (const auto& [address, name] : names) { number(address); text(name); }
    // The host code of the blocks with the most samples, for --code.
    std::map<uint64_t, const Block*> by_start;
    for (const auto& b : state->blocks) by_start[b.start] = &b;
    std::map<const Block*, size_t> heat;
    for (const auto& s : state->samples) {
        const auto it = by_start.upper_bound(s.address[0]);
        if (it == by_start.begin()) continue;
        const auto* block = std::prev(it)->second;
        if (s.time_us >= block->time_us && s.address[0] < block->start + block->size) ++heat[block];
    }
    std::vector<std::pair<size_t, const Block*>> hottest;
    for (const auto& [block, count] : heat) {
        const size_t index = size_t(block - state->blocks.data());
        if (std::any_of(state->released.begin(), state->released.end(), [&](const auto& range) {
                return index < range.past_last && block->start - range.base < range.bytes;
            })) continue;
        hottest.emplace_back(count, block);
    }
    std::sort(hottest.rbegin(), hottest.rend());
    if (hottest.size() > 400) hottest.resize(400);
    std::erase_if(hottest, [](const auto& h) {
        MEMORY_BASIC_INFORMATION info{};
        return !VirtualQuery(reinterpret_cast<void*>(h.second->start), &info, sizeof info) || info.State != MEM_COMMIT ||
               h.second->start + h.second->size > reinterpret_cast<uint64_t>(info.BaseAddress) + info.RegionSize;
    });
    number(hottest.size());
    for (const auto& [count, block] : hottest) {
        number(block->start);
        text(std::string(reinterpret_cast<const char*>(block->start), size_t(block->size)));
    }
    std::fclose(out);
    if (!state->guest.empty()) {
        auto path = state->output;
        path += L".guest";
        if (std::FILE* stacks = _wfopen(path.c_str(), L"wb")) {
            std::fwrite(state->guest.data(), 8, state->guest.size(), stacks);
            std::fclose(stacks);
        }
    }
    std::fprintf(stderr, "[profile] %zu samples, %zu translated blocks\n", state->samples.size(), state->blocks.size());
}
} // namespace ipa::profiler
#else
namespace ipa::profiler {
void start(const std::filesystem::path&) {}
void finish() {}
ThreadScope::ThreadScope(GuestThread&) {}
ThreadScope::~ThreadScope() {}
} // namespace ipa::profiler
#endif
