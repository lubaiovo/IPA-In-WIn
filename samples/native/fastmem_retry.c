// One sparse first touch versus repeated first touches at a single load
// and store. The same sites must respect later VM protection changes.
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

__attribute__((noinline)) static uint64_t load_word(volatile uint64_t *p) {
    return *p;
}
__attribute__((noinline)) static void store_word(volatile uint64_t *p, uint64_t value) {
    *p = value;
}

// Keep three results live across the checked Q store. Its address dies at
// the store and must not be reused while preparing the host call.
extern uint64_t store_vector(void *, uint64_t, uint64_t, uint64_t);
__asm__(".text\n.p2align 2\n_store_vector:\n"
        "movi v0.16b, #0x5a\nmvn x5, x1\nmvn x6, x2\nmvn x7, x3\n"
        "str q0, [x0]\nadd x0, x5, x6\nadd x0, x0, x7\nret\n");

int main(int argc, char **argv) {
    const size_t page = 16384, length = 256u << 20;
    const char *mode = argc > 1 ? argv[1] : "repeat";
    const unsigned n = !strncmp(mode, "single", 6) ? 1 : 32;
    uint8_t *p = mmap(NULL, length, PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (p == MAP_FAILED || mprotect(p, length, PROT_READ | PROT_WRITE)) return 1;
    for (unsigned i = 0; i < n; ++i) {
        volatile uint64_t *a = (void *)(p + 2*i*page);
        volatile uint64_t *b = (void *)(p + (2*i+1)*page);
        if (load_word(a)) return 2;
        store_word(b, i+1);
        if (load_word(b) != i+1) return 3;
    }
    for (unsigned i = 0; i < n; ++i) {
        uint64_t *dst = (void *)(p + (2*n+i)*page);
        uint64_t guard[2] = {0, 0};
        if (store_vector(dst, ~(uintptr_t)guard, ~1ull, ~2ull) != (uintptr_t)guard + 3 ||
            guard[0] || guard[1] || dst[0] != 0x5a5a5a5a5a5a5a5aull || dst[1] != dst[0]) return 9;
    }
    volatile uint64_t *word = (void *)p;
    uint64_t sum = 0;
    const unsigned rounds = 500000;
    uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    for (unsigned i = 1; i <= rounds; ++i) {
        store_word(word, i);
        sum += load_word(word);
    }
    uint64_t elapsed = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - start;
    if (sum != (uint64_t)rounds*(rounds+1)/2 || mprotect(p, page, PROT_READ) ||
        load_word(word) != rounds) return 4;
    printf("sparse pairs=%u sum=%llu elapsed_us=%llu\n", n, (unsigned long long)sum,
           (unsigned long long)(elapsed / 1000));
    fflush(stdout);
    if (!strcmp(mode, "cas-write")) {
        // Compare against zero on a read-only page containing rounds.
        __asm__ volatile("mov x0, %0\n mov x1, #0\n .long 0xc8a17c1f" // cas x1, xzr, [x0]
                         : : "r"(word) : "x0", "x1", "memory");
        return 10;
    }
    if (!strcmp(mode, "write") || !strcmp(mode, "single-write")) {
        store_word(word, 1);
        return 5;
    }
    if (munmap(p, length)) return 6;
    if (!strcmp(mode, "read") || !strcmp(mode, "single-read")) return load_word(word) ? 7 : 8;
    return 0;
}
