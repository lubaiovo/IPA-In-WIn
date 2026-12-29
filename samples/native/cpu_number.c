// The number of the core in TPIDR_EL0 (xnu-10002.81.5 osfmk/arm64/cswitch.s set_thread_registers, libsyscall/os/tsd.h
// _os_cpu_number). malloc takes a magazine by it: threads that run at the same time must not all have the same one.
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

static _Atomic int ready;
static _Atomic uint64_t seen;
static _Atomic int wrong;
static int cores;

static void* run(void* unused) {
    ++ready;
    while (ready < 4) sched_yield();
    const uint64_t end = clock_gettime_nsec_np(CLOCK_MONOTONIC) + 300000000;
    while (clock_gettime_nsec_np(CLOCK_MONOTONIC) < end) {
        uint64_t value;
        getppid(); // back from the kernel
        __asm__ volatile("mrs %0, TPIDR_EL0" : "=r"(value));
        if ((value & 0xfff) >= (uint64_t)cores || value >> 12) wrong = 1; // one cluster: hw.nperflevels is 1
        else seen |= 1ull << (value & 0xfff);
    }
    return unused;
}

int main(void) {
    size_t size = sizeof cores;
    if (sysctlbyname("hw.ncpu", &cores, &size, NULL, 0)) return 1;
    pthread_t threads[4];
    for (int i = 0; i < 4; ++i)
        if (pthread_create(&threads[i], NULL, run, NULL)) return 2;
    for (int i = 0; i < 4; ++i) pthread_join(threads[i], NULL);
    const int count = __builtin_popcountll(seen);
    printf("cores %d, four threads were on %d of them, wrong %d\n", cores, count, wrong);
    if (wrong || (cores > 1 && count < 2)) return 3;
    puts("PASS the number of the core");
    return 0;
}
