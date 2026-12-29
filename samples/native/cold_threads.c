// Threads that run the same new code at the same time: each block has to be complete before another thread can
// find it, with everything that it goes on into. Prints the sum, which is the same for each thread and run.
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>

enum { kThreads = 8, kStep = 32 };

__attribute__((noinline)) static uint64_t mix(uint64_t x) { return (x ^ x >> 29) * 0xbf58476d1ce4e5b9u; }

// Calls with something after them, ways that skip ahead and a store and load: 0 to 4095, no two alike.
#define F1(n) __attribute__((noinline)) static uint64_t f##n(uint64_t x, uint64_t *m) { \
    m[(x >> 7) & 7] ^= x + 0x##n##u; \
    if (x & 1) x = mix(x + 0x##n##u); else x += m[1]; \
    if (x & 6) m[2] += x; \
    x = mix(x ^ m[(x >> 9) & 7]); \
    if (x & 0x30) x -= 0x##n##u; \
    return mix(x) + m[3]; }
#define N16(M, p) M(p##0) M(p##1) M(p##2) M(p##3) M(p##4) M(p##5) M(p##6) M(p##7) M(p##8) M(p##9) M(p##a) M(p##b) M(p##c) M(p##d) M(p##e) M(p##f)
#define N256(M, p) N16(M, p##0) N16(M, p##1) N16(M, p##2) N16(M, p##3) N16(M, p##4) N16(M, p##5) N16(M, p##6) N16(M, p##7) \
    N16(M, p##8) N16(M, p##9) N16(M, p##a) N16(M, p##b) N16(M, p##c) N16(M, p##d) N16(M, p##e) N16(M, p##f)
#define N4096(M) N256(M, 0) N256(M, 1) N256(M, 2) N256(M, 3) N256(M, 4) N256(M, 5) N256(M, 6) N256(M, 7) \
    N256(M, 8) N256(M, 9) N256(M, a) N256(M, b) N256(M, c) N256(M, d) N256(M, e) N256(M, f)
N4096(F1)
#define NAME(n) f##n,
static uint64_t (*const functions[])(uint64_t, uint64_t *) = {N4096(NAME)};
enum { kFunctions = sizeof functions / sizeof *functions };

static atomic_uint arrived[kFunctions / kStep];

static void *run(void *result) {
    uint64_t x = 1, m[8] = {0};
    for (unsigned i = 0; i < kFunctions; ++i) {
        if (i % kStep == 0) {  // together again: the next functions are new to all
            atomic_fetch_add(&arrived[i / kStep], 1);
            while (atomic_load(&arrived[i / kStep]) < kThreads) {}
        }
        x = functions[i](x, m);
    }
    *(uint64_t *)result = x;
    return NULL;
}

int main(void) {
    pthread_t threads[kThreads];
    uint64_t sums[kThreads];
    for (int i = 0; i < kThreads; ++i) pthread_create(&threads[i], NULL, run, &sums[i]);
    for (int i = 0; i < kThreads; ++i) pthread_join(threads[i], NULL);
    for (int i = 1; i < kThreads; ++i)
        if (sums[i] != sums[0]) return printf("cold threads: %d has %llx, not %llx\n", i, sums[i], sums[0]), 1;
    printf("cold threads OK %llx\n", sums[0]);
    return 0;
}
