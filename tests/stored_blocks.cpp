// Directed load/publication races. Build with the same Dynarmic as the runner.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <cstring>
#include <dynarmic/interface/A64/a64.h>
#include <dynarmic/interface/A64/ipa_shared_code.h>
#include <dynarmic/interface/exclusive_monitor.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <random>
#include <string>
#include <thread>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

using namespace Dynarmic::A64;
#define REQUIRE(c)                                                                                                     \
    do {                                                                                                               \
        if (!(c)) {                                                                                                    \
            std::fprintf(stderr, "failed line %d: %s\n", __LINE__, #c);                                                \
            std::exit(1);                                                                                              \
        }                                                                                                              \
    } while (false)
constexpr VAddr caller = 0x1000, target = 0x2ffc, leaf = 0x4000, inline_call = 0x4040;
struct Memory final : UserCallbacks {
    Jit* running = nullptr;
    std::atomic<unsigned> phase{0};
    unsigned value = 7, other = 11;
    bool missing = false;
    std::optional<uint32_t> MemoryReadCode(VAddr pc) override {
        if (pc == caller)
            return 0x94000000u | uint32_t((target - caller) / 4); // bl
        if (pc == caller + 4 || pc == inline_call + 4)
            return 0xd4000001u; // svc
        if (pc == target)
            return 0xd503201fu; // nop
        if (pc == target + 4) {
            if (missing)
                return {};
            const auto word = 0x52800000u | (value << 5);
            if (phase.load() == 1) {
                phase.store(2);
                while (phase.load() == 2)
                    std::this_thread::yield();
            }
            return word;
        }
        if (pc == target + 8 || pc == leaf + 4)
            return 0xd65f03c0u; // ret
        if (pc == inline_call)
            return 0x97fffff0u; // bl -64
        if (pc == leaf)
            return 0x52800000u | (other << 5);
        return 0xd503201fu;
    }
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

// --- Files with an index -----------------------------------------------------
// Functions that differ in the number they return, 128 bytes apart. Every
// second one calls a leaf of its own and goes on after it: stored blocks that
// fall through into the next one, or have a leaf of half of these inside.
struct Functions final : UserCallbacks {
    static constexpr VAddr base = 0x100000, stride = 128, back = 0x1000;
    static constexpr size_t words = stride / 4;
    Jit* running = nullptr;
    std::vector<uint32_t> text;
    std::function<void(VAddr, size_t)> after_read;  // with what was copied already in the hands of the reader
    explicit Functions(size_t count) : text(count * words, 0xd4200000u) {
        for (size_t i = 0; i < count; ++i) {
            uint32_t* const f = &text[i * words];
            if (i % 2) {
                f[0] = 0xaa1e03f3u;            // mov x19, x30
                f[1] = 0x94000000u | (16 - 1); // bl leaf
                f[2] = 0x11000000u;            // add w0, w0, #0
                f[3] = 0xaa1303feu;            // mov x30, x19
                f[4] = 0xd65f03c0u;            // ret
                f[16] = 0x52800000u;           // leaf: movz w0, #0
                f[17] = i % 4 == 1 ? 0xb4000041u : 0xd65f03c0u; // cbz x1, +8 or ret
                f[18] = 0xd503201fu;           // nop
                f[19] = 0xd65f03c0u;           // ret
            } else {
                f[0] = 0x52800000u;
                f[1] = i % 4 ? 0xb4000001u | (0x7ffffu & uint32_t(-int(words) - 1)) << 5 : 0xd503201fu; // cbz x1, the one before
                f[2] = 0xd65f03c0u;
            }
            set(i, unsigned(i % 1000));
        }
    }
    size_t size() const { return text.size() / words; }
    static VAddr at(size_t i) { return base + i * stride; }
    // The word that makes the result, or the one that adds to it after the call.
    static VAddr number(size_t i) { return at(i) + (i % 2 ? 64 : 0); }
    static VAddr addend(size_t i) { return at(i) + 8; }
    void write(VAddr pc, uint32_t word) { std::atomic_ref(text[(pc - base) / 4]).store(word); }
    void set(size_t i, unsigned value) { write(number(i), 0x52800000u | (value << 5)); }
    void add(size_t i, unsigned value) { write(addend(i), 0x11000000u | (value << 10)); }
    bool MemoryReadCodeWords(VAddr pc, uint32_t* out, size_t n) override {
        for (size_t i = 0; i < n; ++i) {
            const VAddr a = pc + i * 4;
            if (a == back) out[i] = 0xd4000001u;
            else if (a >= base && (a - base) / 4 < text.size()) out[i] = std::atomic_ref(text[(a - base) / 4]).load();
            else return false;
        }
        if (after_read) after_read(pc, n);
        return true;
    }
    std::optional<uint32_t> MemoryReadCode(VAddr pc) override {
        uint32_t word;
        if (!MemoryReadCodeWords(pc, &word, 1)) return {};
        return word;
    }
    void CallSVC(uint32_t) override { running->HaltExecution(); }
    void ExceptionRaised(VAddr pc, Exception) override {
        std::fprintf(stderr, "exception at %llx\n", (unsigned long long)pc);
        std::abort();
    }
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
const std::atomic<bool> go_on{false};

Dynarmic::ExclusiveMonitor& monitor() {
    static Dynarmic::ExclusiveMonitor one(4);
    return one;
}
UserConfig config(UserCallbacks& callbacks, size_t processor = 0) {
    UserConfig conf;
    conf.callbacks = &callbacks;
    conf.global_monitor = &monitor();
    conf.processor_id = processor;
    conf.enable_cycle_counting = false;
    conf.code_cache_size = 256u << 20;
    return conf;
}
// A process: one SharedCode, and the threads that a test wants.
struct Launch {
    Functions& guest;
    UserConfig conf;
    bool loaded;
    std::unique_ptr<Jit> jit;
    Launch(Functions& guest, const std::filesystem::path& path, bool will_save) : guest(guest), conf(config(guest)) {
        conf.shared_code = CreateSharedCode(conf);
        loaded = LoadSharedCode(*conf.shared_code, path, 1, will_save);
        jit = std::make_unique<Jit>(conf);
        guest.running = jit.get();
    }
    SharedCode& code() { return *conf.shared_code; }
    SharedCodeStatistics count() { return GetSharedCodeStatistics(code()); }
    static unsigned call(Jit& jit, VAddr pc) {
        jit.ClearHalt();
        jit.SetPC(pc);
        jit.SetRegister(30, Functions::back);
        jit.SetRegister(1, 1);
        jit.Run();
        return unsigned(jit.GetRegister(0));
    }
    unsigned call(size_t i) { return call(*jit, Functions::at(i)); }
};
std::filesystem::path index_of(std::filesystem::path path) { return path += ".index"; }
std::vector<char> contents(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}
void put(const std::filesystem::path& path, const std::vector<char>& bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), std::streamsize(bytes.size()));
    REQUIRE(out.flush());
}
constexpr size_t kFunctions = 600;
// Calls all functions: each is right, whatever was loaded.
void call_all(Launch& launch, size_t from = 0, size_t to = kFunctions) {
    for (size_t i = from; i < to; ++i) {
        const unsigned result = launch.call(i);
        if (result != i % 1000) std::fprintf(stderr, "function %zu gives %u\n", i, result);
        REQUIRE(result == i % 1000);
    }
}

// The parts of a file, for damaging each kind of them.
struct Segment {
    size_t header, code, cold, constants, origins, blocks, accesses, links, end;
};
std::vector<Segment> segments_of(const std::vector<char>& file) {
    std::vector<Segment> out;
    for (size_t at = 32; at + 112 <= file.size();) {
        uint64_t h[14];
        std::memcpy(h, file.data() + at, sizeof h);
        Segment s{at, at + 112};
        s.cold = s.code + h[3], s.constants = s.cold + h[5], s.origins = s.constants + h[7] * 16, s.blocks = s.origins + h[10] * 8;
        s.accesses = s.blocks + h[11] * 56, s.links = s.accesses + h[12] * 16, s.end = s.links + h[13] * 16;
        out.push_back(s);
        at = s.end;
    }
    return out;
}

void indexed_files(const std::filesystem::path& folder) {
    shared_code_index_from = 1;
    const auto path = folder / "functions.bin", index = index_of(path);
    // More than are used, for later segments.
    Functions guest(4 * kFunctions);
    size_t first_blocks;
    {
        Launch launch(guest, path, true);
        REQUIRE(!launch.loaded);
        call_all(launch, 0, kFunctions / 2);
        REQUIRE(SaveSharedCode(launch.code(), path, 1));
        call_all(launch);
        REQUIRE(SaveSharedCode(launch.code(), path, 1));
        first_blocks = launch.count().translated;
        REQUIRE(IndexSharedCode(launch.code(), path, 1, go_on));
        REQUIRE(!IndexSharedCode(launch.code(), path, 1, go_on)); // nothing new
    }
    const auto file = contents(path), good = contents(index);
    REQUIRE(segments_of(file).size() == 2 && segments_of(file).back().end == file.size() && good.size() > 4096);
    // Expects that a launch works, and says how much of the index it used.
    const auto launch_all = [&](bool will_save = false) {
        Launch launch(guest, path, will_save);
        call_all(launch);
        REQUIRE(UsedSharedCodeLocations(launch.code(), Functions::base, Functions::at(kFunctions)).size() >= kFunctions);
        return launch.count();
    };
    const auto restore = [&] {
        put(path, file);
        put(index, good);
    };
    {
        const auto with = launch_all();
        REQUIRE(with.indexed == first_blocks && with.loaded == first_blocks && !with.translated && !with.rejected);
        std::filesystem::remove(index);
        const auto without = launch_all();
        REQUIRE(!without.indexed && without.loaded == first_blocks && !without.translated && without.reused == with.reused);
        puts("index: the same blocks with and without it");
    }
    {
        // Prepared by the worker instead of on demand.
        restore();
        std::vector<uint64_t> hints;
        for (size_t i = 0; i < kFunctions; ++i) hints.push_back(Functions::at(i));
        size_t blocks[2], links[2];
        for (int with = 0; with < 2; ++with) {
            if (!with) std::filesystem::remove(index);
            else put(index, good);
            Launch launch(guest, path, false);
            const auto p = PrepareStoredCode(launch.code(), hints, guest, go_on);
            blocks[with] = p.blocks, links[with] = p.links;
            std::printf("index %d: prepared %zu links %zu\n", with, p.blocks, p.links);
            call_all(launch);
            REQUIRE(!launch.count().translated && launch.count().indexed == (with ? first_blocks : 0));
        }
        REQUIRE(blocks[0] >= kFunctions && blocks[0] == blocks[1] && links[0] && links[0] == links[1]);
        puts("index: prepared the same");
    }
    std::mt19937 random(2300);
    {
        // One bit of the index. Its head has a checksum; an entry of the table only leads to nothing or elsewhere.
        uint64_t h[11];
        std::memcpy(h, good.data(), sizeof h);
        const size_t table = good.size() - size_t(h[8]) * 4;
        size_t missed = 0;
        for (int i = 0; i < 160; ++i) {
            auto bad = good;
            const bool head = i % 2;
            const size_t used = size_t(88 + h[5] * 112 + h[10] * 8 + ((h[4] + 4095) / 4096 + (h[6] + 63) / 64) * 4);
            const size_t at = head ? random() % used : table + random() % (good.size() - table);
            bad[at] ^= char(1 << random() % 8);
            put(index, bad);
            const auto s = launch_all();
            REQUIRE(s.loaded == first_blocks && (head ? !s.indexed && !s.translated : s.indexed == first_blocks));
            missed += s.translated;
        }
        REQUIRE(missed);
        for (const char fill : {char(0), char(0xff), char(0x55)}) {
            auto bad = good;
            std::fill(bad.begin() + table, bad.end(), fill);
            put(index, bad);
            launch_all();
        }
        for (const size_t size : {size_t(0), size_t(1), size_t(87), size_t(88), size_t(4096), table, good.size() - 4, good.size() - 1}) {
            put(index, {good.begin(), good.begin() + size});
            REQUIRE(!launch_all().indexed);
        }
        puts("index: damaged and cut ones");
    }
    {
        // The writer removes one that it cannot use, and makes another.
        put(index, {good.begin(), good.end() - 4});
        Launch launch(guest, path, true);
        REQUIRE(!launch.count().indexed && !std::filesystem::exists(index));
        call_all(launch);
        REQUIRE(IndexSharedCode(launch.code(), path, 1, go_on) && contents(index) == good);
        const std::atomic<bool> stopped{true};
        std::filesystem::remove(index);
        Launch again(guest, path, true);
        REQUIRE(!IndexSharedCode(again.code(), path, 1, stopped) && !std::filesystem::exists(index));
        REQUIRE(!std::filesystem::exists(index.string() + ".tmp"));
        REQUIRE(IndexSharedCode(again.code(), path, 1, go_on));
        puts("index: made again");
    }
    {
        // The index says that the file is whole, and it no longer is: a power failure, a bad disk, an editor.
        size_t lost = 0;
        for (int i = 0; i < 240; ++i) {
            auto bad = file;
            const auto parts = segments_of(file);
            const auto& s = parts[random() % parts.size()];
            const std::pair<size_t, size_t> kinds[] = {{s.code, s.cold}, {s.cold, s.constants}, {s.constants, s.origins},
                                                       {s.origins, s.blocks}, {s.blocks, s.accesses}, {s.links, s.end}};
            const auto [from, to] = kinds[i % 6];
            if (from == to) continue;
            const size_t at = from + random() % (to - from);
            if (i < 120) bad[at] ^= char(1 << random() % 8);
            else std::fill(bad.begin() + at, bad.begin() + std::min(to, at + 4096), char(0)); // never written
            if (bad == file) continue;
            put(path, bad);
            put(index, good);
            const auto s1 = launch_all();
            lost += s1.translated;
            // Whoever found it took the index away: the next launch looks at everything.
            if (s1.indexed && s1.translated) REQUIRE(!std::filesystem::exists(index));
        }
        REQUIRE(lost);
        // All but the headers.
        auto bad = file;
        for (const auto& s : segments_of(file)) std::fill(bad.begin() + s.code, bad.begin() + s.end, char(0));
        put(path, bad);
        put(index, good);
        REQUIRE(launch_all().translated);
        puts("index: of a file that was damaged later");
    }
    {
        // Another file, and this one cut, replaced and written anew.
        const auto one = segments_of(file)[0].end;
        const std::vector<char> shorter(file.begin(), file.begin() + one);
        for (const auto& now : {shorter, std::vector<char>(file.begin(), file.end() - 1), std::vector<char>(file.begin(), file.begin() + one + 50)}) {
            put(path, now);
            put(index, good);
            const auto s = launch_all();
            REQUIRE(!s.indexed && s.loaded < first_blocks && s.translated);
        }
        put(path, shorter);
        put(index, good);
        {
            // Another second segment, as long as the first one or longer.
            Launch launch(guest, path, true);
            call_all(launch, kFunctions, 3 * kFunctions);
            REQUIRE(SaveSharedCode(launch.code(), path, 1));
        }
        const auto other = contents(path);
        put(index, good);
        REQUIRE(!launch_all().indexed);
        {
            Launch launch(guest, path, true);
            REQUIRE(IndexSharedCode(launch.code(), path, 1, go_on));
        }
        const auto others = contents(index);
        put(path, file); // restored from a copy
        put(index, others);
        REQUIRE(!launch_all().indexed);
        put(path, other);
        REQUIRE(launch_all().indexed);
        restore();
        REQUIRE(launch_all().indexed == first_blocks);
        // Another translator.
        auto header = file;
        header[8] ^= 2;
        put(path, header);
        Launch launch(guest, path, false);
        REQUIRE(!launch.loaded && !launch.count().indexed);
        puts("index: of another file");
    }
    {
        // What was added after the index, a newer block for a location it has among them.
        restore();
        size_t loaded;
        {
            Launch launch(guest, path, true);
            guest.set(10, 777);
            guest.set(11, 778);
            REQUIRE(launch.call(10) == 777 && launch.call(11) == 778 && launch.count().rejected >= 2);
            guest.set(12, 779);
            REQUIRE(launch.call(12) == 779);
            call_all(launch, kFunctions, kFunctions + 200);
            REQUIRE(launch.count().indexed == first_blocks);
            REQUIRE(SaveSharedCode(launch.code(), path, 1));
            loaded = first_blocks + launch.count().translated;
        }
        const auto longer = contents(path);
        REQUIRE(longer.size() > file.size() && std::equal(file.begin(), file.end(), longer.begin()));
        for (int with = 0; with < 2; ++with) {
            if (!with) std::filesystem::remove(index);
            else put(index, good);
            Launch launch(guest, path, false);
            REQUIRE(launch.count().loaded == loaded && launch.count().indexed == (with ? first_blocks : 0));
            REQUIRE(launch.call(10) == 777 && launch.call(11) == 778 && launch.call(12) == 779);
            call_all(launch, 13, kFunctions + 200);
            REQUIRE(!launch.count().translated && !launch.count().rejected);
        }
        for (size_t i = 10; i < 13; ++i) guest.set(i, unsigned(i));
        {
            // The newer ones do not match now. The older ones in the index would, but a location has one stored block.
            Launch launch(guest, path, false);
            call_all(launch);
            REQUIRE(launch.count().rejected >= 2 && launch.count().translated >= 3);
        }
        {
            Launch launch(guest, path, true);
            shared_code_index_from = 1000000;
            REQUIRE(!IndexSharedCode(launch.code(), path, 1, go_on));
            shared_code_index_from = 1;
            REQUIRE(IndexSharedCode(launch.code(), path, 1, go_on));
        }
        REQUIRE(launch_all().indexed == loaded);
        {
            // Nearly every launch adds a few blocks. The index stays and is used, and is only made again when they are many.
            put(path, file);
            put(index, good);
            shared_code_index_from = 64;
            size_t now = first_blocks, made = 0;
            for (size_t i = 0; i < 40; ++i) {
                Launch launch(guest, path, true);
                const auto s = launch.count();
                const size_t many = std::max<size_t>(shared_code_index_from / 2, s.indexed / 32);
                REQUIRE(s.loaded == now && s.indexed >= first_blocks && now - s.indexed < many);
                call_all(launch, kFunctions + i * 4, kFunctions + i * 4 + 4);
                REQUIRE(SaveSharedCode(launch.code(), path, 1));
                now += launch.count().translated;
                const bool wrote = IndexSharedCode(launch.code(), path, 1, go_on);
                REQUIRE(wrote == (now - s.indexed >= many));
                made += wrote;
            }
            REQUIRE(made && made <= (now - first_blocks) / 32);
            REQUIRE(launch_all().loaded == now);
            shared_code_index_from = 1;
        }
        // A torn end: the writer copies the good part and goes on after it.
        auto torn = longer;
        torn.insert(torn.end(), longer.begin() + segments_of(longer)[2].header, longer.end() - 30);
        put(path, torn);
        put(index, good);
        {
            Launch launch(guest, path, true);
            REQUIRE(launch.count().indexed == first_blocks && launch.count().loaded == loaded);
            call_all(launch, 13);
            call_all(launch, 2 * kFunctions, 2 * kFunctions + 9);
            REQUIRE(SaveSharedCode(launch.code(), path, 1));
        }
        const auto mended = contents(path);
        REQUIRE(std::equal(longer.begin(), longer.end(), mended.begin()) && segments_of(mended).back().end == mended.size());
        REQUIRE(launch_all().loaded > loaded);
        puts("index: of a file that has grown");
    }
    {
        // The guest has other code when the block is first used, and later the old code again.
        restore();
        Launch launch(guest, path, false);
        for (const size_t i : {20, 21, 23}) i == 23 ? guest.add(i, 5) : guest.set(i, 900);
        REQUIRE(launch.call(20) == 900 && launch.call(21) == 900 && launch.call(23) == 23 + 5);
        const auto before = launch.count();
        REQUIRE(before.rejected >= 3 && before.translated >= 3);
        // Enough others that the directory is made anew, more than once.
        size_t made = 0;
        for (size_t i = 0; i < guest.size(); ++i)
            for (size_t word = 0; word < (i % 2 ? 5 : 3); ++word)
                for (uint64_t mode = 1; mode < 16; ++mode) // FPCR
                    made += PrecompileSharedCode(launch.code(), Functions::at(i) + word * 4 | mode << 59, guest);
        REQUIRE(made > 60000);
        for (const size_t i : {20, 21, 23}) {
            i == 23 ? guest.add(i, 0) : guest.set(i, unsigned(i));
            InvalidateSharedCode(launch.code(), Functions::at(i), Functions::stride);
        }
        const auto reused = launch.count().reused, rejected = launch.count().rejected;
        REQUIRE(launch.call(20) == 20 && launch.call(21) == 21 && launch.call(23) == 23);
        REQUIRE(launch.count().rejected == rejected && launch.count().reused == reused);
        call_all(launch);
        puts("index: a rejected block stays rejected");
    }
    {
        // Guest code replaced while a stored block is compared with it: after its words were read, before it is
        // published. The first block, the leaf, and what a call goes on into; on demand and by the worker.
        restore();
        for (const bool worker : {false, true})
            for (int with = 0; with < 2; ++with)
                for (const size_t i : {30, 31, 33}) {
                    if (!with) std::filesystem::remove(index);
                    else put(index, good);
                    Launch launch(guest, path, false);
                    const VAddr pc = i == 33 ? Functions::addend(i) : Functions::number(i);
                    unsigned changes = 0;
                    guest.after_read = [&](VAddr start, size_t n) {
                        if (pc < start || pc >= start + n * 4 || changes++) return;
                        i == 33 ? guest.add(i, 500) : guest.set(i, 500);
                        InvalidateSharedCode(launch.code(), pc & ~VAddr(63), 64);
                    };
                    if (worker) PrepareStoredCode(launch.code(), {Functions::at(i), Functions::number(i)}, guest, go_on);
                    else launch.call(i);
                    REQUIRE(changes);
                    guest.after_read = {};
                    REQUIRE(launch.call(i) == (i == 33 ? 533u : 500u));
                    i == 33 ? guest.add(i, 0) : guest.set(i, unsigned(i));
                    InvalidateSharedCode(launch.code(), pc, 4);
                    call_all(launch);
                }
        // So many invalidations elsewhere that they no longer say what changed. It must neither hang nor lose the block.
        Launch launch(guest, path, false);
        for (size_t i = 40; i < 60; ++i) {
            int floods = 1 + int(i % 7);
            guest.after_read = [&](VAddr, size_t) {
                if (floods-- > 0)
                    for (int j = 0; j < 1100; ++j) InvalidateSharedCode(launch.code(), 0x7000000, 4);
            };
            REQUIRE(launch.call(i) == i);
        }
        guest.after_read = {};
        call_all(launch);
        puts("index: guest code replaced during the comparison");
    }
    {
        // A folder or files that cannot be written.
        put(path, file);
        std::filesystem::remove(index);
        std::filesystem::create_directory(index.string() + ".tmp");
        {
            Launch launch(guest, path, true);
            REQUIRE(!IndexSharedCode(launch.code(), path, 1, go_on));
            call_all(launch);
        }
        std::filesystem::remove(index.string() + ".tmp");
        SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_READONLY);
        {
            Launch launch(guest, path, true);
            REQUIRE(!IndexSharedCode(launch.code(), path, 1, go_on) && !std::filesystem::exists(index));
            call_all(launch);
        }
        SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
        put(index, {good.begin(), good.end() - 4});
        SetFileAttributesW(index.c_str(), FILE_ATTRIBUTE_READONLY);
        REQUIRE(!launch_all(true).indexed);
        SetFileAttributesW(index.c_str(), FILE_ATTRIBUTE_NORMAL);
        restore();
        SetFileAttributesW(index.c_str(), FILE_ATTRIBUTE_READONLY);
        SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_READONLY);
        REQUIRE(launch_all().indexed == first_blocks);
        SetFileAttributesW(index.c_str(), FILE_ATTRIBUTE_NORMAL);
        SetFileAttributesW(path.c_str(), FILE_ATTRIBUTE_NORMAL);
        puts("index: nothing can be written");
    }
}

// Threads that run functions, one that prepares them and one that replaces them.
void guest_code_changes(const std::filesystem::path& folder) {
    shared_code_index_from = 1;
    const auto path = folder / "changing.bin", index = index_of(path), away = folder / "away";
    Functions guest(4 * kFunctions);
    {
        Launch launch(guest, path, true);
        call_all(launch);
        REQUIRE(SaveSharedCode(launch.code(), path, 1) && IndexSharedCode(launch.code(), path, 1, go_on));
    }
    // The same from other threads, all the time. A call that begins after a change was announced sees it.
    for (int round = 0; round < 24; ++round) {
        const bool with = round % 3 != 2;
        if (!with) std::filesystem::rename(index, away);
        UserConfig conf = config(guest);
        conf.shared_code = CreateSharedCode(conf);
        REQUIRE(LoadSharedCode(*conf.shared_code, path, 1, false));
        constexpr size_t kChanging = 64;
        std::array<std::atomic<unsigned>, kChanging> announced{};
        std::atomic<bool> stop{false};
        const auto runner = [&](size_t processor, unsigned seed) {
            // Its own Jit to halt, and the text of all.
            struct Shared final : UserCallbacks {
                Functions& of;
                Jit* running = nullptr;
                explicit Shared(Functions& of) : of(of) {}
                std::optional<uint32_t> MemoryReadCode(VAddr pc) override { return of.MemoryReadCode(pc); }
                bool MemoryReadCodeWords(VAddr pc, uint32_t* out, size_t n) override { return of.MemoryReadCodeWords(pc, out, n); }
                void CallSVC(uint32_t) override { running->HaltExecution(); }
                void ExceptionRaised(VAddr pc, Exception) override { of.ExceptionRaised(pc, Exception{}); }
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
            } own(guest);
            UserConfig mine = conf;
            mine.callbacks = &own;
            mine.processor_id = processor;
            Jit jit(mine);
            own.running = &jit;
            std::mt19937 pick(seed);
            while (!stop) {
                const size_t i = pick() % kChanging;
                const unsigned least = announced[i].load();
                const unsigned got = Launch::call(jit, Functions::at(i));
                if (got < least) std::fprintf(stderr, "function %zu gave %u after %u\n", i, got, least);
                REQUIRE(got >= least);
            }
        };
        std::vector<std::thread> threads;
        for (size_t t = 0; t < 2; ++t) threads.emplace_back(runner, t, unsigned(round * 10 + t));
        threads.emplace_back([&] {
            std::vector<uint64_t> hints;
            for (size_t i = 0; i < kFunctions; ++i) hints.push_back(Functions::at(i)), hints.push_back(Functions::number(i));
            std::shuffle(hints.begin(), hints.end(), std::mt19937(round));
            while (!stop) PrepareStoredCode(*conf.shared_code, hints, guest, stop);
        });
        std::mt19937 pick(round);
        std::array<unsigned, kChanging> numbers{}, addends{};
        for (unsigned step = 1; step < 400; ++step) {
            const size_t i = pick() % kChanging;
            if (i % 2 && step % 2) {
                guest.add(i, addends[i] = step);
                InvalidateSharedCode(*conf.shared_code, Functions::addend(i), 4);
            } else {
                guest.set(i, numbers[i] = 1000 + step);
                InvalidateSharedCode(*conf.shared_code, Functions::number(i), 4);
            }
            announced[i] = numbers[i] + addends[i]; // both only grow
            if (step % 16 == 0) Sleep(1);
        }
        stop = true;
        for (auto& thread : threads) thread.join();
        for (size_t i = 0; i < kChanging; ++i) {
            guest.set(i, unsigned(i));
            if (i % 2) guest.add(i, 0);
        }
        if (!with) std::filesystem::rename(away, index);
    }
    puts("index: guest code replaced by other threads");
}

// One process adds to a file and renews its index while others load it.
void several_processes(const std::filesystem::path& folder, const char* self) {
    shared_code_index_from = 1;
    const auto path = folder / "shared.bin";
    Functions guest(4 * kFunctions);
    const auto start = [&](unsigned number) {
        std::wstring command = L"\"" + std::filesystem::path(self).wstring() + L"\" \"" + folder.wstring() + L"\" reader " + std::to_wstring(number);
        STARTUPINFOW si{sizeof si};
        PROCESS_INFORMATION pi{};
        REQUIRE(CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | IDLE_PRIORITY_CLASS, nullptr, nullptr, &si, &pi));
        CloseHandle(pi.hThread);
        return pi.hProcess;
    };
    {
        Launch launch(guest, path, true);
        call_all(launch, 0, 50);
        REQUIRE(SaveSharedCode(launch.code(), path, 1) && IndexSharedCode(launch.code(), path, 1, go_on));
    }
    std::vector<HANDLE> readers;
    for (unsigned i = 0; i < 2; ++i) readers.push_back(start(i));
    size_t written = 0;
    for (size_t round = 0, at = 50; round < 60; ++round) {
        Launch launch(guest, path, true);
        REQUIRE(launch.loaded);
        for (int part = 0; part < 3; ++part, at += 5) {
            call_all(launch, at, at + 5);
            REQUIRE(SaveSharedCode(launch.code(), path, 1));
            written += IndexSharedCode(launch.code(), path, 1, go_on);
        }
    }
    put(folder / "stop", {});
    for (const HANDLE reader : readers) {
        DWORD code = 1;
        REQUIRE(WaitForSingleObject(reader, 60000) == WAIT_OBJECT_0 && GetExitCodeProcess(reader, &code) && !code);
        CloseHandle(reader);
    }
    REQUIRE(written >= 20);
    std::printf("index: replaced %zu times under two readers\n", written);
}
int reader(const std::filesystem::path& folder) {
    Functions guest(4 * kFunctions);
    size_t launches = 0, indexed = 0;
    std::unique_ptr<Launch> before; // keeps its views while the next one loads
    for (; !std::filesystem::exists(folder / "stop") || launches < 20; ++launches) {
        auto launch = std::make_unique<Launch>(guest, folder / "shared.bin", false);
        REQUIRE(launch->loaded);
        call_all(*launch, 0, 200);
        indexed += launch->count().indexed != 0;
        if (before) {
            guest.running = before->jit.get();
            call_all(*before, 0, 200);
        }
        before = std::move(launch);
    }
    REQUIRE(indexed);
    return 0;
}

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    if (argc >= 3 && !std::strcmp(argv[2], "reader")) return reader(argv[1]);
    if (argc == 3 && !std::strcmp(argv[2], "index")) {
        const std::filesystem::path folder = argv[1];
        REQUIRE(std::filesystem::create_directory(folder));
        indexed_files(folder);
        guest_code_changes(folder);
        several_processes(folder, argv[0]);
        std::filesystem::remove_all(folder);
        puts("index tests passed");
        return 0;
    }
    REQUIRE(argc == 2 || argc == 3);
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
    const std::vector<uint64_t> hints{caller, caller + 4, target, inline_call, caller, 0x8000};
    {
        auto code = CreateSharedCode(conf);
        for (size_t i = 0; i < 4; ++i)
            PrecompileSharedCode(*code, hints[i], mem); // false for what a block goes on into: it came with that block
        REQUIRE(GetSharedCodeStatistics(*code).translated == 4);
        REQUIRE(SaveSharedCode(*code, path, 1));
    }
    {
        // A file with as many blocks as a launch loads, then one with room.
        auto contents = [&] {
            std::vector<char> bytes(std::filesystem::file_size(path));
            std::ifstream(path, std::ios::binary).read(bytes.data(), std::streamsize(bytes.size()));
            return bytes;
        };
        const auto original = contents();
        // Loads at most `limit` blocks, adds those at `pcs` and saves.
        auto launch = [&](size_t limit, std::vector<uint64_t> pcs, bool full, size_t loaded) {
            shared_code_load_limit = limit;
            auto code = CreateSharedCode(conf);
            REQUIRE(LoadSharedCode(*code, path, 1, true));
            const auto s = GetSharedCodeStatistics(*code);
            REQUIRE(s.full == full && s.loaded == loaded);
            for (const auto pc : pcs)
                REQUIRE(PrecompileSharedCode(*code, pc, mem));
            REQUIRE(SaveSharedCode(*code, path, 1));
        };
        const size_t limit = shared_code_load_limit;
        auto stored = [&] {
            shared_code_load_limit = limit;
            auto code = CreateSharedCode(conf);
            REQUIRE(LoadSharedCode(*code, path, 1, false));
            return GetSharedCodeStatistics(*code).loaded;
        };
        const size_t first = stored();
        launch(limit, {0x8000, 0xa000}, false, first);
        const auto longer = contents();
        REQUIRE(stored() == first + 2 && longer.size() > original.size() && std::equal(original.begin(), original.end(), longer.begin()));
        launch(first, {0x9000}, true, first); // nothing behind the first segment can be loaded
        REQUIRE(contents() == longer);
        launch(first + 1, {0x9000}, false, first); // the second one is too long, but not what replaces it
        REQUIRE(stored() == first + 1 && contents().size() < longer.size());
        shared_code_load_limit = limit;
        std::ofstream(path, std::ios::binary | std::ios::trunc).write(original.data(), std::streamsize(original.size()));
        puts("a full file stays as it is");
    }
    // Optional first case for incremental checks.
    const int first = argc == 3 ? std::atoi(argv[2]) : 0;
    REQUIRE(first >= 0 && first < 7);
    for (int test = first; test < 7; ++test) {
        conf.shared_code.reset();
        conf.shared_code = CreateSharedCode(conf);
        auto& code = *conf.shared_code;
        REQUIRE(LoadSharedCode(code, path, 1, false));
        Jit jit(conf);
        mem.running = &jit;
        mem.value = 7;
        mem.other = 11;
        auto run = [&](uint64_t pc, unsigned expected) {
            jit.ClearHalt();
            jit.SetPC(pc);
            jit.SetRegister(0, 0);
            jit.Run();
            REQUIRE(jit.GetRegister(0) == expected);
        };
        if (test == 6) {
            // Stop while the first requested block is still reading guest
            // code. Neither it nor a later block in the batch should publish.
            stop = false;
            mem.phase = 1;
            PreparedCode p{};
            std::thread worker([&] { p = PrepareStoredCode(code, {target, inline_call}, mem, stop); });
            for (unsigned i = 0; mem.phase != 2; ++i) {
                REQUIRE(i < 5000);
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            stop = true;
            mem.phase = 3;
            worker.join();
            REQUIRE(!p.blocks && !p.links);
            REQUIRE(UsedSharedCodeLocations(code, 0, 0x8000).empty());
            run(caller, 7);
            puts("test 6: cancellation during verification leaves demand lookup intact");
            continue;
        }
        if (test == 5) {
            // Force Link through a stored stub. Retire the destination
            // after the guest thread has fetched its old instruction,
            // while Verify still holds a reference to the loaded record.
            stop = false;
            REQUIRE(PrepareStoredCode(code, {caller, caller + 4}, mem, stop).blocks == 2);
            mem.phase = 1;
            std::thread writer([&] {
                for (unsigned i = 0; mem.phase != 2; ++i) {
                    REQUIRE(i < 5000);
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                InvalidateSharedCode(code, target + 4, 4);
                mem.value = 19;
                mem.phase = 3;
            });
            run(caller, 19);
            writer.join();
            REQUIRE(GetSharedCodeStatistics(code).translated == 1);
            puts("test 5: demand verification raced with invalidation");
            continue;
        }
        PreparedCode p{};
        if (test == 1)
            mem.value = 9; // outdated on the second page
        if (test == 2)
            mem.missing = true;
        if (test == 3)
            mem.phase = 1;
        if (test == 4)
            stop = true;
        std::thread worker([&] { p = PrepareStoredCode(code, hints, mem, stop); });
        if (test == 3) {
            for (unsigned i = 0; mem.phase != 2; ++i) {
                REQUIRE(i < 5000);
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            InvalidateSharedCode(code, target + 4, 4);
            mem.value = 17;
            run(caller, 17);
            mem.phase = 3;
        }
        worker.join();
        std::printf("test %d: prepared %zu links %zu\n", test, p.blocks, p.links);
        if (test == 0)
            REQUIRE(p.blocks == 4 && p.links); // the block after the call needs none
        if (test == 1 || test == 2 || test == 3)
            REQUIRE(p.blocks == 3);
        if (test == 4)
            REQUIRE(!p.blocks && !p.links);
        mem.missing = false;
        run(caller, mem.value);
        if (test == 1)
            REQUIRE(GetSharedCodeStatistics(code).rejected == 1);
        run(inline_call, 11);
        InvalidateSharedCode(code, leaf, 4);
        mem.other = 23;
        run(inline_call, 23);
        InvalidateSharedCode(code, target + 4, 4);
        mem.value = 31;
        run(caller, 31);
    }
    puts("stored block tests passed");
}
