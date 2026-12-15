// ARMv8.3 FJCVTZS (FEAT_JSCVT), as JavaScriptCore emits it on arm64e.
// Expected values follow the Arm ARM pseudocode FPToFixedJS (M=64, N=32):
// truncate toward zero regardless of FPCR.RMode, keep the integer modulo
// 2^32, PSTATE.NZCV = 0:Z:0:0, Z set only for an exact in-range non-(-0)
// value. FPSR: IOC for NaN, infinity and out of range (taking precedence
// over inexact), IXC for a fractional in-range value, IDC for a subnormal
// flushed by FPCR.FZ.
#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum { IOC = 0x1, IXC = 0x10, IDC = 0x80 };
enum { FZ = 1u << 24, DN = 1u << 25, RP = 1u << 22, RM = 2u << 22, RZ = 3u << 22 };

struct Case { uint64_t bits; uint32_t fpcr; uint32_t word; int z; uint32_t fpsr; const char* name; };

static uint64_t d(double v) { uint64_t b; memcpy(&b, &v, sizeof b); return b; }

int main(void) {
    const struct Case cases[] = {
        {d(42.0), 0, 42, 1, 0, "42"},
        {d(-42.0), 0, 0xffffffd6u, 1, 0, "-42"},
        {d(0.0), 0, 0, 1, 0, "+0"},
        {d(-0.0), 0, 0, 0, 0, "-0"},
        {d(1.5), 0, 1, 0, IXC, "1.5"},
        {d(-1.5), 0, 0xffffffffu, 0, IXC, "-1.5"},
        {d(0.5), 0, 0, 0, IXC, "0.5"},
        {d(-0.5), 0, 0, 0, IXC, "-0.5"},
        {d(2147483647.0), 0, 0x7fffffffu, 1, 0, "INT32_MAX"},
        {d(2147483647.5), 0, 0x7fffffffu, 0, IXC, "INT32_MAX+0.5"},
        {d(2147483648.0), 0, 0x80000000u, 0, IOC, "INT32_MAX+1"},
        {d(-2147483648.0), 0, 0x80000000u, 1, 0, "INT32_MIN"},
        {d(-2147483648.5), 0, 0x80000000u, 0, IXC, "INT32_MIN-0.5"},
        {d(-2147483649.0), 0, 0x7fffffffu, 0, IOC, "INT32_MIN-1"},
        {d(4294967295.5), 0, 0xffffffffu, 0, IOC, "2^32-0.5"},
        {d(4294967296.0), 0, 0, 0, IOC, "2^32"},
        {d(4294967296.5), 0, 0, 0, IOC, "2^32+0.5"},
        {d(4294967297.0), 0, 1, 0, IOC, "2^32+1"},
        {d(-4294967297.0), 0, 0xffffffffu, 0, IOC, "-(2^32+1)"},
        {d(4503599627370499.0), 0, 3, 0, IOC, "2^52+3"},
        {d(-4503599627370499.0), 0, 0xfffffffdu, 0, IOC, "-(2^52+3)"},
        {d(18014398509481988.0), 0, 4, 0, IOC, "2^54+4"},
        {d(9223372036854775808.0), 0, 0, 0, IOC, "2^63"},
        {d(1e300), 0, 0, 0, IOC, "1e300"},
        {0x7ff0000000000000ull, 0, 0, 0, IOC, "+inf"},
        {0xfff0000000000000ull, 0, 0, 0, IOC, "-inf"},
        {0x7ff8000000000000ull, 0, 0, 0, IOC, "qNaN"},
        {0xfff8000000000001ull, 0, 0, 0, IOC, "-qNaN"},
        {0x7ff0000000000001ull, 0, 0, 0, IOC, "sNaN"},
        {0x7ff8000000000000ull, DN, 0, 0, IOC, "qNaN DN"},
        {0x0000000000000001ull, 0, 0, 0, IXC, "+denormal"},
        {0x8000000000000001ull, 0, 0, 0, IXC, "-denormal"},
        {0x0000000000000001ull, FZ, 0, 0, IDC, "+denormal FZ"},
        {0x800fffffffffffffull, FZ, 0, 0, IDC, "-denormal FZ"},
        {0x0010000000000000ull, FZ, 0, 0, IXC, "min normal FZ"},
        {d(1.0), FZ | RP, 1, 1, 0, "1 RP"},
        {d(1.7), RP, 1, 0, IXC, "1.7 RP"},
        {d(-1.7), RM, 0xffffffffu, 0, IXC, "-1.7 RM"},
        {d(2.5), 0, 2, 0, IXC, "2.5 RN"},
        {d(-2.5), RZ, 0xfffffffeu, 0, IXC, "-2.5 RZ"},
        {d(123456789.0), RM, 123456789u, 1, 0, "123456789 RM"},
        {d(3.0000000001), 0, 3, 0, IXC, "3.0000000001"},
    };
    unsigned mismatches = 0;
    const unsigned count = sizeof cases / sizeof cases[0];
    for (unsigned i = 0; i < count; ++i) {
        uint64_t value, flags, status;
        uint64_t fpcr = cases[i].fpcr;
        uint64_t input = cases[i].bits;
        __asm__ volatile(
            "msr fpcr, %3\n"
            "msr fpsr, xzr\n"
            "mov x9, #0xf0000000\n"
            "msr nzcv, x9\n"          // N, C and V must be cleared by the instruction
            "fmov d0, %4\n"
            "mov x10, #-1\n"           // the 32-bit write must zero bits 63:32
            ".inst 0x1e7e000a\n"       // fjcvtzs w10, d0
            "mov %0, x10\n"
            "mrs %1, nzcv\n"
            "mrs %2, fpsr\n"
            "msr fpcr, xzr"
            : "=&r"(value), "=&r"(flags), "=&r"(status)
            : "r"(fpcr), "r"(input) : "x9", "x10", "v0", "cc", "memory");
        const uint64_t want_flags = (uint64_t)cases[i].z << 30;
        if (value != cases[i].word || flags != want_flags || (status & 0x9f) != cases[i].fpsr) {
            ++mismatches;
            printf("mismatch %s: value=%llx NZCV=%llx FPSR=%llx, expected %x Z=%d FPSR=%x\n",
                   cases[i].name, (unsigned long long)value, (unsigned long long)(flags >> 28),
                   (unsigned long long)status, cases[i].word, cases[i].z, cases[i].fpsr);
        }
    }
    printf("FJCVTZS cases=%u mismatches=%u\n", count, mismatches);
    return mismatches != 0;
}
