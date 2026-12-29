// Check both edges of CMP; B.NE after a 32-bit exchange or compare-and-swap.
#include <stdint.h>
#include <stdio.h>

static uint32_t slot;

__attribute__((noinline)) static unsigned exchange_flags(uint32_t desired, uint32_t expected) {
    uint64_t flags;
    unsigned old;
    __asm volatile(".arch_extension lse\n swpl %w2, %w1, [%3]\n cmp %w1, %w4\n"
                   "b.ne 1f\n mrs %0, nzcv\n b 2f\n 1: mrs %0, nzcv\n 2:"
                   : "=&r"(flags), "=&r"(old)
                   : "r"(desired), "r"(&slot), "r"(expected) : "cc", "memory");
    return flags;
}

__attribute__((noinline)) static unsigned cas_flags(uint32_t desired, uint32_t expected) {
    uint64_t flags;
    unsigned old = expected;
    __asm volatile(".arch_extension lse\n casa %w1, %w2, [%3]\n cmp %w1, %w4\n"
                   "b.ne 1f\n mrs %0, nzcv\n b 2f\n 1: mrs %0, nzcv\n 2:"
                   : "=&r"(flags), "+&r"(old)
                   : "r"(desired), "r"(&slot), "r"(expected) : "cc", "memory");
    return flags;
}

int main(void) {
    const uint32_t values[] = {0, 1, 2, 0x7fffffff, 0x80000000, 0x80000001, 0xffffffff};
    for (unsigned i = 0; i < 7; ++i) for (unsigned j = 0; j < 7; ++j) {
        uint32_t a = values[i], b = values[j], diff = a - b;
        unsigned flags = (diff & 0x80000000) | ((!diff) << 30) | ((a >= b) << 29) |
                         (((diff ^ a) & (a ^ b) & 0x80000000) >> 3);
        slot = a;
        if (exchange_flags(13, b) != flags || slot != 13) return 1;
        slot = a;
        if (cas_flags(13, b) != flags || slot != (a == b ? 13 : a)) return 2;
    }
    puts("swap cas flags verified");
    return 0;
}
