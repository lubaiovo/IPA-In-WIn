// Two-thread A64 ordering checks. Build with -mcpu=apple-a12 for LSE and RCpc.
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>

#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)
enum { rounds = 100000, iterations = 1000000 };
typedef struct { _Alignas(128) unsigned v; } Line;
static Line ready, ack, data, x, y, start, done, observed, count, next, owner, guarded;
static Line cell, phase, flags;

static inline void publish(Line *p, unsigned v) {
    __asm__ volatile("stlr %w0, [%1]" :: "r"(v), "r"(p) : "memory");
}

static inline unsigned acquire(Line *p) {
    unsigned v;
    __asm__ volatile("ldar %w0, [%1]" : "=r"(v) : "r"(p) : "memory");
    return v;
}

static void wait_for(Line *p, unsigned n) {
    while (acquire(p) != n) {}
}

// The reader acknowledges each message before the writer reuses the payload.
static unsigned messages(int reader) {
    unsigned errors = 0;
    for (unsigned n = 1; n <= 2 * rounds; ++n) {
        if (!reader) {
            wait_for(&ack, n - 1);
            __atomic_store_n(&data.v, ~n, __ATOMIC_RELAXED);
            if (n <= rounds) publish(&ready, n);
            else __asm__ volatile("dmb ishst\n str %w0, [%1]" :: "r"(n), "r"(&ready) : "memory");
        } else {
            if (n <= rounds) wait_for(&ready, n);
            else {
                unsigned v;
                do __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(&ready) : "memory"); while (v != n);
                __asm__ volatile("dmb ishld" ::: "memory");
            }
            errors += __atomic_load_n(&data.v, __ATOMIC_RELAXED) != ~n;
            publish(&ack, n);
        }
    }
    return errors;
}

// Separate the start and finish handshakes from the actual Store->Load pair.
static unsigned buffering(int peer) {
    unsigned errors = 0;
    Line *a = peer ? &x : &y, *b = peer ? &y : &x;
    for (unsigned n = 1; n <= 2 * rounds; ++n) {
        if (peer) wait_for(&start, n);
        else {
            __atomic_store_n(&x.v, 0, __ATOMIC_RELAXED);
            __atomic_store_n(&y.v, 0, __ATOMIC_RELAXED);
            publish(&start, n);
        }
        unsigned r;
        if (n <= rounds)
            __asm__ volatile("stlr %w1, [%2]\n ldar %w0, [%3]"
                             : "=r"(r) : "r"(n), "r"(a), "r"(b) : "memory");
        else
            __asm__ volatile("str %w1, [%2]\n dmb ish\n ldr %w0, [%3]"
                             : "=r"(r) : "r"(n), "r"(a), "r"(b) : "memory");
        if (peer) {
            __atomic_store_n(&observed.v, r, __ATOMIC_RELAXED);
            publish(&done, n);
        } else {
            wait_for(&done, n);
            unsigned s = __atomic_load_n(&observed.v, __ATOMIC_RELAXED);
            errors += (!r && !s) || (r && r != n) || (s && s != n);
        }
    }
    return errors;
}

static void increment(void) {
    unsigned v, failed;
    do __asm__ volatile("ldaxr %w0, [%2]\n add %w0, %w0, #1\n stlxr %w1, %w0, [%2]"
                        : "=&r"(v), "=&r"(failed) : "r"(&count) : "memory"); while (failed);
}

// A compare of the value alone cannot detect an intervening pair of stores.
static unsigned reservation(int peer) {
    unsigned v, failed;
    if (peer) {
        wait_for(&phase, 1);
        for (unsigned i = 0; i < 2; ++i) {
            do __asm__ volatile("ldxr %w0, [%2]\n stxr %w1, %w3, [%2]"
                                : "=&r"(v), "=&r"(failed) : "r"(&cell), "r"(1 - i) : "memory"); while (failed);
        }
        publish(&phase, 2);
        return 0;
    }
    __asm__ volatile("ldxr %w0, [%1]" : "=r"(v) : "r"(&cell) : "memory");
    publish(&phase, 1);
    wait_for(&phase, 2);
    __asm__ volatile("stxr %w0, %w1, [%2]" : "=&r"(failed) : "r"(3), "r"(&cell) : "memory");
    return v || !failed || acquire(&cell);
}

static unsigned tickets(void) {
    unsigned errors = 0;
    for (unsigned i = 0; i < rounds; ++i) {
        unsigned ticket, current;
        __asm__ volatile("ldadd %w1, %w0, [%2]" : "=r"(ticket) : "r"(1), "r"(&next) : "memory");
        do __asm__ volatile("ldapr %w0, [%1]" : "=r"(current) : "r"(&owner) : "memory"); while (current != ticket);
        unsigned v = __atomic_load_n(&guarded.v, __ATOMIC_RELAXED);
        errors += v != ticket;
        __atomic_store_n(&guarded.v, v + 1, __ATOMIC_RELAXED);
        publish(&owner, ticket + 1);
    }
    return errors;
}

static void *run(void *arg) {
    int peer = arg != NULL;
    unsigned errors = messages(peer);
    errors += buffering(peer);
    errors += reservation(peer);
    for (unsigned i = 0; i < iterations; ++i) increment();
    // Disjoint masks in the same word must not lose one another's updates.
    unsigned shift = peer ? 8 : 0;
    for (unsigned i = 0; i < rounds; ++i)
        __asm__ volatile("stset %w0, [%3]\n steor %w1, [%3]\n stclr %w2, [%3]"
                         :: "r"(3u << shift), "r"(4u << shift), "r"(2u << shift), "r"(&flags) : "memory");
    errors += tickets();
    return (void *)(uintptr_t)errors;
}

// Check narrow stores, adjacent bytes, live source registers and a live old value.
static int bit_ops(void) {
    uint64_t bits = 0xff00112233445500ull, old;
    __asm__ volatile("stsetlb %w1, [%3]\n steorh %w2, [%3]\n stclrl %1, [%3]\n ldsetal %1, %0, [%3]"
                     : "=&r"(old) : "r"(0x8000000000000081ull), "r"(0x8102), "r"(&bits) : "memory");
    CHECK(old == 0x7f0011223344d402ull && bits == 0xff0011223344d483ull);
    return 0;
}

int main(void) {
    pthread_t thread;
    void *result;
    CHECK(!pthread_create(&thread, NULL, run, &thread));
    CHECK(!run(NULL));
    CHECK(!pthread_join(thread, &result) && !result);
    CHECK(flags.v == 0x101);
    CHECK(count.v == iterations * 2 && next.v == rounds * 2 && owner.v == next.v && guarded.v == next.v);
    CHECK(!bit_ops());
    unsigned equal;
    __asm__ volatile("cmp %w1, #0\n dmb ish\n cset %w0, eq" : "=r"(equal) : "r"(flags.v) : "cc", "memory");
    CHECK(!equal);

    // Time the hot loops only, without thread startup or scheduling handshakes.
    mach_timebase_info_data_t tb;
    CHECK(!mach_timebase_info(&tb));
    unsigned v = 0;
    uint64_t t0 = mach_absolute_time();
    for (unsigned i = 0; i < iterations; ++i) {
        __asm__ volatile(".rept 4\n str %w1, [%2]\n dmb ish\n ldr %w0, [%2]\n .endr"
                         : "=&r"(v) : "r"(i), "r"(&x) : "memory");
    }
    uint64_t t1 = mach_absolute_time();
    CHECK(v == iterations - 1);
    for (unsigned i = 0; i < iterations; ++i) increment();
    uint64_t t2 = mach_absolute_time();
    CHECK(count.v == iterations * 3);
    x.v = 0;
    for (unsigned i = 0; i < iterations; ++i)
        __asm__ volatile("stset %w0, [%3]\n steor %w1, [%3]\n stclr %w2, [%3]"
                         :: "r"(3), "r"(4), "r"(2), "r"(&x) : "memory");
    uint64_t t3 = mach_absolute_time();
    CHECK(x.v == 1);
    double scale = (double)tb.numer / tb.denom / iterations;
    printf("PASS atomic order: ns/op dmb=%.3f exclusive=%.3f bits=%.3f\n",
           (t1 - t0) * scale / 4, (t2 - t1) * scale, (t3 - t2) * scale / 3);
    return 0;
}
