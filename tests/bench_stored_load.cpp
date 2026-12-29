// Loading, checking and indexing real files of stored translations, one measurement per process. Built by
// tests/bench_stored_load.ps1 with the Dynarmic of a runner, once with STORED_INDEX for a version that has
// IndexSharedCode. The configuration is that of native/src/cpu.cpp: a file of the runner loads here.
//   load FILE                      times LoadSharedCode
//   prepare FILE CACHE LIST [N]    then checks the system code of LIST (.timeline or .locations) in batches, as
//                                  Translations::prepare_history does. CACHE: dyld_shared_cache_arm64e
//   index FILE                     writes the index
//   emit OUT CACHE LIST N          translates the first N locations and saves them, after what OUT has already: the
//                                  same bytes from any version
//   purge FILE                     takes a file that nobody has mapped out of memory
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <dynarmic/interface/A64/a64.h>
#include <dynarmic/interface/A64/ipa_shared_code.h>
#include <dynarmic/interface/exclusive_monitor.h>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <psapi.h>

using namespace Dynarmic::A64;
using Clock = std::chrono::steady_clock;
#define REQUIRE(c)                                                                                                     \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            std::fprintf(stderr, "failed line %d: %s (%lu)\n", __LINE__, #c, GetLastError());                          \
            std::exit(1);                                                                                              \
        }                                                                                                              \
    } while (false)

double ms(Clock::time_point from) { return std::chrono::duration<double, std::milli>(Clock::now() - from).count(); }

// The text of the shared cache, from its files.
struct Cache {
    struct Part {
        uint64_t address, size;
        const uint8_t* data;
    };
    std::vector<Part> parts;
    void open(const std::filesystem::path& first) {
        for (int i = 0; i < 64; ++i) {
            auto path = first;
            if (i) {
                char suffix[8];
                std::snprintf(suffix, sizeof suffix, ".%02d", i);
                path += suffix;
            }
            const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
            if (file == INVALID_HANDLE_VALUE) continue;
            const HANDLE mapping = CreateFileMappingW(file, nullptr, PAGE_READONLY, 0, 0, nullptr);
            REQUIRE(mapping);
            const auto* view = static_cast<const uint8_t*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0));
            REQUIRE(view && !std::memcmp(view, "dyld_v1", 7));
            uint32_t at, count;
            std::memcpy(&at, view + 16, 4);
            std::memcpy(&count, view + 20, 4);
            for (uint32_t j = 0; j < count; ++j) {
                struct { uint64_t address, size, offset; uint32_t most, prot; } m;
                std::memcpy(&m, view + at + j * sizeof m, sizeof m);
                if (m.prot & 4) parts.push_back({m.address, m.size, view + m.offset});
            }
            CloseHandle(mapping);
            CloseHandle(file);
        }
        std::sort(parts.begin(), parts.end(), [](const Part& a, const Part& b) { return a.address < b.address; });
        REQUIRE(!parts.empty());
    }
    bool read(uint64_t pc, uint32_t* words, size_t count) const {
        auto it = std::upper_bound(parts.begin(), parts.end(), pc, [](uint64_t a, const Part& p) { return a < p.address; });
        if (it == parts.begin()) return false;
        --it;
        if (pc - it->address >= it->size || count * 4 > it->size - (pc - it->address)) return false;
        std::memcpy(words, it->data + (pc - it->address), count * 4);
        return true;
    }
} cache;

struct Memory final : UserCallbacks {
    std::optional<uint32_t> MemoryReadCode(VAddr pc) override {
        uint32_t word;
        if (!cache.read(pc, &word, 1)) return {};
        return word;
    }
    bool MemoryReadCodeWords(VAddr pc, uint32_t* out, size_t n) override { return cache.read(pc, out, n); }
    void CallSVC(uint32_t) override {}
    void ExceptionRaised(VAddr, Exception) override {}
    void InterpreterFallback(VAddr, size_t) override {}
    uint8_t MemoryRead8(VAddr) override { return 0; }
    uint16_t MemoryRead16(VAddr) override { return 0; }
    uint32_t MemoryRead32(VAddr) override { return 0; }
    uint64_t MemoryRead64(VAddr) override { return 0; }
    Vector MemoryRead128(VAddr) override { return {}; }
    void MemoryWrite8(VAddr, uint8_t) override {}
    void MemoryWrite16(VAddr, uint16_t) override {}
    void MemoryWrite32(VAddr, uint32_t) override {}
    void MemoryWrite64(VAddr, uint64_t) override {}
    void MemoryWrite128(VAddr, Vector) override {}
    void AddTicks(uint64_t) override {}
    uint64_t GetTicksRemaining() override { return 0; }
    uint64_t GetCNTPCT() override { return 0; }
};

struct Usage { double commit, working, resident; };
Usage usage() {
    PROCESS_MEMORY_COUNTERS_EX m{};
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&m), sizeof m);
    // Private pages in memory: the third number leaves out what is only reserved in the page file.
    struct { PROCESS_MEMORY_COUNTERS_EX ex; SIZE_T private_working, shared_commit; } more{};
    const bool ok = GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&more), sizeof more);
    return {m.PrivateUsage / 1048576.0, m.WorkingSetSize / 1048576.0, ok ? more.private_working / 1048576.0 : -1};
}

// The system section of a timeline, or a plain list. In order of first use.
std::vector<uint64_t> locations(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    REQUIRE(in);
    std::vector<uint64_t> words(size_t(in.tellg()) / 8);
    in.seekg(0);
    in.read(reinterpret_cast<char*>(words.data()), std::streamsize(words.size() * 8));
    if (path.extension() != ".timeline") return words;
    for (size_t at = 4 + 1 + 5; at + 6 <= words.size();) {
        const size_t count = size_t(words[at + 5]);
        if (!words[at] && !words[at + 1] && !words[at + 2] && !words[at + 3]) {
            std::vector<uint64_t> out(words.begin() + at + 6, words.begin() + at + 6 + count);
            for (auto& entry : out) entry = (entry & ~0x00FFFFFF00000000ull) + 0x180000000ull;
            return out;
        }
        at += 6 + count;
    }
    REQUIRE(!"system section");
    return {};
}

int main(int argc, char** argv) {
    REQUIRE(argc >= 3);
    SetPriorityClass(GetCurrentProcess(), IDLE_PRIORITY_CLASS);
    const std::string mode = argv[1];
    const std::filesystem::path path = argv[2];
    if (mode == "purge") {
        const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_NO_BUFFERING, nullptr);
        REQUIRE(file != INVALID_HANDLE_VALUE);
        CloseHandle(file);
        return 0;
    }
    Memory memory;
    Dynarmic::ExclusiveMonitor monitor(2560);
    static uint64_t tpidrro, tpidr;
    UserConfig cfg;
    cfg.callbacks = &memory;
    cfg.global_monitor = &monitor;
    cfg.fastmem_pointer = 0x7f0000000000;
    cfg.fastmem_address_space_bits = 39;
    cfg.silently_mirror_fastmem = true;
    cfg.fastmem_guard = 1u << 20;
    cfg.fastmem_exclusive_access = true;
    cfg.recompile_on_fastmem_failure = true;
    cfg.recompile_on_exclusive_fastmem_failure = true;
    cfg.tpidrro_el0 = &tpidrro;
    cfg.tpidr_el0 = &tpidr;
    cfg.enable_cycle_counting = false;
    cfg.wall_clock_cntpct = true;
    cfg.cntfrq_el0 = 24000000;
    cfg.check_halt_on_memory_access = false;
    cfg.define_unpredictable_behaviour = true;
    cfg.code_cache_size = size_t(1536) << 20;
    auto code = CreateSharedCode(cfg);
    const std::atomic<bool> stop{false};

    uint64_t identity = 1;
    if (mode == "emit") {
        REQUIRE(argc == 6);
        cache.open(argv[3]);
        auto list = locations(argv[4]);
        list.resize(std::min<size_t>(list.size(), std::strtoull(argv[5], nullptr, 10)));
        if (const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, 7, nullptr, OPEN_EXISTING, 0, nullptr); file != INVALID_HANDLE_VALUE) {
            std::array<uint64_t, 4> header{};
            DWORD got = 0;
            REQUIRE(ReadFile(file, header.data(), sizeof header, &got, nullptr));
            CloseHandle(file);
            REQUIRE(LoadSharedCode(*code, path, identity = header[1], true));
        }
        size_t made = 0;
        for (const auto location : list) made += PrecompileSharedCode(*code, location, memory);
        REQUIRE(SaveSharedCode(*code, path, identity));
        std::printf("emitted %zu of %zu, %zu blocks after %zu\n", made, list.size(), GetSharedCodeStatistics(*code).translated,
                    GetSharedCodeStatistics(*code).loaded);
        return 0;
    }
    {
        std::array<uint64_t, 4> header{};
        const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0, nullptr);
        DWORD got = 0;
        REQUIRE(file != INVALID_HANDLE_VALUE && ReadFile(file, header.data(), sizeof header, &got, nullptr) && got == sizeof header);
        CloseHandle(file);
        identity = header[1];
    }
    const auto before = usage();
    const auto start = Clock::now();
    REQUIRE(LoadSharedCode(*code, path, identity, false));
    const double load = ms(start);
    const auto after = usage();
    const auto s = GetSharedCodeStatistics(*code);
    size_t indexed = 0;
#ifdef STORED_INDEX
    indexed = s.indexed;
#endif
    std::printf("load_ms=%.2f blocks=%zu indexed=%zu full=%d commit=+%.1f private=+%.1f working=+%.1f\n", load, s.loaded, indexed, s.full,
                after.commit - before.commit, after.resident - before.resident, after.working - before.working);
#ifdef STORED_INDEX
    if (mode == "index") {
        const auto from = Clock::now();
        const bool wrote = IndexSharedCode(*code, path, identity, stop);
        std::printf("index wrote=%d ms=%.1f\n", wrote, ms(from));
    }
#endif
    if (mode == "prepare") {
        REQUIRE(argc >= 5);
        cache.open(argv[3]);
        auto list = locations(argv[4]);
        if (argc > 5) list.resize(std::min<size_t>(list.size(), std::strtoull(argv[5], nullptr, 10)));
        // The guest code itself is in memory in a launch too.
        uint64_t sum = 0;
        for (const auto location : list) {
            uint32_t word = 0;
            cache.read(location & ((1ull << 56) - 1), &word, 1);
            sum += word;
        }
        const auto from = Clock::now();
        size_t blocks = 0, links = 0, at = 0;
        const size_t kBatch = std::getenv("BENCH_BATCH") ? std::strtoull(std::getenv("BENCH_BATCH"), nullptr, 10) : 4096;
        double first = 0;
        for (bool limited = false; at < list.size() && !limited; at += kBatch) {
            const std::vector<uint64_t> batch(list.begin() + at, list.begin() + std::min(list.size(), at + kBatch));
            const auto prepared = PrepareStoredCode(*code, batch, memory, stop);
            blocks += prepared.blocks, links += prepared.links, limited = prepared.limited;
            if (!at) first = ms(from);
        }
        const double total = ms(from);
        const auto used = usage();
        const auto t = GetSharedCodeStatistics(*code);
        std::printf("prepare_ms=%.1f first_batch_ms=%.1f listed=%zu blocks=%zu links=%zu copied=%.1f commit=+%.1f private=+%.1f working=+%.1f sum=%llx\n",
                    total, first, std::min(at, list.size()), blocks, links, t.stored_bytes_copied / 1048576.0,
                    used.commit - before.commit, used.resident - before.resident, used.working - before.working, (unsigned long long)sum);
        const auto look = Clock::now();
        const auto ran = UsedSharedCodeLocations(*code, 0x180000000, 0x280000000);
        std::printf("used_ms=%.1f used=%zu\n", ms(look), ran.size());
    }
    std::fflush(stdout);
    const auto bye = Clock::now();
    code.reset();
    std::printf("release_ms=%.1f\n", ms(bye));
}
