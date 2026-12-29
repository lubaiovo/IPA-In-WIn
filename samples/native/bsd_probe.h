#pragma once
#include <errno.h>
#include <stdint.h>
#include <stdio.h>

// xnu-10002.81.5 bsd/dev/arm/systemcalls.c: direct entry for private
// syscalls without SDK stubs. Return negative errno on carry.
static inline int64_t probe_call(uint64_t number, uint64_t a, uint64_t b, uint64_t c,
                                 uint64_t d, uint64_t e, uint64_t f, uint64_t g) {
    register uint64_t x0 __asm("x0") = a, x1 __asm("x1") = b, x2 __asm("x2") = c;
    register uint64_t x3 __asm("x3") = d, x4 __asm("x4") = e, x5 __asm("x5") = f, x6 __asm("x6") = g;
    register uint64_t x16 __asm("x16") = number;
    __asm volatile("svc #0x80\n cneg x0, x0, cs"
                   : "+r"(x0), "+r"(x1)
                   : "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x6), "r"(x16) : "memory", "cc");
    return (int64_t)x0;
}
#define CHECK(expr) do { if (!(expr)) { printf("%s:%d %s\n", __FILE__, __LINE__, #expr); return 1; } } while (0)
