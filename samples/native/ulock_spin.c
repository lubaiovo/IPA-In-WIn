// Exercise libplatform with the data contention + adaptive spin flags used
// by libpthread-519 src/inline_internal.h. See XNU 10002.81.5 sys/ulock.h.
#include <errno.h>
#include <mach/mach.h>
#include <os/lock.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

extern int __ulock_wait(uint32_t, void *, uint64_t, uint32_t);
extern int __ulock_wake(uint32_t, void *, uint64_t);
extern void os_unfair_lock_lock_with_options(os_unfair_lock_t, uint32_t);
enum { Adaptive = 0x40000, Data = 0x10000, Wait = 2 | 0x1000000, Target = 1 | 0x200 | 0x1000000 };
#define CHECK(x) do { if (!(x)) { printf("failed line=%d errno=%d\n",__LINE__,errno); return 1; } } while (0)

static os_unfair_lock guard = OS_UNFAIR_LOCK_INIT;
static unsigned rounds, work, options, count;
static uint32_t state = 1;
static atomic_uint ready, go;

static uint32_t advance(uint32_t s) {
    for (unsigned j=0; j<work; ++j) s = (s ^ (s >> 13)) * 1664525u + 1013904223u;
    return s;
}

static void *worker(void *arg) {
    atomic_fetch_add(&ready, 1);
    while (!atomic_load(&go)) usleep(100);
    for (unsigned i=0; i<rounds; ++i) {
        os_unfair_lock_lock_with_options(&guard, options);
        state = advance(state);
        ++count;
        os_unfair_lock_unlock(&guard);
    }
    return NULL;
}

int main(int argc, char **argv) {
    pthread_t threads[16];
    unsigned n = argc>1 ? atoi(argv[1]) : 4;
    rounds = argc>2 ? atoi(argv[2]) : 5000;
    work = argc>3 ? atoi(argv[3]) : 4;
    options = Data | ((argc>4 && !atoi(argv[4])) ? 0 : Adaptive);
    CHECK(n && n<=16 && rounds && rounds<=1000000 && work && work<=256);
    uint32_t name = pthread_mach_thread_np(pthread_self()), word = name & ~1u;
    CHECK(__ulock_wait(Wait|Adaptive, &word, word, 1000) == -EOWNERDEAD);
    CHECK(__ulock_wake(Target, &word, name) == -ESRCH);
    word = MACH_PORT_DEAD;
    CHECK(__ulock_wait(Wait|Adaptive, &word, word, 1000) == -ETIMEDOUT);
    for (unsigned i=0; i<n; ++i) CHECK(!pthread_create(&threads[i], NULL, worker, NULL));
    while (atomic_load(&ready) != n) usleep(100);
    name = pthread_mach_thread_np(threads[0]);
    word = name & ~1u;
    CHECK(__ulock_wait(Wait|Adaptive, &word, word, 1000) == -ETIMEDOUT);
    const uint64_t begin = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    atomic_store(&go, 1);
    for (unsigned i=0; i<n; ++i) CHECK(!pthread_join(threads[i], NULL));
    const uint64_t end = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    // libpthread-519 pthread.c wakes the joiner before __bsdthread_terminate.
    // A joined thread may still have an active send right at this point.
    for (unsigned i=0; ; ++i) {
        mach_port_type_t rights = 0;
        kern_return_t ret = mach_port_type(mach_task_self(), name, &rights);
        if (ret == KERN_INVALID_NAME || (!ret && (rights & MACH_PORT_TYPE_DEAD_NAME))) break;
        CHECK(!ret && (rights & MACH_PORT_TYPE_SEND) && i < 1000);
        usleep(1000);
    }
    CHECK(__ulock_wait(Wait|Adaptive, &word, word, 1000) == -EOWNERDEAD);
    CHECK(__ulock_wake(Target, &word, name) == -ESRCH);
    CHECK(count == n*rounds);
    uint32_t expected = 1;
    for (unsigned i=0; i<count; ++i) expected = advance(expected);
    CHECK(state == expected);
    printf("threads=%u total=%u work=%u options=%x elapsed_us=%llu state=%08x owners verified\n",
           n, count, work, options, (unsigned long long)((end-begin)/1000), state);
    return 0;
}
