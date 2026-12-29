// xnu-10002.81.5 bsd/kern/sys_generic.c, osfmk/kern/ledger.h and task.c.
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

struct info { char name[32]; int64_t id, count; };
struct key { char name[32], group[32], unit[32]; };
struct entry { int64_t balance, credit, debit, limit, period, since; };
#define CHECK(x) do { if (!(x)) { printf("ledger line %d errno %d\n", __LINE__, errno); return 1; } } while (0)
#define ERROR(expected, ...) CHECK(syscall(373, __VA_ARGS__) == -1 && errno == expected)

int main(void) {
    int pid = getpid(), n = -1;
    struct info info, again;
    struct key keys[62] = {0};
    struct entry e[62] = {0};
    ERROR(EINVAL, 3, -1, NULL, NULL);
    ERROR(EINVAL, 4, pid, NULL, NULL);
    ERROR(EFAULT, 1, -1, NULL, NULL);
    ERROR(EINVAL, 1, -1, NULL, &n);
    ERROR(EINVAL, 2, NULL, &n, NULL);
    ERROR(ESRCH, 0, -1, NULL, NULL);
    ERROR(EFAULT, 0, pid, NULL, NULL);
    CHECK(!syscall(373, 0, pid, &info, NULL));
    CHECK(!syscall(373, 0, pid, &again, NULL) && info.id == again.id);
    CHECK(!strcmp(info.name, "Per-task ledger") && info.count == 61);
    n = 0;
    CHECK(!syscall(373, 2, NULL, &n, NULL) && n == 0);
    n = 1;
    CHECK(!syscall(373, 2, keys, &n, NULL) && n == 1 && !keys[1].name[0]);
    CHECK(!strcmp(keys[0].name, "cpu_time") && !strcmp(keys[0].unit, "ns"));
    n = INT32_MAX;
    ERROR(EFAULT, 2, NULL, &n, NULL);
    CHECK(n == INT32_MAX && !syscall(373, 2, keys, &n, NULL) && n == 61 && !keys[61].name[0]);
    CHECK(!strcmp(keys[10].name, "phys_footprint") && !strcmp(keys[10].unit, "bytes"));
    CHECK(!strcmp(keys[38].name, "frozen_to_swap") && !strcmp(keys[38].group, "physmem"));
    CHECK(!strcmp(keys[45].name, "SFI_CLASS_OPTED_OUT") && !strcmp(keys[45].unit, "MATUs"));
    CHECK(!strcmp(keys[60].name, "swapins"));
    n = 62;
    ERROR(EFAULT, 1, pid, NULL, &n);
    CHECK(n == 62 && !syscall(373, 1, pid, e, &n) && n == 61 && !e[61].limit);
    CHECK(e[3].balance == e[5].balance + e[13].balance && e[10].balance > 0);
    CHECK(e[10].limit > e[10].balance && !e[38].balance);
    // sched_prim.c bills mach absolute ticks despite the "ns" label.
    uint64_t before[12], after[12]; // PROC_INFO_CALL_PIDRUSAGE, RUSAGE_INFO_V0
    CHECK(!syscall(336, 9, pid, 0, 0, before, 0));
    CHECK(!syscall(373, 1, pid, e, &n));
    CHECK(!syscall(336, 9, pid, 0, 0, after, 0));
    CHECK(e[0].balance + 24 >= before[2] + before[3] && e[0].balance <= after[2] + after[3] + 2);
    for (int i = 0; i < n; ++i) {
        CHECK(e[i].balance == e[i].credit - e[i].debit);
        CHECK(e[i].since > 0 && !e[i].period && (i == 10 || e[i].limit == INT64_MAX));
    }
    // proc_info(PROC_INFO_CALL_DIRTYCONTROL), track and toggle self.
    CHECK(!syscall(336, 8, pid, 1, 1, NULL, 0));
    CHECK(!syscall(336, 8, pid, 2, 1, NULL, 0));
    usleep(10000);
    CHECK(!syscall(373, 1, pid, e, &n) && e[59].balance > 0);
    int64_t open = e[59].balance;
    CHECK(!syscall(336, 8, pid, 2, 0, NULL, 0));
    CHECK(!syscall(373, 1, pid, e, &n) && e[59].balance >= open);
    int64_t closed = e[59].balance;
    CHECK(!syscall(373, 1, pid, e, &n) && e[59].balance == closed);
    printf("task ledger verified: %d entries, footprint %lld, dirty %lld ns\n", n, e[10].balance, closed);
    return 0;
}
