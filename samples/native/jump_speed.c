// AArch64 branch round trips. Build with -march=armv8.3-a.
#include <stdint.h>
#include <stdio.h>

typedef uint64_t (*Loop)(uint64_t);

// x0 = iterations, x1 = checksum, x2 = target, x3 = saved LR.
// Each case includes the loop branch. Nothing calls the host inside a loop.
#define LOOP(name, setup, body) \
    extern uint64_t name(uint64_t); \
    __asm__(".p2align 4\n_" #name ":\n" \
            "mov x3, x30\nmov x1, #0\n" setup "\n" \
            "Lloop_" #name ":\n" body "\nsubs x0, x0, #1\nb.ne Lloop_" #name "\n" \
            "mov x0, x1\nret x3\n")

LOOP(direct, "", "bl Lleaf");
LOOP(indirect, "adr x2, Lleaf", "blr x2");
LOOP(stub, "adr x2, Lleaf", "bl Lstub");
LOOP(mixed, "", "bl Ldispatch");
LOOP(unpaired, "adr x30, Lback", "b Lleaf\nLback:");
LOOP(branch, "adr x4, Ltarget", "br x4\nLtarget: add x1, x1, #1");

__asm__(".space 512\n" // Keep Lleaf outside the near-leaf inliner's reach.
        ".p2align 4\n"
        "Lstub: br x2\n"
        "Lleaf: add x1, x1, #1\nret\n"
        // Select one of 64 tiny methods from a mixed index. Each returns
        // directly to the caller of the shared dispatch routine.
        "Ldispatch: sub x4, x0, #1\neor x4, x4, x4, lsr #7\n"
        "eor x4, x4, x4, lsr #13\nand x4, x4, #63\n"
        "adr x5, Lmethods\nadd x5, x5, x4, lsl #3\nbraa x5, x4\n"
        "Lmethods:\n.set increment, 1\n.rept 64\nadd x1, x1, #increment\n"
        "retaa\n.set increment, increment+1\n.endr\n");

// BLR must read the original x30. The high byte is outside the PC mask.
// A changed FPCR must cause an RSB miss and NZCV must survive both paths.
extern uint64_t check_edges(void);
__asm__("_check_edges: mov x3, x30\nmrs x6, fpcr\n"
        "adr x30, Lchange\norr x30, x30, #0xff00000000000000\n"
        "cmp x3, x3\nblr x30\ncset x0, eq\n"
        "mrs x4, fpcr\neor x4, x4, x6\nmsr fpcr, x6\n"
        "cmp x4, #0x400000\ncsel x0, x0, xzr, eq\nret x3\n"
        "Lchange: eor x4, x6, #0x400000\nmsr fpcr, x4\nret\n");

static uint64_t expected(Loop loop, uint64_t n) {
    // Every group of 64 mixed indices is a permutation of [0, 63].
    return loop == mixed ? n / 64 * 2080 : n;
}

static uint64_t ticks(void) {
    uint64_t t;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(t) :: "memory");
    return t;
}

int main(void) {
    if (check_edges() != 1) return 3;
    const struct { const char *name; Loop loop; } cases[] = {
        {"bl", direct}, {"blr", indirect}, {"stub", stub}, {"mixed", mixed},
        {"miss", unpaired}, {"br", branch}
    };
    uint64_t hz;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
    const uint64_t n = 4000000;
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        if (cases[i].loop(10240) != expected(cases[i].loop, 10240)) return 1;
        for (int round = 0; round < 3; ++round) {
            uint64_t start = ticks();
            uint64_t sum = cases[i].loop(n);
            uint64_t elapsed = ticks() - start;
            if (sum != expected(cases[i].loop, n)) return 2;
            printf("%s %llu %llu %llu\n", cases[i].name, elapsed, hz, n);
        }
    }
    return 0;
}
