// xnu-10002.81.5 bsd/sys/proc_info.h proc_bsdinfo (the local device SDK
// exports proc_pidinfo but does not ship this private header).
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/event.h>
#include <sys/time.h>
#include <unistd.h>

extern int proc_pidinfo(int, int, uint64_t, void *, int);
extern int proc_pid_rusage(int, int, void *);
extern int proc_can_use_foreground_hw(int, uint32_t *);
extern uint64_t mach_absolute_time(void);
struct bsd_info {
    uint32_t flags, status, xstatus, pid, ppid, uid, gid, ruid, rgid, svuid, svgid, reserved;
    char comm[16], name[32];
    uint32_t nfiles, pgid, jobc, tdev, tpgid;
    int32_t nice;
    uint64_t sec, usec;
};
_Static_assert(sizeof(struct bsd_info) == 136, "arm64 proc_bsdinfo");
struct task_info {
    uint64_t virtual_size, resident_size, user, system, threads_user, threads_system;
    int32_t policy, faults, pageins, cow, sent, received, mach, unix_calls, csw, threads, runnable, priority;
};
struct task_all { struct bsd_info bsd; struct task_info task; };
_Static_assert(sizeof(struct task_all) == 232, "arm64 proc_taskallinfo");

int main(void) {
    struct bsd_info a = {0}, b = {0};
    int pid = getpid();
    struct timeval now;
    if (gettimeofday(&now, NULL) || proc_pidinfo(pid, 3, 0, &a, sizeof a) != sizeof a ||
        a.pid != (unsigned)pid || a.uid != getuid() || a.gid != getgid() ||
        a.status != 2 || a.flags != 0x4030 || a.pgid != (unsigned)pid || a.tdev != UINT32_MAX ||
        strcmp(a.comm, "NativeProcessBs") || strcmp(a.name, "NativeProcessBsdInfo") ||
        !a.sec || a.usec >= 1000000 || a.sec > (uint64_t)now.tv_sec ||
        (a.sec == (uint64_t)now.tv_sec && a.usec > (uint64_t)now.tv_usec)) return 1;
    if (a.nfiles != 25) return 2;
    int fds[26];
    for (unsigned i = 0; i < 26; ++i)
        if ((fds[i] = kqueue()) < 0) return 3;
    if (proc_pidinfo(pid, 3, 0, &b, sizeof b) != sizeof b || b.nfiles != 50) return 4;
    for (unsigned i = 0; i < 26; ++i) if (close(fds[i])) return 5;
    if (proc_pidinfo(pid, 3, 0, &b, sizeof b) != sizeof b || b.nfiles != 50 ||
        a.sec != b.sec || a.usec != b.usec) return 6;
    if (proc_pidinfo(pid, 3, 0, &b, sizeof b - 1) != 0 || errno != ENOMEM ||
        proc_pidinfo(pid + 1, 3, 0, &b, sizeof b) != 0 || errno != ESRCH ||
        proc_pidinfo(pid, 3, 0, (void *)1, sizeof b) != 0 || errno != EFAULT) return 7;
    struct task_all all = {0};
    if (proc_pidinfo(pid, 2, 0, &all, sizeof all) != sizeof all || all.bsd.pid != (unsigned)pid ||
        all.bsd.sec != a.sec || !all.task.virtual_size || !all.task.resident_size ||
        all.task.user < all.task.threads_user || all.task.system < all.task.threads_system ||
        all.task.policy != 1 || all.task.priority != 31 || all.task.threads < 1 ||
        all.task.runnable < 1 || all.task.runnable > all.task.threads || !all.task.unix_calls) return 8;
    if (proc_pidinfo(pid, 2, 0, &all, sizeof all - 1) != 0 || errno != ENOMEM ||
        proc_pidinfo(pid + 1, 2, 0, &all, sizeof all) != 0 || errno != ESRCH) return 9;
    // libproc proc_pid_rusage -> proc_info(PROC_INFO_CALL_PIDRUSAGE): the
    // flavor selects a prefix of rusage_info_v6 (464 bytes; v4 is 296).
    uint64_t ru[60];
    memset(ru, 0xa5, sizeof ru);
    uint64_t before = mach_absolute_time();
    if (proc_pid_rusage(pid, 6, (void *)ru)) return 10;
    if (ru[58] != 0xa5a5a5a5a5a5a5a5ull || (!ru[0] && !ru[1]) || !(ru[2] + ru[3]) || !ru[8] ||
        !ru[9] || !ru[10] || ru[10] > before || ru[11]) return 11;
    memset(ru, 0xa5, sizeof ru);
    if (proc_pid_rusage(pid, 4, (void *)ru) || ru[37] != 0xa5a5a5a5a5a5a5a5ull || !ru[30]) return 12;
    if (proc_pid_rusage(pid, 7, (void *)ru) != -1 || errno != EINVAL ||
        proc_pid_rusage(pid + 1, 6, (void *)ru) != -1 || errno != ESRCH ||
        proc_pid_rusage(pid, 6, (void *)1) != -1 || errno != EFAULT) return 13;
    // libproc proc_can_use_foreground_hw: proc_info(PROC_INFO_CALL_CANUSEFGHW,
    // pid, 0, 0, &reason, sizeof reason). This App is the foreground application.
    uint32_t reason = 77;
    if (proc_can_use_foreground_hw(pid, &reason) != 1 || reason != 0) return 14;
    reason = 77;
    if (proc_can_use_foreground_hw(0, &reason) != -1 || errno != EINVAL || reason != 99) return 15;
    // launchd spawns jobs with posix_spawnattr_set_login_np(UserName).
    const char *login = getlogin();
    char buffer[16];
    if (!login || strcmp(login, "mobile") || getlogin_r(buffer, sizeof buffer) || strcmp(buffer, "mobile")) return 16;
    puts("proc_bsdinfo size=136 names=15/20 fd-capacity=25/50/50 errors=12,3,14 rusage=464/296 fghw=1 login=mobile");
    return 0;
}
