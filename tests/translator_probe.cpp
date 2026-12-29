// Differential tests of the shared A64 JIT. No guest runtime or compiler.
// Run in a scratch directory: translator-probe [first seed [count [fast|precise]]].
// The reference decodes the actual words, without using Dynarmic IR or the
// guest memory callbacks. Each case ends at SVC or at its first data abort.
#include "guest_memory.h"
#include "layout.h"
#include <dynarmic/interface/A64/a64.h>
#include <dynarmic/interface/A64/ipa_shared_code.h>
#include <dynarmic/interface/exclusive_monitor.h>

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <random>
#include <string>
#include <thread>

// windef.h defines these two as nothing.
#undef far
#undef near

namespace {
using namespace Dynarmic::A64;
using Memory = ipa::GuestMemory;
using u64 = uint64_t;
using u32 = uint32_t;
constexpr u64 page = Memory::kPage, endVA = Memory::kAddressLimit;
constexpr u64 text = 0x190000000, ram = 0x310000000, sparse = 0x410000000;
constexpr u64 ro = ram + 4 * page, hole = ram + 6 * page;
constexpr u32 stop = 0xd4000001, ret = 0xd65f03c0, nop = 0xd503201f;
constexpr u32 up = 1 << 22;

struct State {
    std::array<u64, 32> x{}; // x[31] is SP; no generated instruction uses ZR as data.
    u64 pc = 0, far = 0;
    u32 flags = 0, fpcr = 0;
    int fault = 0; // 1 read, 2 write
};

struct Program {
    u64 seed;
    const char* name;
    State initial;
    std::vector<u32> words;
    bool abort = false;
    bool patch = false;
    bool firstTouch = false;
    void emit(u32 word) { words.push_back(word); }
    void pad(size_t n) { words.resize(n, nop); }
};

const Program* current;
const char* phase = "setup";
[[noreturn]] void fail(const char* what, u64 expected = 0, u64 actual = 0, u64 at = 0) {
    std::fprintf(stderr, "%s: %s at %llx expected=%llx got=%llx\n", phase, what, at, expected, actual);
    if (current) {
        std::fprintf(stderr, "seed=%llu %s pc=%llx\n", current->seed, current->name, current->initial.pc);
        for (auto w : current->words) std::fprintf(stderr, "%08x ", w);
        std::fprintf(stderr, "\n");
    }
    std::exit(1);
}
void check(bool ok, const char* what) { if (!ok) fail(what); }
void equal(const char* what, u64 expected, u64 actual, u64 at = 0) {
    if (expected != actual) fail(what, expected, actual, at);
}

struct Reference : State {
    std::map<u64, std::vector<uint8_t>> pages;
    u64 steps = 0, firstAddr = 0;
    bool firstStore = false;
    explicit Reference(const Program& p) : State(p.initial) {
        for (u64 a : {u64(0), endVA - page, ram, ram + page, ram + 2*page, ro - page, ro, hole - page, x[26]})
            pages[a].resize(page);
        auto& stack = pages.at(ram + page);
        for (size_t i = 0; i < page; ++i) stack[i] = uint8_t(i * 37 + p.seed);
        auto& code = pages[pc];
        code.resize(page);
        std::memcpy(code.data(), p.words.data(), p.words.size() * 4);
    }

    bool access(u64 addr, void* bytes, size_t size, bool store) {
        if (addr >= sparse && addr < sparse + (256ull << 20) && !firstAddr) {
            firstAddr = addr;
            firstStore = store;
        }
        for (size_t i = 0; i < size; ++i) {
            const auto base = (addr + i) & ~(page - 1);
            if (!pages.contains(base) || (store && base == ro)) {
                far = addr + i;
                fault = store ? 2 : 1;
                return false;
            }
        }
        if ((addr & (page - 1)) + size > page) {
            size_t first = page - (addr & (page - 1));
            return access(addr, bytes, first, store) &&
                   access(addr + first, static_cast<uint8_t*>(bytes) + first, size - first, store);
        }
        auto* ptr = pages.at(addr & ~(page - 1)).data() + (addr & (page - 1));
        if (store) std::memcpy(ptr, bytes, size);
        else std::memcpy(bytes, ptr, size);
        return true;
    }

    void run() {
        u64 d0 = 0;
        while (++steps < 100000) {
            u32 w;
            check(access(pc, &w, 4, false), "reference fetch");
            const unsigned t = w & 31, n = (w >> 5) & 31, m = (w >> 10) & 31;
            u64 next = pc + 4;
            if (w == stop) { pc = next; return; }
            if ((w & 0xfe000000) == 0xa8000000) { // 64-bit pair
                const auto mode = (w >> 23) & 3;
                const u64 off = (int32_t(w << 10) >> 25) * 8;
                const u64 base = x[n], addr = mode == 1 ? base : base + off;
                if (w & (1 << 22)) {
                    std::array<u64, 2> data;
                    if (!access(addr, data.data(), 16, false)) return;
                    x[t] = data[0];
                    x[m] = data[1];
                } else if (!access(addr, &x[t], 8, true) || !access(addr + 8, &x[m], 8, true)) {
                    return;
                }
                if (mode != 2) x[n] = base + off;
            } else if ((w & 0x3e000000) == 0x38000000) { // unsigned scaled or signed unscaled
                const unsigned size = 1u << (w >> 30);
                const u64 off = w & (1 << 24) ? u64((w >> 10) & 4095) * size : u64(int32_t(w << 11) >> 23);
                const bool load = w & (1 << 22);
                u64 data = load ? 0 : x[t];
                if (!access(x[n] + off, &data, size, !load)) return;
                if (load) x[t] = data;
            } else if ((w & 0x9f000000) == 0x91000000) {
                u64 k = (w >> 10) & 4095;
                if (w & (1 << 22)) k <<= 12;
                const u64 lhs = x[n];
                x[t] = w & (1 << 30) ? x[n] - k : x[n] + k;
                if (w & (1 << 29)) { // only ADDS with nonnegative immediate
                    flags = u32(x[t] >> 63) << 31 | u32(!x[t]) << 30 | u32(x[t] < lhs) << 29 |
                            u32(!(lhs >> 63) && (x[t] >> 63)) << 28;
                }
            } else if ((w & 0xfffffc00) == 0xca000000) {
                x[t] = x[n] ^ x[0];
            } else if ((w & 0x9f000000) == 0x90000000) {
                x[t] = (pc & ~4095ull) + (((w >> 5 & 0x7ffff) << 2 | (w >> 29 & 3)) * 4096ull);
            } else if ((w & 0x7c000000) == 0x14000000) {
                if (w >> 31) x[30] = next;
                next = pc + (int32_t(w << 6) >> 4);
            } else if ((w & 0xff000000) == 0xb4000000) {
                if (!x[t]) next = pc + (int32_t(w << 8) >> 11);
            } else if ((w & 0xfe000000) == 0xd6000000) {
                auto target = x[n];
                if ((w & 0xfffffc1f) == 0xd63f0000) x[30] = next;
                next = target;
            } else if ((w & 0xffffffe0) == 0xd51b4400) {
                fpcr = u32(x[t]);
            } else if (w == 0x1e6c1000) { // fmov d0, #0.5
                d0 = 0x3fe0000000000000;
            } else if (w == 0x1e67c000) { // frinti d0, d0 (only input is 0.5)
                equal("FRINTI input", 0x3fe0000000000000, d0);
                d0 = fpcr == up ? 0x3ff0000000000000 : 0;
            } else if ((w & 0xffffffe0) == 0x9e660000) {
                x[t] = d0; // fmov Xt, d0
            } else if (w != nop && (w & 0xffffffe0) != 0xd50b7520 && w != 0xd5033fdf) {
                fail("unmodelled instruction", 0, w, pc);
            }
            pc = next;
        }
        fail("reference step limit");
    }
};

// mode 1 = post-index, 2 = offset, 3 = pre-index. Never generate
// constrained-unpredictable writeback overlap or identical LDP destinations.
u32 pair(bool load, unsigned a, unsigned b, unsigned base, int units, unsigned mode = 2) {
    return 0xa8000000 | mode << 23 | u32(load) << 22 | (units & 127) << 15 | b << 10 | base << 5 | a;
}
u32 mem(bool load, unsigned reg, unsigned base, int off, unsigned scale = 3) {
    u32 w = 0x38000000 | scale << 30 | u32(load) << 22 | base << 5 | reg;
    if (off < 0 || (off & ((1 << scale) - 1))) return w | (off & 511) << 12;
    return w | 1 << 24 | (off >> scale) << 10;
}
u32 add(unsigned reg, unsigned base, int k) {
    return (k < 0 ? 0xd1000000 : 0x91000000) | std::abs(k) << 10 | base << 5 | reg;
}
u32 branch(size_t from, size_t to, bool link = true) {
    return (link ? 0x94000000 : 0x14000000) | u32((to - from) & 0x3ffffff);
}
u32 br(unsigned reg, bool link = false) { return (link ? 0xd63f0000 : 0xd61f0000) | reg << 5; }

void generate(std::vector<Program>& out, u64 seed) {
    std::mt19937_64 rng(seed);
    auto pick = [&](unsigned n) { return unsigned(rng() % n); };
    auto start = [&](const char* name) -> Program& {
        const auto i = out.size();
        auto& p = out.emplace_back(Program{seed, name});
        for (auto& x : p.initial.x) x = rng();
        p.initial.x[31] = ram + page + page/2;
        p.initial.x[26] = sparse + i * 0x10000;
        p.initial.pc = text + i * page;
        p.initial.flags = pick(16) << 28;
        return p;
    };
    {
        auto& p = start("pairs");
        p.initial.x[31] += pick(16);
        p.initial.x[28] = ram + page + 640;
        p.emit(pair(false, 15, 16, 31, -2, 3));
        p.emit(pair(true, 29, 30, 31, 2, 1));
        for (int i = 0; i < 32; ++i) {
            unsigned a = pick(26), b = (a + 1 + pick(25)) % 26;
            int offset = int(pick(128)) - 64;
            unsigned mode = 1 + pick(3);
            p.emit(pair(pick(2), a, b, 31, offset, mode));
            p.emit(mem(pick(2), pick(26), 31, int(pick(512)) - 256, pick(4)));
            if (i % 4 == 0) {
                p.emit(add(27, 28, pick(256)));
                p.emit(pair(false, 27, b, 27, offset));
                p.emit(pair(true, a, 27, 27, offset));
            }
        }
        p.emit(stop);
    }
    {
        auto& p = start("displacements");
        p.initial.x[27] = ram + 1024;
        for (int i = 0; i < 24; ++i) {
            p.emit(mem(pick(2), pick(25), 27, -1 - int(pick(256)), pick(4)));
            p.emit(mem(pick(2), pick(25), 27, 8 * (4000 + pick(96))));
            if (i % 4 == 0) p.emit(add(27, 27, 1 + pick(511)));
        }
        p.emit(stop);
    }
    for (bool high : {false, true}) {
        // Valid effective addresses even when the register starts outside
        // the window. The masked base plus displacement lands in a guard.
        auto& p = start(high ? "upper page" : "lower page");
        p.initial.x[27] = high ? endVA + 8 : u64(-8);
        const int d = high ? -16 : 16;
        p.emit(mem(false, 1, 27, d));
        p.emit(mem(true, 2, 27, d));
        p.emit(add(27, 27, 2 * d));
        for (int i = 0; i < 8; ++i) {
            const auto off = int(pick(225)) * (high ? -1 : 1);
            p.emit(mem(false, 3 + i, 27, off, 0));
            p.emit(mem(true, 13 + i, 27, off, 0));
        }
        p.emit(0x90000019); // adrp x25, current page after displaced fallbacks
        p.emit(stop);
    }
    for (bool abort : {false, true}) {
        auto& p = start(abort ? "abort after first touch" : "sparse");
        p.firstTouch = true;
        p.abort = abort;
        p.initial.x[27] = hole;
        p.emit(mem(false, 4, 31, -8));
        p.emit(add(15, 15, pick(100)) | (1 << 29)); // adds
        p.emit(mem(pick(2), 0, 26, 8 * pick(64)));
        p.emit(pair(false, 15, 16, 26, 4));
        p.emit(pair(true, 17, 18, 26, 4));
        if (abort) p.emit(mem(true, 5, 27, 0));
        p.emit(stop);
    }
    for (int kind = 0; kind < 5; ++kind) {
        constexpr const char* names[] = {"unmapped load", "read-only store", "split LDP",
                                         "split STP", "STP writeback"};
        auto& p = start(names[kind]);
        p.abort = true;
        auto& x = p.initial.x;
        const u64 bad = kind & 1 ? ro : hole;
        x[27] = bad - 64;
        // Test data aborts with an aligned incoming SP (SCTLR_EL1.SA0).
        // The split pair starts eight bytes before the protected page.
        x[31] = bad - 32;
        p.emit(mem(false, 4, 27, -8));
        p.emit(add(15, 15, 1 + pick(4095)) | (1 << 29));
        p.emit(mem(false, 15, 27, 8));
        if (kind < 2) p.emit(mem(!kind, pick(24), 27, 64 + 8 * pick(32)));
        if (kind == 2) p.emit(pair(true, 15, 16, 31, 3, 3));
        if (kind == 3) p.emit(pair(false, 15, 16, 31, 3, 3));
        if (kind == 4) p.emit(pair(false, 29, 30, 31, 4, 3));
        p.emit(mem(false, 3, 27, -16)); // must not run
        p.emit(stop);
    }
    for (unsigned depth : {1 + pick(25), 1023 + unsigned(seed % 3), 20 + pick(990)}) {
        auto& p = start("calls");
        auto& x = p.initial.x;
        x[0] = depth;
        x[21] = p.initial.pc + 16;
        // Recurse through a mixture of BL and BLR. At the bottom discard
        // some frames, or return to the second of two different increments.
        unsigned skip = depth >= 1023 || depth < 20 ? 0 : 2 + pick(depth - 2);
        p.emit(branch(0, 4));
        p.emit(add(3, 3, 7));
        p.emit(stop);
        p.emit(nop);
        p.emit(pair(false, 29, 30, 31, -2, 3));
        p.emit(add(0, 0, -1));
        p.emit(0xb4000000 | (6 << 5)); // cbz x0, bottom
        p.emit(pick(2) ? br(21, true) : branch(7, 4));
        p.emit(add(2, 2, 1 + pick(1024)));
        p.emit(add(3, 3, 1 + pick(1024)));
        p.emit(pair(true, 29, 30, 31, 2, 1));
        p.emit(ret);
        while (skip) {
            unsigned n = std::min(skip, 255u);
            p.emit(add(31, 31, int(n * 16)));
            skip -= n;
        }
        p.emit(pair(true, 29, 30, 31, 2, 1));
        if (depth < 20 || pick(2)) p.emit(add(30, 30, 4));
        p.emit(ret);
    }
    {
        auto& p = start("random BR");
        // Reuse entries at the same table indices in different programs.
        for (unsigned i = 0; i < 16; ++i) {
            p.initial.x[i] = p.initial.pc + 4 * (64 + pick(16) * 2);
            p.emit(branch(p.words.size(), 32 + i, true));
        }
        p.emit(stop);
        p.pad(32);
        for (unsigned i = 0; i < 16; ++i) p.emit(br(i));
        p.pad(64);
        for (unsigned i = 0; i < 16; ++i) {
            p.emit(add(16 + i % 8, 16 + i % 8, 1 + pick(4095)));
            p.emit(ret);
        }
    }
    {
        auto& p = start("indirect and FPCR");
        auto& x = p.initial.x;
        x[22] = 0;
        x[23] = up;
        x[24] = p.initial.pc + 4 * 64;
        for (unsigned i = 0; i < 12; ++i) {
            p.emit(0xd51b4400 | (22 + (i & 1)));
            p.emit(br(24, true));
            p.emit(0xca000000 | (i + 1) << 5 | (i + 1)); // eor Xi, Xi, x0
            const auto k = 14 + i % 8;
            if (i < 8) x[k] = p.initial.pc + 4 * (80 + pick(8) * 2);
            p.emit(br(k, true));
        }
        p.emit(stop);
        p.pad(64);
        p.emit(0x1e6c1000); p.emit(0x1e67c000); p.emit(0x9e660000); p.emit(ret);
        p.pad(80);
        for (int i = 0; i < 8; ++i) {
            p.emit(add(13, 13, 1 + pick(4095)));
            p.emit(ret);
        }
    }
    {
        auto& p = start("rewrite");
        p.patch = true;
        auto& x = p.initial.x;
        x[25] = p.initial.pc + 4 * 32;
        x[24] = add(1, 1, 2048 + pick(2048));
        x[23] = p.initial.pc + 4 * 16;
        x[22] = 0;
        p.emit(branch(0, 16));
        p.emit(br(23, true));
        p.emit(0xb4000000 | (7 << 5) | 22); // stop before rewriting on the first pass
        p.emit(mem(false, 24, 25, 0, 2));
        p.emit(0xd50b7539); // ic ivau, x25
        p.emit(0xd5033fdf); // isb
        p.emit(branch(6, 16));
        p.emit(br(23, true));
        p.emit(br(25, true));
        p.emit(stop);
        p.pad(16);
        p.emit(0x90000010); // adrp x16, current page
        p.emit(add(16, 16, 4 * 32));
        p.emit(br(16));
        p.pad(32);
        p.emit(add(1, 1, 1 + pick(2047)));
        p.emit(ret);
    }
}

// Use the same checked memory paths as Cpu and the same 64-byte IC IVAU
// range. SVC #0 is just the stop marker. No host system calls are issued.
struct Machine final : UserCallbacks {
    Memory memory;
    Dynarmic::ExclusiveMonitor monitor{1};
    UserConfig cfg;
    std::unique_ptr<Jit> jit;
    u64 far = 0, flushes = 0, firstTouches = 0, firstAddr = 0;
    bool firstStore = false;
    int fault = 0;

    Machine(bool precise, const std::vector<Program>& programs) {
        check(memory.map(text, programs.size() * page, 7, "probe"), "map text");
        for (const auto& p : programs)
            check(memory.write(p.initial.pc, p.words.data(), p.words.size()*4), "load text");
        check(memory.map(0, page, 3, "low") && memory.map(endVA-page, page, 3, "high") &&
              memory.map(ram, 4*page, 3, "stack") && memory.map(ro, page, 1, "read only") &&
              memory.map(hole-page, page, 3, "before hole") &&
              memory.map(sparse, 256ull << 20, 3, "vm_map"), "map data");
        cfg.callbacks = this;
        cfg.global_monitor = &monitor;
        cfg.fastmem_pointer = uintptr_t(memory.base());
        cfg.fastmem_address_space_bits = Memory::kAddressBits;
        cfg.fastmem_guard = Memory::kGuard;
        cfg.silently_mirror_fastmem = !precise;
        cfg.check_halt_on_memory_access = precise;
        cfg.fastmem_exclusive_access = true;
        cfg.recompile_on_fastmem_failure = true;
        cfg.recompile_on_exclusive_fastmem_failure = true;
        cfg.enable_cycle_counting = false;
        cfg.wall_clock_cntpct = true;
        cfg.cntfrq_el0 = ipa::layout::kTimebaseHz;
        cfg.define_unpredictable_behaviour = true;
        cfg.shared_code = CreateSharedCode(cfg);
    }

    std::optional<u32> MemoryReadCode(u64 addr) override {
        u32 w;
        if (memory.fetch_instructions(addr, &w, 1)) return w;
        return {};
    }
    bool MemoryReadCodeWords(u64 addr, u32* out, size_t count) override {
        return memory.fetch_instructions(addr, out, count);
    }
    void dataAbort(u64 addr, size_t bytes, bool store) {
        if (fault) return;
        fault = store ? 2 : 1;
        far = addr;
        while (far - addr < bytes && memory.permits(far, 1, store ? 2 : 1)) ++far;
        jit->HaltExecution(Dynarmic::HaltReason::MemoryAbort);
    }
    template<typename T> T read(u64 addr) {
        T data{};
        addr &= 0x00ffffffffffffffull;
        if (!memory.read(addr, &data, sizeof data)) dataAbort(addr, sizeof data, false);
        return data;
    }
    template<typename T> void write(u64 addr, T data) {
        addr &= 0x00ffffffffffffffull;
        if (!memory.write(addr, &data, sizeof data)) dataAbort(addr, sizeof data, true);
    }
    uint8_t MemoryRead8(u64 a) override { return read<uint8_t>(a); }
    uint16_t MemoryRead16(u64 a) override { return read<uint16_t>(a); }
    u32 MemoryRead32(u64 a) override { return read<u32>(a); }
    u64 MemoryRead64(u64 a) override { return read<u64>(a); }
    Vector MemoryRead128(u64 a) override { return read<Vector>(a); }
    void MemoryWrite8(u64 a, uint8_t v) override { write(a, v); }
    void MemoryWrite16(u64 a, uint16_t v) override { write(a, v); }
    void MemoryWrite32(u64 a, u32 v) override { write(a, v); }
    void MemoryWrite64(u64 a, u64 v) override { write(a, v); }
    void MemoryWrite128(u64 a, Vector v) override { write(a, v); }
    void InterpreterFallback(u64 pc, size_t) override { fail("interpreter fallback", 0, 0, pc); }
    void ExceptionRaised(u64 pc, Exception e) override { fail("exception", 0, unsigned(e), pc); }
    void CallSVC(u32) override { jit->HaltExecution(); }
    void InstructionCacheOperationRaised(InstructionCacheOperation op, u64 value) override {
        check(op == InstructionCacheOperation::InvalidateByVAToPoU, "IC IVAU");
        ++flushes;
        InvalidateSharedCode(*cfg.shared_code, value & ~63ull, 64);
    }
    void AddTicks(u64) override {}
    u64 GetTicksRemaining() override { return 0; }
    u64 GetCNTPCT() override { return 0; }

    u64 test(const Program& p, bool rewrite = false) {
        current = &p;
        Reference ref(p);
        if (rewrite) ref.x[22] = 1;
        for (const auto& [a, data] : ref.pages) {
            if (a != ro && a != ref.pc && a != ref.x[26])
                check(memory.write(a, data.data(), page), "reset page");
        }
        jit->Reset();
        for (int i = 0; i < 32; ++i) jit->SetRegister(i, ref.x[i]);
        jit->SetPstate(ref.flags);
        jit->SetPC(ref.pc);
        far = fault = 0;
        firstAddr = 0;
        u64 before = flushes;
        ref.run();
        equal("expected fault", p.abort, ref.fault != 0);
        auto hr = jit->Run();
        equal("abort", ref.fault, fault, far);
        equal("FAR", ref.far, far);
        equal("first touch address", ref.firstAddr, firstAddr);
        if (firstAddr) equal("first touch write", ref.firstStore, firstStore);
        equal("halt", u32(fault ? Dynarmic::HaltReason::MemoryAbort : Dynarmic::HaltReason::UserDefined1), u32(hr));
        equal("pc", ref.pc, jit->GetPC());
        equal("IC count", rewrite, flushes - before);
        equal("nzcv", ref.flags, jit->GetPstate());
        equal("fpcr", ref.fpcr, jit->GetFpcr());
        for (int i = 0; i < 32; ++i) equal("register", ref.x[i], jit->GetRegister(i), i);
        std::array<uint8_t, page> bytes;
        for (const auto& [a, data] : ref.pages) {
            if (a == ref.x[26] && !p.firstTouch) continue;
            check(memory.read(a, bytes.data(), page), "compare page");
            if (std::memcmp(bytes.data(), data.data(), page))
                for (size_t i = 0; i < page; ++i) equal("byte", data[i], bytes[i], a+i);
        }
        current = nullptr;
        return ref.steps;
    }
};

// Only the guest execution thread can resolve the first access. The worker
// never takes this path. As in Cpu, retry the host instruction in place.
thread_local Machine* running;
LONG CALLBACK touch(EXCEPTION_POINTERS* info) {
    const auto* r = info->ExceptionRecord;
    if (!running || r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || r->NumberParameters < 2 ||
        r->ExceptionInformation[0] > 1) return EXCEPTION_CONTINUE_SEARCH;
    auto a = r->ExceptionInformation[1] - uintptr_t(running->memory.base());
    if (a < sparse || a - sparse >= (256ull << 20) ||
        !running->memory.resolve_fastmem_fault(a, r->ExceptionInformation[0] == 1)) return EXCEPTION_CONTINUE_SEARCH;
    ++running->firstTouches;
    running->firstAddr = a;
    running->firstStore = r->ExceptionInformation[0] == 1;
    return EXCEPTION_CONTINUE_EXECUTION;
}

struct Counts {
    u64 runs = 0, steps = 0, loaded = 0, prepared = 0, links = 0, reused = 0, rejected = 0, touches = 0;
};

void batch(u64 seed, unsigned count, bool precise, Counts& total) {
    std::vector<Program> programs;
    for (unsigned i = 0; i < count; ++i) generate(programs, seed + i);
    // Never reuse a file left by another run. Deliberately private identity:
    // the two sides are always created by this same test executable.
    constexpr u64 identity = 0x14100001;
    const auto dir = std::filesystem::path("translator-" + std::to_string(GetCurrentProcessId()) +
                                           "-" + std::to_string(GetTickCount64()));
    check(std::filesystem::create_directory(dir), "create scratch");
    const auto file = dir / "test.bin";
    std::vector<u64> hints;
    for (bool warm : {false, true}) {
        phase = precise ? (warm ? "precise/warm" : "precise/cold") : (warm ? "fast/warm" : "fast/cold");
        Machine m(precise, programs);
        auto& code = *m.cfg.shared_code;
        if (warm) check(LoadSharedCode(code, file, identity, false), "load");
        m.jit = std::make_unique<Jit>(m.cfg);
        running = &m;
        auto handler = AddVectoredExceptionHandler(1, touch);
        check(handler != nullptr, "sparse handler");
        std::atomic<bool> done{false};
        PreparedCode prepared;
        std::thread worker;
        if (warm) {
            worker = std::thread([&] { prepared = PrepareStoredCode(code, hints, m, done); });
        }
        // PCs and branch targets use the original page indices. Keep the whole
        // image mapped in both modes and skip terminal faults only at execution.
        for (const auto& p : programs) if (!p.patch && (precise || !p.abort)) {
            total.steps += m.test(p);
            ++total.runs;
        }
        if (warm) worker.join(); // leave the rewrite targets to the worker even on a busy host
        for (const auto& p : programs) if (p.patch) {
            total.steps += m.test(p);
            ++total.runs;
        }
        if (warm) {
            const auto s = GetSharedCodeStatistics(code);
            check(s.loaded && prepared.blocks && prepared.links && s.reused, "incomplete disk coverage");
            total.loaded += s.loaded;
            total.reused += s.reused;
            total.prepared += prepared.blocks;
            total.links += prepared.links;
        } else {
            hints = UsedSharedCodeLocations(code, text, text + programs.size()*page);
            std::erase(hints, text); // first block must be verified on demand
            check(SaveSharedCode(code, file, identity), "save");
        }
        // Target and constant stub are already live, including the BR table.
        for (const auto& p : programs) if (p.patch) {
            total.steps += m.test(p, true);
            ++total.runs;
        }
        equal("sparse first touches", count * (precise ? 2 : 1), m.firstTouches);
        total.touches += m.firstTouches;
        running = nullptr;
        RemoveVectoredExceptionHandler(handler);
    }
    // A different image at the same addresses must reject the old translations
    // even without an IC instruction or an invalidation from this process.
    phase = "changed image";
    {
        for (auto& p : programs) if (p.patch) p.words[32] = u32(p.initial.x[24]);
        Machine m(precise, programs);
        auto& code = *m.cfg.shared_code;
        check(LoadSharedCode(code, file, identity, false), "reload");
        m.jit = std::make_unique<Jit>(m.cfg);
        for (const auto& p : programs) if (p.patch) {
            total.steps += m.test(p);
            ++total.runs;
        }
        auto s = GetSharedCodeStatistics(code);
        check(s.rejected >= count, "no stale block rejected");
        total.rejected += s.rejected;
    }
    std::filesystem::remove(file);
    std::filesystem::remove(dir);
}
} // namespace

int main(int argc, char** argv) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    const u64 first = argc > 1 ? std::stoull(argv[1]) : 1410;
    const unsigned count = argc > 2 ? std::stoul(argv[2]) : 8;
    const std::string mode = argc > 3 ? argv[3] : "both";
    if (!count || count > 1000000 || (mode != "both" && mode != "fast" && mode != "precise")) return 2;
    Counts total;
    for (unsigned i = 0; i < count; i += 64) {
        const unsigned n = std::min(64u, count-i);
        if (mode != "precise") batch(first+i, n, false, total);
        if (mode != "fast") batch(first+i, n, true, total);
        std::printf("seeds=%llu..%llu runs=%llu steps=%llu loaded=%llu prepared=%llu links=%llu "
                    "demand=%llu rejected=%llu first-touch=%llu\n", first, first+i+n-1, total.runs,
                    total.steps, total.loaded, total.prepared, total.links, total.reused, total.rejected, total.touches);
        std::fflush(stdout);
    }
    std::puts("PASS translator differential");
}
