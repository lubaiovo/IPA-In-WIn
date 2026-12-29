// The eight-lane FP16 a + b * c of dynarmic/common/fp/ipa_half_lanes.h against FPMulAdd<u16>, lane by lane: results,
// cumulative flags, and an untouched MXCSR. Build (x64 tools prompt, from the tree):
//   cl /std:c++20 /O2 /EHsc /MD /utf-8 /Zc:__cplusplus tests/half_lanes_cpu.cpp /I<dynarmic>/src
//      /I<dynarmic>/externals/mcl/include dynarmic.lib mcl.lib fmt.lib
#include "dynarmic/common/fp/ipa_half_lanes.h"

#include <chrono>
#include <cstdio>
#include <random>

using namespace Dynarmic;
using Lanes = std::array<u16, 8>;

static u64 checked, wrong;

static void check(const Lanes& a, const Lanes& b, const Lanes& c, FP::FPCR fpcr) {
    for (const u32 mxcsr : {0x1f80u, 0x9fc0u, 0x1fbfu}) { // plain, FZ + DAZ, flags already set
        Lanes fast, slow;
        FP::FPSR fast_flags, slow_flags;
        _mm_setcsr(mxcsr);
        FP::HalfMulAddLanes(fast, a, b, c, fpcr, fast_flags);
        const u32 left = _mm_getcsr();
        _mm_setcsr(0x1f80);
        for (size_t i = 0; i < 8; ++i) slow[i] = FP::FPMulAdd<u16>(a[i], b[i], c[i], fpcr, slow_flags);
        ++checked;
        if (fast == slow && fast_flags.Value() == slow_flags.Value() && left == mxcsr) continue;
        if (++wrong > 20) continue;
        std::printf("FPCR %08x MXCSR %x->%x flags %x, expected %x\n", fpcr.Value(), mxcsr, left, fast_flags.Value(), slow_flags.Value());
        for (size_t i = 0; i < 8; ++i)
            if (fast[i] != slow[i]) std::printf("  %04x + %04x * %04x = %04x, expected %04x\n", a[i], b[i], c[i], fast[i], slow[i]);
    }
}

int main() {
    std::mt19937_64 random(1);
    const FP::FPCR modes[] = {FP::FPCR{0}, FP::FPCR{0x01000000}, FP::FPCR{0x02000000}}; // plain, FZ, DN
    for (const u32 value : {0x04000000u, 0x00080000u, 0x00400000u, 0x00800000u, 0x00c00000u, 0x00000800u})
        if (FP::HalfLanesSupport(FP::FPCR{value})) ++wrong, std::printf("FPCR %08x must not be supported\n", value);

    // Every value beside every edge, one kind of lane at a time so that a flag cannot hide behind another lane's.
    const u16 edges[] = {0x0000, 0x0001, 0x0002, 0x0003, 0x01ff, 0x0200, 0x03fe, 0x03ff, 0x0400, 0x0401, 0x07ff, 0x0800, 0x1000, 0x13ff,
                         0x1400, 0x2bff, 0x2c00, 0x37ff, 0x3800, 0x3801, 0x3bff, 0x3c00, 0x3c01, 0x3fff, 0x4000, 0x57ff, 0x5800, 0x7800,
                         0x7bfe, 0x7bff, 0x7c00, 0x7c01, 0x7dff, 0x7e00, 0x7fff};
    for (const auto fpcr : modes)
        for (const u16 x : edges)
            for (const u16 y : edges)
                for (const u16 z : edges)
                    for (unsigned signs = 0; signs < 8; ++signs) {
                        Lanes a, b, c;
                        a.fill(x | ((signs & 1) << 15)), b.fill(y | ((signs & 2) << 14)), c.fill(z | ((signs & 4) << 13));
                        check(a, b, c, fpcr);
                    }
    for (u64 round = 0; round < 6000000; ++round) {
        Lanes a, b, c;
        const unsigned kind = round % 6;
        for (size_t i = 0; i < 8; ++i) {
            const u64 r = random();
            a[i] = static_cast<u16>(r), b[i] = static_cast<u16>(r >> 16), c[i] = static_cast<u16>(r >> 32);
            if (kind == 0) continue;
            const auto exponent = [](u16 v, unsigned low, unsigned count) { return static_cast<u16>((v & 0x83ff) | ((low + (v >> 10 & 0x1f) % count) << 10)); };
            if (kind == 1) a[i] = exponent(a[i], 0, 3), b[i] = exponent(b[i], 5, 6), c[i] = exponent(c[i], 5, 6);       // about 2^-14
            if (kind == 2) a[i] = exponent(a[i], 14, 4), b[i] = exponent(b[i], 13, 4), c[i] = exponent(c[i], 13, 4);    // of one size
            if (kind == 3) a[i] = exponent(a[i], 28, 3), b[i] = exponent(b[i], 21, 3), c[i] = exponent(c[i], 21, 3);    // about 2^16
            if (kind == 4) a[i] = exponent(a[i], 0, 2), b[i] = exponent(b[i], 0, 4), c[i] = exponent(c[i], 10, 8);      // subnormal
            if (kind == 5) {                                                                                           // nearly cancelling
                FP::FPSR ignored;
                b[i] = exponent(b[i], 8, 14), c[i] = exponent(c[i], 8, 14);
                a[i] = static_cast<u16>((FP::FPMulAdd<u16>(0, b[i], c[i], modes[0], ignored) ^ 0x8000) + (r >> 48) % 3 - 1);
            }
        }
        if (round & 8) for (size_t i = 1; i < 8; ++i) a[i] = a[0], b[i] = b[0], c[i] = c[0];
        check(a, b, c, modes[(round >> 4) % 3]);
    }
    std::printf("%llu vectors, %llu wrong\n", (unsigned long long)checked, (unsigned long long)wrong);

    Lanes acc{}, x, y;
    FP::FPSR flags;
    x.fill(0x1234), y.fill(0x1b21);
    for (const bool lanes : {true, false}) {
        const auto start = std::chrono::steady_clock::now();
        for (unsigned i = 0; i < 2000000; ++i) {
            x[i & 7] ^= 1;
            if (lanes) FP::HalfMulAddLanes(acc, y, x, y, modes[0], flags);
            else for (size_t l = 0; l < 8; ++l) acc[l] = FP::FPMulAdd<u16>(y[l], x[l], y[l], modes[0], flags);
        }
        std::printf("%s %.1f ns per vector (%04x)\n", lanes ? "eight at once" : "lane by lane",
                    std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - start).count() / 2e6, acc[0]);
    }
    return wrong ? 1 : 0;
}
