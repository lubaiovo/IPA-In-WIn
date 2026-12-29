// Measure hot guest calls, including the return to translated code. Use raw
// selectors for cached interfaces (getpid and mach_task_self in particular).
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <semaphore.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/time.h>
#include <unistd.h>

extern int __ulock_wake(uint32_t, void *, uint64_t);

static inline uint64_t counter(void) {
    uint64_t t;
    __asm volatile("mrs %0,cntvct_el0" : "=r"(t) :: "memory");
    return t;
}

// xnu-10002.81.5 osfmk/arm64/sleh.c handle_svc, kern/syscall_sw.c
// and bsd/kern/syscalls.master. BSD calls also return x1 and carry.
static inline uint64_t svc(int number) {
    register int x16 __asm("w16") = number;
    register uint64_t x0 __asm("x0");
    __asm volatile("svc #0x80" : "=r"(x0) : "r"(x16) : "x1", "cc", "memory");
    return x0;
}

enum { rounds = 15, batch = 16384 };
static uint64_t readings[rounds];
static mach_timebase_info_data_t scale;

static void report(const char *name, unsigned count) {
    for (int i = 1; i < rounds; ++i) {
        uint64_t t = readings[i];
        int j = i;
        while (j && readings[j-1] > t) { readings[j] = readings[j-1]; --j; }
        readings[j] = t;
    }
    double ns = (double)scale.numer / scale.denom / count;
    printf("%-20s median %8.2f ns min %8.2f ns\n", name, readings[rounds/2]*ns, readings[0]*ns);
}

// Discard one warm-up batch. Keep checks and resource cleanup outside timing
// where possible. The empty loop gives a floor, never subtracted.
#define MEASURE(label, n, body, cleanup) do { \
    for (int r = -1; r < rounds; ++r) { \
        uint64_t start = counter(); \
        for (unsigned i = 0; i < (n); ++i) { body; } \
        uint64_t end = counter(); \
        if (end < start) return 10; \
        if (r >= 0) readings[r] = end - start; \
        cleanup; \
    } \
    report(label, n); \
} while (0)

int main(int argc, char **argv) {
    struct timeval tv;
    if (mach_timebase_info(&scale)) return 1;
    if (argc > 1) { // Short trace: look for -3 and BSD 116 between writes.
        write(1, "begin\n", 6);
        for (int pass = 0; pass < 2; ++pass) {
            if (pass) usleep(1100000); // expire __commpage_gettimeofday's one-second window
            for (int i = 0; i < 64; ++i) {
                uint64_t lo = counter(), t = mach_absolute_time();
                if (t < lo || t > counter() || gettimeofday(&tv, NULL)) return 2;
            }
        }
        write(1, "end\n", 4);
        return 0;
    }
    MEASURE("loop", batch*8, __asm volatile("" ::: "memory"), (void)0);
    MEASURE("CNTVCT_EL0", batch*8, counter(), (void)0);
    MEASURE("mach_absolute_time", batch*8, mach_absolute_time(), (void)0);
    MEASURE("gettimeofday", batch*4, if (gettimeofday(&tv, NULL)) return 3, (void)0);
    uint64_t pid = getpid();
    MEASURE("svc getpid", batch*4, if (svc(20) != pid) return 4, (void)0);
    MEASURE("svc time", batch*4, svc(-3), (void)0);
    mach_port_t task = mach_task_self();
    MEASURE("svc task_self", batch, if (svc(-28) != task) return 5,
            if (mach_port_mod_refs(task, task, MACH_PORT_RIGHT_SEND, -batch)) return 6);
    uint32_t word = 0;
    MEASURE("ulock_wake", batch*4, if (__ulock_wake(0x01000001, &word, 0) != -ENOENT) return 7, (void)0);
    const char *name = "svc.speed";
    sem_t *s = sem_open(name, O_CREAT | O_EXCL, 0600, 0);
    if (s == SEM_FAILED || sem_unlink(name)) return 8;
    MEASURE("sem_post", batch, if (sem_post(s)) return 9,
            for (unsigned j = 0; j < batch; ++j) if (sem_trywait(s)) return 11);
    return sem_close(s) != 0;
}
