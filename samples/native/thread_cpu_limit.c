#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

// A thread that may only use a share of its CPU: xnu-10002.81.5 bsd/sys/resource.h RLIMIT_THREAD_CPULIMITS (3), as
// proc_setthread_cpupercent of 21D61 libsystem_kernel asks for it. UIKit limits its animation thread to 90% of 30 ms.
extern int proc_rlimit_control(pid_t, int, void *);
extern int proc_setthread_cpupercent(uint8_t percentage, uint32_t milliseconds);

static double now(clockid_t clock) { return clock_gettime_nsec_np(clock) / 1e6; }

// Milliseconds of wall time for `work` ms of a thread that never waits by itself.
static double busy(double work) {
    const double begin = now(CLOCK_UPTIME_RAW);
    volatile unsigned count = 0;
    for (double used = 0, last = begin; used < work;) {
        for (int i = 0; i < 20000; ++i) ++count;
        getppid(); // the end of a kernel call is where the thread may have to wait
        const double at = now(CLOCK_UPTIME_RAW);
        if (at - last < 5) used += at - last; // else it waited
        last = at;
    }
    return now(CLOCK_UPTIME_RAW) - begin;
}

static void *limited(void *percentage) {
    if (proc_setthread_cpupercent((uint8_t)(uintptr_t)percentage, 30)) return NULL;
    static double wall[2];
    double *result = &wall[(uintptr_t)percentage == 90];
    *result = busy(300);
    return result;
}

int main(void) {
    const uintptr_t refused[] = {0, 100 | 30 << 8, 255 | 30 << 8, 90, 30 << 8};
    for (int i = 0; i < 5; ++i)
        if (proc_rlimit_control(-1, 3, (void *)refused[i]) != -1 || errno != EINVAL) { printf("case %d\n", i); return 1; }
    if (proc_rlimit_control(getpid(), 3, (void *)(90 | 30 << 8)) != -1 || errno != EINVAL) return 2;
    const double free_time = busy(300);
    double *wall[2] = {0};
    for (int i = 0; i < 2; ++i) {
        pthread_t thread;
        if (pthread_create(&thread, NULL, limited, (void *)(uintptr_t)(i ? 90 : 25)) || pthread_join(thread, (void **)&wall[i]) || !wall[i]) return 3;
    }
    const double after = busy(100);
    printf("300 ms of work: free %.0f, 25%% %.0f, 90%% %.0f; others after it %.0f of 100\n", free_time, *wall[0], *wall[1], after);
    if (*wall[0] < 800 || *wall[1] > *wall[0] / 2 || after > 400) return 4;
    puts("thread CPU limits verified");
    return 0;
}
