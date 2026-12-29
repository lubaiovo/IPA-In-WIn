// Two functions whose addresses share one entry of the runner's table of
// indirect branch targets (CRC-32C of the address), called through pointers by
// several threads at once: each call must reach its own function, although the
// other threads replace the entry all the time. Every host table size up to
// 2^20 entries is covered: the low 20 bits of the CRC are equal.
#include <arm_acle.h>
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <time.h>

typedef uint64_t (*function)(void);
enum { kThreads = 8, kEntries = 1 << 20, kFunctions = 4 * kEntries };
static function first, second;
static uint64_t deadline;
static atomic_ulong calls, wrong;

static void *run(void *argument) {
    const uintptr_t number = (uintptr_t)argument;
    unsigned long count = 0, bad = 0;
    while (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < deadline)
        for (unsigned i = 0; i < 4096; ++i) {
            const int other = ((i * 2654435761u) >> (16 + number)) & 1;
            const function called = other ? second : first;
            bad += called() != (other ? 2 : 1);
            ++count;
        }
    atomic_fetch_add(&calls, count);
    atomic_fetch_add(&wrong, bad);
    return NULL;
}

int main(int argc, char **argv) {
    const uint64_t seconds = argc > 1 ? strtoull(argv[1], NULL, 0) : 2;
    const size_t size = (size_t)kFunctions * 16;
    uint32_t *code = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (code == MAP_FAILED) return 1;
    // The CRC without an initial value is linear: the address bits above the pool do not matter.
    uint32_t *seen = calloc(kEntries, sizeof *seen);
    unsigned a = 0, b = 0;
    for (unsigned i = 0; i < kFunctions && !b; ++i) {
        uint32_t *slot = &seen[__crc32cd(0, (uint64_t)(uintptr_t)(code + 4 * i)) & (kEntries - 1)];
        if (*slot) { a = *slot - 1; b = i; }
        *slot = i + 1;
    }
    free(seen);
    if (!b) return 2;
    code[4 * a] = 0xd2800020u;  // MOVZ X0, #1
    code[4 * b] = 0xd2800040u;  // MOVZ X0, #2
    code[4 * a + 1] = code[4 * b + 1] = 0xd65f03c0u;  // RET
    if (mprotect(code, size, PROT_READ | PROT_EXEC)) return 3;
    sys_icache_invalidate(code + 4 * a, 8);
    sys_icache_invalidate(code + 4 * b, 8);
    first = (function)(code + 4 * a);
    second = (function)(code + 4 * b);
    deadline = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + seconds * 1000000000ull;
    pthread_t threads[kThreads];
    for (uintptr_t i = 0; i < kThreads; ++i) if (pthread_create(&threads[i], NULL, run, (void *)i)) return 4;
    for (unsigned i = 0; i < kThreads; ++i) pthread_join(threads[i], NULL);
    printf("dispatch race: functions %u and %u, %lu calls, %lu wrong\n", a, b, atomic_load(&calls), atomic_load(&wrong));
    return atomic_load(&wrong) ? 5 : 0;
}
