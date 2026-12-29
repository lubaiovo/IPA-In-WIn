// XNU 10002.81.5 osfmk/kern/clock.c mach_wait_until_trap and
// waitq.c waitq_assert_wait64_locked: a zero raw deadline arms no timer.
#include <mach/mach_time.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <unistd.h>

static _Atomic unsigned entered, returned;
static kern_return_t raw(uint64_t deadline) {
    register uint64_t x0 __asm("x0") = deadline;
    register uint64_t x16 __asm("x16") = 0xaabbccddffffffa6ull;
    __asm volatile("svc #0x80" : "+r"(x0) : "r"(x16) : "memory", "cc");
    return (kern_return_t)x0;
}

static void *park(void *arg) {
    atomic_fetch_add(&entered, 1);
    raw(arg ? UINT64_MAX : 0);
    atomic_fetch_add(&returned, 1);
    return NULL;
}

int main(void) {
    mach_timebase_info_data_t scale;
    if (mach_timebase_info(&scale) || !scale.numer || !scale.denom) return 1;
    if (mach_wait_until(1) != KERN_SUCCESS || raw(mach_absolute_time()) != KERN_SUCCESS) return 2;
    pthread_t threads[2];
    if (pthread_create(&threads[0], NULL, park, NULL) ||
        pthread_create(&threads[1], NULL, park, &threads[1])) return 3;
    while (atomic_load(&entered) != 2) usleep(1000);
    const uint64_t delay = 20000000ull * scale.denom / scale.numer;
    for (unsigned i = 0; i < 3; ++i) {
        const uint64_t deadline = mach_absolute_time() + delay;
        if ((i == 1 ? raw(deadline) : mach_wait_until(deadline)) != KERN_SUCCESS ||
            mach_absolute_time() < deadline) return 4;
    }
    if (atomic_load(&returned)) return 5;
    puts("Mach wait: past, three deadlines, zero and uint64 max blocked until exit");
    return 0;
}
