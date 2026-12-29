// 21D61 libdispatch once.c and shims/lock.h. Only libdispatch writes
// the predicates. The shared CPU generation must advance even when a
// guest never executes a system call, or when another thread is asleep.
#include <dispatch/dispatch.h>
#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

enum { N = 256, Workers = 6 };
static dispatch_once_t once[N], marker;
static atomic_int ready, start, errors, initialized;
static int data[N];
static uint64_t generation(void) {
    // xnu-10002.81.5 arm/cpu_capabilities.h, _COMM_PAGE_CPU_QUIESCENT_COUNTER.
    return *(volatile const uint64_t*)UINT64_C(0xfffffc180);
}

static int check_interval(void) {
    const char* name = "kern.cpu_checkin_interval";
    int mib[CTL_MAXNAME];
    size_t count = CTL_MAXNAME;
    if (sysctlnametomib(name, mib, &count) || count != 2 || mib[0] != CTL_KERN) return 10;
    int query[] = {0, 4, mib[0], mib[1]};
    unsigned char fmt[16] = {0};
    size_t len = sizeof fmt;
    if (sysctl(query, 4, fmt, &len, NULL, 0) || len != 6 || memcmp(fmt+4, "I", 2)) return 11;
    uint32_t kind;
    memcpy(&kind, fmt, 4);
    if (kind != 0xc0e00002u) return 12; // 21D61
    int value = -1;
    len = 0;
    if (sysctlbyname(name, NULL, &len, NULL, 0) || len != sizeof value) return 13;
    if (sysctl(mib, 2, &value, &len, NULL, 0) || value != 5000 || len != sizeof value) return 14;
    len = 3;
    if (sysctlbyname(name, &value, &len, NULL, 0) != -1 || errno != ENOMEM || len != 0) return 15;
    int request = 7000;
    if (sysctlbyname(name, NULL, NULL, &request, sizeof request) != -1 || errno != EPERM) return 16;
    value = 0;
    len = sizeof value;
    if (sysctlbyname(name, &value, &len, NULL, 0) || value != 5000) return 17;
    printf("checkin interval=%d kind=%x short=ENOMEM write=EPERM\n", value, kind);
    return 0;
}

static int wake_test(void) {
    for (int i = 0; i < 8; ++i) {
        usleep(30000);
        uint64_t before = generation(), t0 = mach_absolute_time();
        while (generation() - before < 3)
            if (mach_absolute_time() - t0 > 24000000) return 18;
    }
    puts("checkin wake cycles=8");
    return 0;
}
static void init(void* ptr) {
    int* p = ptr;
    *p = (int)(p - data) * 77 + 9;
    atomic_fetch_add(&initialized, 1);
}
static void mark(void* unused) { atomic_fetch_add(&initialized, 1); }
static void* worker(void* unused) {
    atomic_fetch_add(&ready, 1);
    while (!atomic_load(&start)) {}
    for (unsigned j = 0; j < 4; ++j)
        for (int i = 0; i < N; ++i) {
            dispatch_once_f(&once[i], &data[i], init);
            if (data[i] != i * 77 + 9) atomic_fetch_add(&errors, 1);
        }
    return NULL;
}
static int run(void) {
    int checksum = 0;
    for (int n = 0; n < 4000; ++n)
        for (int i = 0; i < N; ++i) {
            dispatch_once_f(&once[i], &data[i], init);
            checksum += data[i] == i * 77 + 9;
        }
    return checksum;
}
int main(int argc, char** argv) {
    const int baseline = argc == 2 && !strcmp(argv[1], "baseline");
    if (argc == 2 && !strcmp(argv[1], "wake")) return wake_test();
    if (!baseline) {
        int rc = check_interval();
        if (rc) return rc;
    }
    pthread_t threads[Workers];
    for (int i=0; i<Workers; ++i) if (pthread_create(&threads[i], NULL, worker, NULL)) return 1;
    while (atomic_load(&ready) != Workers) usleep(1000);
    atomic_store(&start, 1);
    for (int i=0; i<Workers; ++i) if (pthread_join(threads[i], NULL)) return 2;
    if (atomic_load(&errors) || atomic_load(&initialized) != N) return 3;
    dispatch_once_f(&marker, NULL, mark);
    const uintptr_t original = *(volatile uintptr_t*)&marker;
    const uint64_t before = generation();
    const uint64_t limit = mach_absolute_time() + (baseline ? 2400000 : 48000000);
    uint64_t current = before;
    do {
        uint64_t next = generation();
        if (next < current) return 4;
        current = next;
    } while (current - before < 5 && mach_absolute_time() < limit);
    dispatch_once_f(&marker, NULL, mark);
    const uintptr_t after = *(volatile uintptr_t*)&marker;
    if (run()!=4000*N) return 5;
    const uint64_t t0 = mach_absolute_time();
    int result = run();
    const uint64_t elapsed = mach_absolute_time() - t0;
    printf("once generation=%llu..%llu marker=%lx..%lx initialized=%d calls=%d ticks=%llu\n",
           (unsigned long long)before, (unsigned long long)current, (unsigned long)original,
           (unsigned long)after, atomic_load(&initialized), result, (unsigned long long)elapsed);
    if (result != 4000*N || atomic_load(&initialized)!=N+1) return 6;
    if (!baseline && (current - before < 5 || after != UINTPTR_MAX)) return 7;
    return 0;
}
