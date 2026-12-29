// SPDX-License-Identifier: MIT
//
// Link as tests/stored_blocks.cpp. Pass a fresh file path. Set
// IPA_TRACE_JIT_GC=1 for the condition-variable waits and arena releases.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <dynarmic/interface/A64/a64.h>
#include <dynarmic/interface/A64/ipa_shared_code.h>
#include <dynarmic/interface/exclusive_monitor.h>
#include <filesystem>
#include <thread>
#include <vector>

using namespace Dynarmic::A64;
#define REQUIRE(c)                                                                                                     \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            std::fprintf(stderr, "failed line %d: %s\n", __LINE__, #c);                                                \
            std::exit(1);                                                                                              \
        }                                                                                                              \
    } while (false)
constexpr VAddr caller = 0x1000, target = 0x2ffc, patch = 0x8000;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
extern "C" std::atomic<void (*)(const void*, const void*, std::uint64_t)> ipa_block_hook;

struct Memory final : UserCallbacks {
    Jit* running = nullptr;
    std::atomic<unsigned> phase{0};
    unsigned value = 7;
    bool done = false;
    std::optional<uint32_t> MemoryReadCode(VAddr pc) override {
        if (pc == patch || pc == target + 4) return 0x52800000u | (value << 5); // mov w0
        if (pc == caller) {
            if (phase == 1) {
                phase = 2;
                phase.notify_all();
                phase.wait(2);
            }
            return 0x94000000u | uint32_t((target - caller) / 4); // bl
        }
        if (pc == caller + 4 || pc == patch + 4) return 0xd4000001u; // svc
        if (pc == target + 8) return 0xd65f03c0u; // ret
        return 0xd503201fu; // nop
    }
    void CallSVC(uint32_t) override {
        done = true;
        running->HaltExecution();
    }
    unsigned Run(VAddr pc) {
        running->SetPC(pc);
        running->SetRegister(0, 0);
        done = false;
        unsigned attempts = 0;
        while (!done) {
            REQUIRE(++attempts <= 3);
            running->Run();
        }
        REQUIRE(running->GetRegister(0) == value);
        return attempts;
    }
    void ExceptionRaised(VAddr, Exception) override { std::abort(); }
    void InterpreterFallback(VAddr, size_t) override { std::abort(); }
    uint8_t MemoryRead8(VAddr) override { std::abort(); }
    uint16_t MemoryRead16(VAddr) override { std::abort(); }
    uint32_t MemoryRead32(VAddr) override { std::abort(); }
    uint64_t MemoryRead64(VAddr) override { std::abort(); }
    Vector MemoryRead128(VAddr) override { std::abort(); }
    void MemoryWrite8(VAddr, uint8_t) override { std::abort(); }
    void MemoryWrite16(VAddr, uint16_t) override { std::abort(); }
    void MemoryWrite32(VAddr, uint32_t) override { std::abort(); }
    void MemoryWrite64(VAddr, uint64_t) override { std::abort(); }
    void MemoryWrite128(VAddr, Vector) override { std::abort(); }
    void AddTicks(uint64_t) override {}
    uint64_t GetTicksRemaining() override { return 0; }
    uint64_t GetCNTPCT() override { return 0; }
};

// Delay the worker outside all locks, using the actual release notification.
// The spare may already exist. Withhold the next one until the main thread
// stops making progress. A busy Run retry would trip the attempt bound.
static std::atomic<unsigned> progress{0}, delayed{0};
static void OnBlock(const void*, const void* end, uint64_t) {
    unsigned idle = 0;
    if (end || !delayed.compare_exchange_strong(idle, 1)) return;
    for (unsigned n = 0; n < 50; ++n) {
        const unsigned before = progress.load();
        std::this_thread::sleep_for(100ms);
        if (progress == before) break;
    }
    delayed = 2;
}

int main(int argc, char** argv) {
    REQUIRE(argc == 2);
    const std::filesystem::path path = argv[1];
    REQUIRE(!std::filesystem::exists(path));
    Memory mem;
    Dynarmic::ExclusiveMonitor monitor(1);
    UserConfig conf;
    conf.callbacks = &mem;
    conf.global_monitor = &monitor;
    conf.enable_cycle_counting = false;
    conf.code_cache_size = 256u << 20;
    std::atomic<bool> stop{false};
    {
        auto offline = CreateSharedCode(conf);
        std::vector<uint64_t> edges;
        REQUIRE(PrecompileImageBlock(*offline, caller, mem, edges));
        REQUIRE(std::find(edges.begin(), edges.end(), target) != edges.end());
        REQUIRE(CompareDemandCode(*offline));
    }
    conf.code_cache_size = 10u << 20;
    {
        conf.shared_code = CreateSharedCode(conf);
        Jit jit(conf);
        mem.running = &jit;
        mem.Run(caller);
        REQUIRE(SaveSharedCode(*conf.shared_code, path, 1));
    }
    conf.shared_code.reset();
    conf.shared_code = CreateSharedCode(conf);
    auto& code = *conf.shared_code;
    REQUIRE(LoadSharedCode(code, path, 1, false));
    TrackSharedCodeDemand(code, 16);
    Jit jit(conf);
    mem.running = &jit;
    std::vector<uint64_t> edges;
    ImageInstaller cursor(code);
    REQUIRE(cursor.Precompile(caller, mem, edges));
    REQUIRE(std::find(edges.begin(), edges.end(), target) != edges.end());

    // Pin the same unverified source in both hash paths. Invalidate only
    // the unrelated patch page, so no ordinary retirement hides a stale hit.
    Memory timeline, install;
    timeline.phase = install.phase = 1;
    PreparedCode result{};
    bool installed = true;
    edges = {42};
    std::thread reader([&] { result = PrepareStoredCode(code, {caller, target}, timeline, stop); });
    std::thread installer([&] { installed = cursor.Precompile(caller, install, edges); });
    for (unsigned n = 0; timeline.phase != 2 || install.phase != 2; ++n) {
        REQUIRE(n < 5000);
        std::this_thread::sleep_for(1ms);
    }
    auto rotate = [&](unsigned count) {
        size_t last = 0;
        unsigned exits = 0;
        Clock::duration longest{}, across{};
        for (unsigned n = 1; n <= 200000; ++n) {
            mem.value = 1 + n % 65534;
            const auto from = Clock::now();
            InvalidateSharedCode(code, patch, 4);
            const unsigned attempts = mem.Run(patch);
            const auto elapsed = Clock::now() - from;
            progress = n;
            longest = std::max(longest, elapsed);
            exits += attempts - 1;
            const size_t now = GetSharedCodeStatistics(code).translated;
            if (attempts > 1 || now < last) across = std::max(across, elapsed);
            if (now < last && --count == 0) {
                std::printf("rounds=%u extra_runs=%u max_us=%.1f crossing_us=%.1f\n", n, exits,
                            std::chrono::duration<double, std::micro>(longest).count(),
                            std::chrono::duration<double, std::micro>(across).count());
                return;
            }
            last = now;
        }
        REQUIRE(false);
    };
    rotate(1);
    timeline.phase = install.phase = 3;
    timeline.phase.notify_all();
    install.phase.notify_all();
    reader.join();
    installer.join();
    REQUIRE(result.limited && !result.blocks && !result.links && !installed);
    REQUIRE(!cursor.Precompile(caller, mem, edges));
    REQUIRE(!cursor.Precompile(patch + 0x10000, mem, edges));
    REQUIRE(!PrecompileImageBlock(code, caller, mem, edges));
    REQUIRE(edges == std::vector<uint64_t>{42});
    REQUIRE(PrepareStoredCode(code, {caller}, mem, stop).limited);
    REQUIRE(SharedCodeDemand(code).empty());
    REQUIRE(!SaveSharedCode(code, path, 1));
    mem.value = 29;
    mem.Run(caller);
    std::puts("verified stale Prepare, Install, demand indices and new execution");
    rotate(4);
    ipa_block_hook = OnBlock;
    rotate(4);
    ipa_block_hook = nullptr;
    REQUIRE(delayed == 2);
    std::puts("verified delayed spare and bounded Run count");
}
