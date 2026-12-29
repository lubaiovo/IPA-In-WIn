// FP16 vector instructions as the A64 translator emits them, lane by lane against FPMulAdd<u16> or, for the ones that
// do not round a sum, the plain definitions below: results and FPSR. Mostly results about 2^-14 and below, which the
// emitted code tells apart from normal halves.
// Build (x64 tools prompt, from the tree), with the dynarmic.lib of the runner:
//   cl /std:c++20 /O2 /EHsc /MD /utf-8 /Zc:__cplusplus tests/half_lanes_jit.cpp /I<dynarmic>/src
//      /I<dynarmic>/externals/mcl/include dynarmic.lib mcl.lib fmt.lib (and what they need)
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <dynarmic/interface/A64/a64.h>
#include <dynarmic/interface/exclusive_monitor.h>
#include <random>

#include "dynarmic/common/fp/fpcr.h"
#include "dynarmic/common/fp/fpsr.h"
#include "dynarmic/common/fp/op/FPMulAdd.h"
#include "dynarmic/common/fp/process_nan.h"
#include "dynarmic/common/fp/unpacked.h"

using namespace Dynarmic;
using Lanes = std::array<u16, 8>;

struct Operation { const char* name; u32 word; };
constexpr Operation operations[] = {
    {"fmla v0.8h, v1.8h, v2.8h", 0x4e420c20}, {"fmls v0.8h, v1.8h, v2.8h", 0x4ec20c20},
    {"fadd v0.8h, v1.8h, v2.8h", 0x4e421420}, {"fsub v0.8h, v1.8h, v2.8h", 0x4ec21420},
    {"fmul v0.8h, v1.8h, v2.8h", 0x6e421c20}, {"fmla v0.8h, v1.8h, v2.h[0]", 0x4f021020},
    {"fmax v0.8h, v1.8h, v2.8h", 0x4e423420}, {"fmin v0.8h, v1.8h, v2.8h", 0x4ec23420},
    {"fcmeq v0.8h, v1.8h, v2.8h", 0x4e422420}, {"fcmge v0.8h, v1.8h, v2.8h", 0x6e422420},
    {"fcmgt v0.8h, v1.8h, v2.8h", 0x6ec22420},
    {"scvtf v0.8h, v1.8h", 0x4e79d820}, {"fcvtzs v0.8h, v1.8h", 0x4ef9b820},
    {"fadd v0.4h, v1.4h, v2.4h", 0x0e421420}, {"fsub v0.4h, v1.4h, v2.4h", 0x0ec21420},
    {"fmul v0.4h, v1.4h, v2.4h", 0x2e421c20},
};
constexpr u64 kBase = 0x1000;

struct Guest final : A64::UserCallbacks {
    A64::Jit* jit = nullptr;
    std::optional<u32> MemoryReadCode(u64 pc) override {
        const u64 at = (pc - kBase) / 4;
        return at % 2 || at / 2 >= std::size(operations) ? 0xd4000001u /* svc #0 */ : operations[at / 2].word;
    }
    void CallSVC(u32) override { jit->HaltExecution(); }
    void ExceptionRaised(u64, A64::Exception) override { std::abort(); }
    void InterpreterFallback(u64, size_t) override { std::abort(); }
    u8 MemoryRead8(u64) override { std::abort(); }
    u16 MemoryRead16(u64) override { std::abort(); }
    u32 MemoryRead32(u64) override { std::abort(); }
    u64 MemoryRead64(u64) override { std::abort(); }
    A64::Vector MemoryRead128(u64) override { std::abort(); }
    void MemoryWrite8(u64, u8) override { std::abort(); }
    void MemoryWrite16(u64, u16) override { std::abort(); }
    void MemoryWrite32(u64, u32) override { std::abort(); }
    void MemoryWrite64(u64, u64) override { std::abort(); }
    void MemoryWrite128(u64, A64::Vector) override { std::abort(); }
    void AddTicks(u64) override {}
    u64 GetTicksRemaining() override { return 0; }
    u64 GetCNTPCT() override { return 0; }
};

static bool nan(u16 v) { return (v & 0x7fff) > 0x7c00; }
static bool signalling(u16 v) { return nan(v) && !(v & 0x200); }
static double value(u16 v) {
    const int exponent = v >> 10 & 0x1f, fraction = v & 0x3ff;
    const double m = exponent == 31 ? HUGE_VAL : std::ldexp(exponent ? 0x400 + fraction : fraction, std::max(exponent, 1) - 25);
    return v & 0x8000 ? -m : m;
}
static u16 max_min(u16 a, u16 b, bool max, FP::FPCR fpcr, FP::FPSR& fpsr) {
    if (nan(a) || nan(b)) {
        FP::FPSR unused;
        const auto t1 = std::get<0>(FP::FPUnpack(a, fpcr, unused)), t2 = std::get<0>(FP::FPUnpack(b, fpcr, unused));
        return *FP::FPProcessNaNs(t1, t2, a, b, fpcr, fpsr);
    }
    if (value(a) == value(b)) return max ? a & b : a | b;  // the same, or two zeros
    return (value(a) > value(b)) == max ? a : b;
}
static u16 compare(size_t op, u16 a, u16 b, FP::FPSR& fpsr) {
    if (nan(a) || nan(b)) {
        if (op != 8 || signalling(a) || signalling(b)) fpsr.IOC(true);
        return 0;
    }
    const double x = value(a), y = value(b);
    return (op == 8 ? x == y : op == 9 ? x >= y : x > y) ? 0xffff : 0;
}
// high * 256 + low, both exact, rounded once.
static u16 from_integer(s16 v, FP::FPCR fpcr, FP::FPSR& fpsr) {
    const auto small = [](int n) {
        if (!n) return u16(0);
        const int e = std::ilogb(n);
        return u16((n < 0 ? 0x8000 : 0) | (e + 15) << 10 | (std::abs(n) << (10 - e) & 0x3ff));
    };
    return FP::FPMulAdd<u16>(small(v & 0xff), small(v >> 8), 0x5c00, fpcr, fpsr);
}
static u16 to_integer(u16 v, FP::FPSR& fpsr) {
    if (nan(v)) return fpsr.IOC(true), 0;
    const double whole = std::trunc(value(v)), result = std::clamp(whole, -32768.0, 32767.0);
    if (whole != result) fpsr.IOC(true);
    else if (whole != value(v)) fpsr.IXC(true);
    return u16(s16(result));
}

static u16 expected(size_t op, u16 acc, u16 a, u16 b, u16 element, FP::FPCR fpcr, FP::FPSR& fpsr) {
    switch (op) {
    case 0: return FP::FPMulAdd<u16>(acc, a, b, fpcr, fpsr);
    case 1: return FP::FPMulAdd<u16>(acc, a ^ 0x8000, b, fpcr, fpsr);
    case 2: return FP::FPMulAdd<u16>(a, b, 0x3c00, fpcr, fpsr);
    case 3: return FP::FPMulAdd<u16>(a, b, 0xbc00, fpcr, fpsr);
    case 4: return FP::FPMulAdd<u16>(0x8000, a, b, fpcr, fpsr);
    case 5: return FP::FPMulAdd<u16>(acc, a, element, fpcr, fpsr);
    case 6: case 7: return max_min(a, b, op == 6, fpcr, fpsr);
    case 8: case 9: case 10: return compare(op, a, b, fpsr);
    case 11: return from_integer(s16(a), fpcr, fpsr);
    case 12: return to_integer(a, fpsr);
    default: return expected(op - 11, acc, a, b, element, fpcr, fpsr);
    }
}

int main(int argc, char** argv) {
    const u64 rounds = argc > 1 ? std::strtoull(argv[1], nullptr, 0) : 1000000;
    Guest guest;
    ExclusiveMonitor monitor(1);
    A64::UserConfig conf;
    conf.callbacks = &guest;
    conf.global_monitor = &monitor;
    conf.enable_cycle_counting = false;
    conf.code_cache_size = 64u << 20;
    A64::Jit jit(conf);
    guest.jit = &jit;

    u64 checked = 0, wrong = 0, tiny = 0;
    const auto vector = [](const Lanes& l) {
        A64::Vector v{};
        for (size_t i = 0; i < 8; ++i) v[i / 4] |= u64(l[i]) << (i % 4 * 16);
        return v;
    };
    const auto check = [&](const Lanes& acc, const Lanes& a, const Lanes& b, u32 fpcr) {
        for (size_t op = 0; op < std::size(operations); ++op) {
            jit.SetFpcr(fpcr);
            jit.SetFpsr(0);
            jit.SetVector(0, vector(acc)), jit.SetVector(1, vector(a)), jit.SetVector(2, vector(b));
            jit.SetPC(kBase + op * 8);
            jit.ClearHalt();
            jit.Run();
            const auto out = jit.GetVector(0);
            const u32 flags = jit.GetFpsr();
            FP::FPSR want_flags;
            bool same = true;
            Lanes want;
            for (size_t i = 0; i < 8; ++i) {
                want[i] = op >= 13 && i >= 4 ? u16(0) : expected(op, acc[i], a[i], b[i], b[0], FP::FPCR{fpcr}, want_flags);
                same &= want[i] == u16(out[i / 4] >> (i % 4 * 16));
                tiny += (want[i] & 0x7fff) && (want[i] & 0x7fff) <= 0x400;
            }
            ++checked;
            if (same && flags == want_flags.Value()) continue;
            if (++wrong > 20) continue;
            std::printf("%s FPCR %08x flags %x, expected %x\n", operations[op].name, fpcr, flags, want_flags.Value());
            for (size_t i = 0; i < 8; ++i)
                std::printf("  %04x %04x %04x -> %04x, expected %04x\n", acc[i], a[i], b[i], unsigned(u16(out[i / 4] >> (i % 4 * 16))), want[i]);
        }
    };

    // One kind of lane at a time, so that a flag cannot hide behind another lane's: every subnormal addend and the
    // edges with products from the smallest up. Halves as they are, midpoints, and sums FP32 has to round.
    const u16 factors[] = {0x0000, 0x0001, 0x0002, 0x0003, 0x0010, 0x0200, 0x03ff, 0x0400, 0x0401, 0x07ff, 0x0800, 0x0c00, 0x1000,
                           0x13ff, 0x1400, 0x1800, 0x1bff, 0x1c00, 0x1c01, 0x1fff, 0x2000, 0x3400, 0x3800, 0x3801, 0x3bff, 0x3c00,
                           0x3c01, 0x7bff, 0x7c00, 0x7c01, 0x7e00};
    for (unsigned acc = 0; acc <= 0x420; acc += acc < 8 || acc >= 0x3f0 ? 1 : 7)
        for (const u16 a : factors)
            for (const u16 b : factors)
                for (unsigned signs = 0; signs < 4; ++signs) {
                    Lanes x, y, z;
                    x.fill(u16(acc | (signs & 1) << 15)), y.fill(u16(a | (signs & 2) << 14)), z.fill(b);
                    check(x, y, z, 0);
                }
    // Every half and every integer, with the one above it as the other operand.
    for (unsigned v = 0; v < 0x10000; ++v) {
        Lanes x{}, y, z;
        y.fill(u16(v)), z.fill(u16(v + 1));
        check(x, y, z, 0);
        check(x, y, y, 0x02000000);
        z.fill(u16(v ^ 0x8000));
        check(x, y, z, 0);
    }
    std::mt19937_64 random(1);
    const auto exponent = [](u16 v, unsigned low, unsigned count) { return u16((v & 0x83ff) | (low + (v >> 10 & 0x1f) % count) << 10); };
    for (u64 round = 0; round < rounds; ++round) {
        Lanes x, y, z;
        for (size_t i = 0; i < 8; ++i) {
            const u64 r = random();
            x[i] = u16(r), y[i] = u16(r >> 16), z[i] = u16(r >> 32);
            if (const unsigned kind = round % 5; kind == 1) x[i] = exponent(x[i], 0, 3), y[i] = exponent(y[i], 5, 6), z[i] = exponent(z[i], 5, 6);
            else if (kind == 2) x[i] = exponent(x[i], 0, 1), y[i] = exponent(y[i], 0, 4), z[i] = exponent(z[i], 8, 10);
            else if (kind == 3) x[i] = exponent(x[i], 0, 4), y[i] = exponent(y[i], 0, 2), z[i] = exponent(z[i], 0, 2);
            else if (kind == 4) x[i] = exponent(x[i], 0, 12), y[i] = exponent(y[i], 2, 12), z[i] = exponent(z[i], 2, 12);
        }
        if (round & 8) for (size_t i = 1; i < 8; ++i) x[i] = x[0], y[i] = y[0], z[i] = z[0];
        const u32 modes[] = {0, 0x01000000, 0x02000000}; // plain, FZ, DN
        check(x, y, z, modes[(round >> 4) % 3]);
    }
    std::printf("%llu vectors, %llu lanes with results up to 2^-14, %llu vectors wrong\n", checked, tiny, wrong);
    return wrong ? 1 : 0;
}
