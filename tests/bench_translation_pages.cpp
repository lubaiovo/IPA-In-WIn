// A foreground Translations owner with a synthetic main image and a late
// framework. Exercise real BL/RET, stored blocks and links, without dyld.
#include "translations.h"
#ifdef HISTORY_REVIEW
#include "review_translation_history.h"
#endif
#include "translator_identity.h"
#include <dynarmic/interface/A64/a64.h>
#include <dynarmic/interface/A64/ipa_shared_code.h>
#include <dynarmic/interface/exclusive_monitor.h>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

using namespace Dynarmic::A64;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
constexpr uint64_t base = 0x100000000, stride = 0x100000;
constexpr unsigned pages = 6;
struct Memory final : UserCallbacks {
    Jit* running = nullptr;
    std::array<std::vector<uint32_t>, pages> text;
    uint64_t framework = base + 3 * stride;
    std::atomic<unsigned> reads[pages]{};
    std::atomic<int> first{-1};
    std::atomic<int> race{0};

    explicit Memory(bool small, bool burst) {
        for (unsigned i = 0; i < pages; ++i) {
            const unsigned n = burst ? 24000 : small ? 256 : i ? 60000 : 4096;
            auto& page = text[i];
            page.resize(3 * n + 1);
            for (unsigned j = 0; j < n; ++j) {
                const auto leaf = n + 1 + 2 * j;
                page[j] = 0x94000000 | (leaf - j); // bl leaf
                page[leaf] = 0x91000000 | ((i + 1) << 10); // add x0,x0,#page+1
                page[leaf + 1] = 0xd65f03c0; // ret
            }
            page[n] = 0xd4000001; // svc
        }
    }
    uint64_t address(unsigned i) const { return i < 3 ? base + i * stride : framework + (i - 3) * stride; }
    bool fetch(VAddr pc, uint32_t* out, size_t count, bool background) {
        const unsigned i = pc >= framework ? unsigned((pc - framework) / stride + 3) : unsigned((pc - base) / stride);
        if (i >= pages) return false;
        const size_t index = (pc - address(i)) / 4;
        if (index > text[i].size() || count > text[i].size() - index) return false;
        if (background) {
            if (first.load() < 0) first.store(i);
            ++reads[i];
        }
        std::memcpy(out, text[i].data() + index, count * 4);
        if (background && i == 3 && index == 257 && race == 1) {
            race = 2;
            while (race == 2) std::this_thread::yield();
        }
        return true;
    }
    std::optional<uint32_t> MemoryReadCode(VAddr pc) override {
        uint32_t word;
        if (fetch(pc, &word, 1, false)) return word;
        return {};
    }
    bool MemoryReadCodeWords(VAddr pc, uint32_t* out, size_t n) override { return fetch(pc, out, n, false); }
    void CallSVC(uint32_t) override { running->HaltExecution(); }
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

int main(int argc, char** argv) {
    if (argc != 3) return 1;
    const std::filesystem::path folder = argv[1];
    const std::string mode = argv[2];
    const bool small = mode != "train" && mode != "run";
    const bool burst = mode.starts_with("burst");
#ifdef HISTORY_REVIEW
    if (mode == "inputs") {
        review_history_inputs();
        return 0;
    }
#endif
    Memory memory(small, burst);
    if (mode == "aliases") memory.text[4] = memory.text[3];
    if (mode == "changed") memory.text[3][257] += 1u << 10;
    if (mode == "slide") memory.framework += 16 * stride;
    if (mode == "system") memory.framework = 0x180000000;
    if (mode == "retire") memory.race = 1;
    Dynarmic::ExclusiveMonitor monitor(1);
    UserConfig conf;
    conf.callbacks = &memory;
    conf.global_monitor = &monitor;
    conf.enable_cycle_counting = false;
    conf.code_cache_size = 768u << 20;
    ipa::Translations translations;
    auto fetch = [&](VAddr pc, uint32_t* out, size_t count) { return memory.fetch(pc, out, count, true); };
    translations.keep_in(folder / "pages.bin", 0x180000000, 0x280000000, fetch);
    translations.record_used(folder / "system-code", 0x180000000, 0x280000000);
    if (mode != "burst-off") translations.recompile_on_upgrade(fetch);
#ifndef PAGES_BASELINE
    translations.track_image(base, 3 * stride, {uint8_t(mode == "update" ? 9 : 1)}, 0);
#endif
    conf.shared_code = translations.get(conf);
    Jit jit(conf);
    memory.running = &jit;
    std::printf("identity=%llx\n", (unsigned long long)kTranslatorIdentity);
    if (mode == "order") std::this_thread::sleep_for(100ms);
    const auto start_run = Clock::now();
    for (unsigned i = 0; i < pages; ++i) {
        if (i == 1) {
#ifndef PAGES_BASELINE
            if (mode == "aliases") {
                for (unsigned j = 3; j <= 4; ++j)
                    translations.track_image(memory.address(j), stride, {2}, 0, fetch);
            } else if (mode != "system")
                translations.track_image(memory.framework, 3 * stride, {uint8_t(mode == "library" ? 8 : 2)}, 0, fetch);
#endif
        }
        if (i && !burst) std::this_thread::sleep_for(small ? 60ms : i == 1 ? 750ms : 100ms);
        if (mode == "retire" && i == 1) {
            const auto deadline = Clock::now() + 5s;
            while (memory.race != 2 && Clock::now() < deadline) std::this_thread::sleep_for(1ms);
            if (memory.race != 2) std::abort();
            translations.invalidate(memory.framework, stride);
            memory.text[3][257] += 1u << 10;
            memory.race = 3;
        }
        jit.ClearHalt();
        jit.SetPC(memory.address(i));
        jit.SetRegister(0, 0);
        const auto before = GetSharedCodeStatistics(*conf.shared_code);
        const auto start = Clock::now();
        jit.Run();
        const double ms = std::chrono::duration<double, std::milli>(Clock::now() - start).count();
        const auto after = GetSharedCodeStatistics(*conf.shared_code);
        const auto expected = (memory.text[i].size() - 1) / 3 * (mode == "aliases" && i == 4 ? 4 : i + 1) +
                              ((mode == "retire" || mode == "changed") && i == 3);
        if (jit.GetRegister(0) != expected) return 2;
        std::printf("page=%u ms=%.4f verify=%zu compiled=%zu reads=%u\n", i, ms, after.reused - before.reused,
                    after.translated - before.translated, memory.reads[i].load());
    }
    if (mode == "hold") {
        std::puts("owner ready");
        std::fflush(stdout);
        std::getchar();
    }
    if (mode == "abrupt") std::_Exit(0);
    const auto finish = Clock::now();
    translations.finish();
    std::printf("burst_ms=%.4f finish_ms=%.4f\n", std::chrono::duration<double, std::milli>(finish - start_run).count(),
                std::chrono::duration<double, std::milli>(Clock::now() - finish).count());
    std::printf("first=%d\n", memory.first.load());
}
