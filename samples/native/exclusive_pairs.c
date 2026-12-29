// Load-exclusive and store-exclusive of all sizes between threads (Arm ARM
// B2.9): no increment is lost, neighbours of one variable stay whole, and a
// store-exclusive fails after another one, also when the old value is back.
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define CHECK(...) do { if (!(__VA_ARGS__)) { printf("line %d: %s\n", __LINE__, #__VA_ARGS__); return 1; } } while (0)
enum { kThreads = 6, kRounds = 60000 };

#define ADD(NAME, TYPE, LOAD, STORE, REG) \
    static void NAME(TYPE *p) { \
        uint64_t value; uint32_t failed; \
        do __asm__ volatile(LOAD " %" REG "0, [%2]\n add %w0, %w0, #1\n " STORE " %w1, %" REG "0, [%2]" \
                            : "=&r"(value), "=&r"(failed) : "r"(p) : "memory"); while (failed); \
    }
ADD(add1, uint8_t, "ldxrb", "stxrb", "w")
ADD(add2, uint16_t, "ldaxrh", "stlxrh", "w")
ADD(add4, uint32_t, "ldxr", "stxr", "w")
static void add8(uint64_t *p) {
    uint64_t value; uint32_t failed;
    do __asm__ volatile("ldaxr %0, [%2]\n add %0, %0, #1\n stlxr %w1, %0, [%2]" : "=&r"(value), "=&r"(failed) : "r"(p) : "memory"); while (failed);
}
static int torn;
static void add16(uint64_t *p) { // both halves always go together
    uint64_t low, high; uint32_t failed;
    do {
        __asm__ volatile("ldaxp %0, %1, [%3]\n add %0, %0, #1\n add %1, %1, #3\n stlxp %w2, %0, %1, [%3]"
                         : "=&r"(low), "=&r"(high), "=&r"(failed) : "r"(p) : "memory");
    } while (failed);
    if (high != low * 3) __atomic_store_n(&torn, 1, __ATOMIC_RELAXED);
}

static struct { _Alignas(16) uint8_t bytes[4]; uint16_t halves[2]; uint32_t words[2]; uint64_t longs[2]; _Alignas(16) uint64_t pair[2]; } shared;
static struct { _Alignas(64) uint64_t value; } own[kThreads];
static void *run(void *context) {
    const int id = (int)(intptr_t)context;
    for (int i = 0; i < kRounds; ++i) {
        add1(&shared.bytes[id & 3]);
        add2(&shared.halves[id & 1]);
        add4(&shared.words[id & 1]);
        add8(&shared.longs[id & 1]);
        add16(shared.pair);
        add8(&own[id].value);
    }
    return 0;
}

// Another thread stores between the two halves of this one.
static uint64_t cell = 5;
static _Atomic int step;
static void store(uint64_t from, uint64_t to) {
    uint64_t value; uint32_t failed;
    do {
        __asm__ volatile("ldxr %0, [%2]\n stxr %w1, %3, [%2]" : "=&r"(value), "=&r"(failed) : "r"(&cell), "r"(to) : "memory");
    } while (failed || value != from);
}
static void *between(void *unused) {
    (void)unused;
    while (step != 1) ;
    store(5, 6);
    store(6, 5);
    step = 2;
    return 0;
}

int main(void) {
    pthread_t threads[kThreads];
    for (intptr_t i = 0; i < kThreads; ++i) CHECK(!pthread_create(&threads[i], 0, run, (void *)i));
    for (int i = 0; i < kThreads; ++i) CHECK(!pthread_join(threads[i], 0));
    for (int i = 0; i < 4; ++i) CHECK(shared.bytes[i] == (uint8_t)(kRounds * (i < 2 ? 2 : 1)));
    for (int i = 0; i < 2; ++i)
        CHECK(shared.halves[i] == (uint16_t)(kRounds * 3) && shared.words[i] == kRounds * 3 && shared.longs[i] == kRounds * 3);
    CHECK(shared.pair[0] == kRounds * kThreads && shared.pair[1] == kRounds * kThreads * 3 && !torn);
    for (int i = 0; i < kThreads; ++i) CHECK(own[i].value == kRounds);

    uint64_t value, other = 0; uint32_t failed;
    CHECK(!pthread_create(&threads[0], 0, between, 0));
    __asm__ volatile("ldxr %0, [%1]" : "=&r"(value) : "r"(&cell) : "memory");
    step = 1;
    while (step != 2) ;
    __asm__ volatile("stxr %w0, %2, [%1]" : "=&r"(failed) : "r"(&cell), "r"((uint64_t)9) : "memory");
    CHECK(value == 5 && failed && cell == 5);
    CHECK(!pthread_join(threads[0], 0));

    // Without a reservation, for another address, and twice for one reservation.
    __asm__ volatile("ldxr %0, [%2]\n clrex\n stxr %w1, %3, [%2]" : "=&r"(value), "=&r"(failed) : "r"(&cell), "r"((uint64_t)9) : "memory");
    CHECK(failed && cell == 5);
    __asm__ volatile("ldxr %0, [%2]\n stxr %w1, %3, [%4]" : "=&r"(value), "=&r"(failed) : "r"(&cell), "r"((uint64_t)9), "r"(&other) : "memory");
    CHECK(failed && !other);
    uint32_t again;
    do __asm__ volatile("ldxr %0, [%3]\n stxr %w1, %4, [%3]\n stxr %w2, %4, [%3]"
                        : "=&r"(value), "=&r"(failed), "=&r"(again) : "r"(&cell), "r"((uint64_t)7) : "memory"); while (failed);
    CHECK(again && cell == 7);
    puts("PASS exclusive pairs");
    return 0;
}
