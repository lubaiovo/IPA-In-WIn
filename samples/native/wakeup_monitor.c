#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>
#include <sys/mman.h>
extern int proc_pid_rusage(int, int, void *);

// xnu-10002.81.5 bsd/sys/resource.h and 21D61 libsystem_kernel's syscall 446.
extern int proc_rlimit_control(pid_t, int, void *);
int main(void) {
    struct { uint32_t flags; int32_t rate; } state = {7, 99};
    if (proc_rlimit_control(-1, 1, &state) || state.flags != 2 || state.rate != -1) return 1;
    state.rate = 31;
    if (proc_rlimit_control(getpid(), 1, &state) || state.flags != 2 || state.rate != 31) return 2;
    state.flags = 4;
    if (proc_rlimit_control(getpid(), 1, &state) || state.flags != 2 || state.rate != -1) return 3;
    if (proc_rlimit_control(-1, 1, NULL) != -1 || errno != EFAULT) return 4;
    if (proc_rlimit_control(0x7ffffffe, 0, NULL) != -1 || errno != ESRCH) return 5;
    if (proc_rlimit_control(-1, 99, NULL) != -1 || errno != EINVAL) return 6;
    state.flags = 1; state.rate = 0;
    if (proc_rlimit_control(-1, 1, &state) != -1 || errno != EINVAL) return 7;
    // RLIMIT_FOOTPRINT_INTERVAL uses arg as a flag word, not a pointer.
    // rusage_info_v4: phys_footprint, lifetime and interval peaks.
    if (proc_rlimit_control(-1, 4, (void *)2) != -1 || errno != EINVAL) return 8;
    if (proc_rlimit_control(getpid(), 4, (void *)1)) return 9;
    uint64_t ru[37];
    const size_t length = 8 * 1024 * 1024;
    volatile char *p = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) return 10;
    for (size_t i = 0; i < length; i += 4096) p[i] = 1;
    if (proc_pid_rusage(getpid(), 4, ru) || ru[35] < ru[9] || ru[9] < length || ru[30] < ru[35]) return 11;
    const uint64_t high = ru[35];
    if (munmap((void *)p, length) || proc_pid_rusage(getpid(), 4, ru) || ru[9] >= high || ru[35] < high) return 12;
    if (proc_rlimit_control(-1, 4, (void *)3) || proc_pid_rusage(getpid(), 4, ru) ||
        ru[35] < ru[9] || ru[35] >= high || ru[30] < high) return 13;
    printf("footprint peak %llu reset %llu lifetime %llu\n", high, ru[35], ru[30]);
    puts("wakeups monitor disabled, query precedence, ESRCH/EFAULT/EINVAL verified");
    return 0;
}
