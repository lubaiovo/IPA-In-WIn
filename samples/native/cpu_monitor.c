// 进程级逐线程 CPU 监控（process_policy 的 RUSAGE_CPU）。
// 依据 xnu-10002.81.5 bsd/kern/process_policy.c handle_cpuuse、
// osfmk/kern/task_policy.c task_set_cpuusage / task_get_cpuusage、
// osfmk/kern/ledger.c，以及 Libsyscall libproc.c 的 proc_*_cpumon* 包装。
//
// 参数：
//   （无）  只检查策略的设置与读回，不让任何线程接近限额
//   idle   设 10%/1 s 后让线程大多休眠 2.5 s，应正常退出
//   exceed 设 10%/1 s 后新线程忙循环，运行器必须明确停在 EXC_RESOURCE
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

extern int proc_get_cpumon_params(pid_t, int *, int *);
extern int proc_set_cpumon_params(pid_t, int, int);
extern int proc_set_cpumon_defaults(pid_t);
extern int proc_disable_cpumon(pid_t);
extern int proc_resume_cpumon(pid_t);
extern int __process_policy(int, int, int, int, void *, pid_t, uint64_t);

// bsd/sys/process_policy.h
struct cpuusage_attr { uint32_t policy, percentage; uint64_t interval, deadline; };
enum { SCOPE_PROCESS = 1, POLICY_RESOURCE_USAGE = 4, RUSAGE_CPU = 3 };
enum { ACTION_APPLY = 1, ACTION_RESTORE = 2, ACTION_ENABLE = 5, ACTION_SET = 10, ACTION_GET = 11, ACTION_REMOVE = 13 };

static int raw(int action, struct cpuusage_attr *attr) {
    return __process_policy(SCOPE_PROCESS, action, POLICY_RESOURCE_USAGE, RUSAGE_CPU, attr, 0, 0);
}

static int get(struct cpuusage_attr *attr) {
    memset(attr, 0x5a, sizeof *attr);
    return raw(ACTION_GET, attr);
}

static int expect(int percentage, int interval) {
    struct cpuusage_attr a;
    if (get(&a)) return 0;
    if (!percentage) return a.policy == 0 && a.percentage == 0 && a.interval == 0 && a.deadline == 0;
    return a.policy == 5 && a.percentage == (uint32_t)percentage && a.interval == (uint64_t)interval && a.deadline == 0;
}

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

static volatile uint64_t sink;
static void *busy(void *seconds) {
    const double end = now() + *(double *)seconds;
    while (now() < end)
        for (int i = 0; i < 100000; i++) sink += i;
    return NULL;
}

static void *nap(void *unused) {
    (void)unused;
    for (int i = 0; i < 25; i++) usleep(100 * 1000);
    return NULL;
}

int main(int argc, char **argv) {
    const pid_t self = getpid();
    const int root = geteuid() == 0;
    int percentage = -1, interval = -1;
    struct cpuusage_attr a;

    if (argc > 1) {
        if (proc_set_cpumon_params(self, 10, 1)) return 40;
        if (!expect(10, 1)) return 41;
        pthread_t t;
        if (!strcmp(argv[1], "idle")) {
            if (pthread_create(&t, NULL, nap, NULL)) return 42;
            nap(NULL);
            pthread_join(t, NULL);
            if (!expect(10, 1)) return 43;
            puts("cpu monitor idle threads stayed under 10% of 1 s");
            return 0;
        }
        if (!strcmp(argv[1], "exceed")) {
            double seconds = 5;
            if (pthread_create(&t, NULL, busy, &seconds)) return 44;
            pthread_join(t, NULL);
            puts("cpu monitor busy thread was not stopped");
            return 45;
        }
        return 46;
    }

    // task_get_cpuusage without any limit: policy and values zero.
    if (!expect(0, 0)) return 1;
    if (proc_get_cpumon_params(self, &percentage, &interval) || percentage || interval) return 2;

    // proc_disable_cpumon: PROC_POLICY_CPUMON_DISABLE. Only a privileged
    // caller disables; others get the defaults (50% over 180 s).
    if (proc_disable_cpumon(self)) return 3;
    if (!expect(root ? 0 : 50, root ? 0 : 180)) return 4;

    // proc_set_cpumon_defaults: PROC_POLICY_CPUMON_DEFAULTS.
    if (proc_set_cpumon_defaults(self)) return 5;
    if (!expect(50, 180)) return 6;
    if (proc_get_cpumon_params(self, &percentage, &interval) || percentage != 50 || interval != 180) return 7;

    // Explicit parameters, and the global caps for an unprivileged caller.
    if (proc_set_cpumon_params(self, 30, 60) || !expect(30, 60)) return 8;
    if (proc_set_cpumon_params(self, 80, 600) || !expect(root ? 80 : 50, root ? 600 : 180)) return 9;
    if (proc_set_cpumon_params(self, 30, 60) || !expect(30, 60)) return 10;
    // An interval of -1 keeps the interval of an active monitor.
    if (proc_set_cpumon_params(self, 40, -1) || !expect(40, 60)) return 11;
    // Interval 0 means a one-second refill; percentage over 100 is capped.
    if (root) {
        if (proc_set_cpumon_params(self, 200, 0) || !expect(100, 1)) return 12;
        if (proc_set_cpumon_params(self, 40, 60) || !expect(40, 60)) return 13;
    } else {
        if (proc_set_cpumon_params(self, 20, 0) || !expect(20, 1)) return 12;
        if (proc_set_cpumon_params(self, 40, 60) || !expect(40, 60)) return 13;
    }
    // Percentage 0 changes nothing.
    if (proc_set_cpumon_params(self, 0, 5) || !expect(40, 60)) return 14;

    // proc_set_task_ruse_cpu: the matrix of supported configurations.
    a = (struct cpuusage_attr){5, 10, 1, 7};
    if (raw(ACTION_SET, &a) != -1 || errno != ENOTSUP) return 15;      // NOTIFY_EXC with a deadline
    a = (struct cpuusage_attr){1, 0, 0, 7};
    if (raw(ACTION_SET, &a) != -1 || errno != ENOTSUP) return 16;      // THROTTLE with a deadline
    a = (struct cpuusage_attr){2, 10, 0, 0};
    if (raw(ACTION_SET, &a) != -1 || errno != ENOTSUP) return 17;      // SUSPEND with a percentage
    a = (struct cpuusage_attr){6, 10, 1, 0};
    if (raw(ACTION_APPLY, &a) != -1 || errno != EINVAL) return 18;     // unknown policy
    a = (struct cpuusage_attr){0, 0, 0, 0};
    if (raw(ACTION_SET, &a)) return 19;                                // nothing to install
    a = (struct cpuusage_attr){4, 0, 0, 0};
    if (raw(ACTION_SET, &a)) return 20;
    if (raw(ACTION_REMOVE, &a) != -1 || errno != EINVAL) return 21;
    if (raw(ACTION_SET, (void *)8) != -1 || errno != EFAULT) return 22;
    if (__process_policy(SCOPE_PROCESS, ACTION_GET, POLICY_RESOURCE_USAGE, RUSAGE_CPU, (void *)8, 0, 0) != -1 ||
        errno != EFAULT) return 23;
    if (!expect(40, 60)) return 24;

    // proc_clear_task_ruse_cpu: only a privileged caller disables.
    if (raw(ACTION_RESTORE, NULL)) return 25;
    if (!expect(root ? 0 : 40, root ? 0 : 60)) return 26;
    // task_resume_cpumon: without parameters KERN_INVALID_ARGUMENT (4)
    // comes back as the error; with parameters it re-enables.
    errno = 0;
    const int resumed = proc_resume_cpumon(self);
    if (root ? resumed != -1 || errno != 4 : resumed != 0) return 27;
    if (!expect(root ? 0 : 40, root ? 0 : 60)) return 28;

    printf("uid %d: get/set/defaults/caps/matrix/restore/resume verified\n", (int)geteuid());
    puts("cpu monitor policy verified");
    return 0;
}
