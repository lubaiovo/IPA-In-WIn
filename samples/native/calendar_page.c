// gettimeofday from the commpage: xnu libsyscall/wrappers/__commpage_gettimeofday.c
// goes on for a second from what the last system call published
// (commpage.c commpage_set_timestamp), clock_gettime(CLOCK_MONOTONIC) subtracts
// _COMM_PAGE_BOOTTIME_USEC, which is kern.boottime.
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); return 1; } } while (0)

static int64_t usec(struct timeval t) { return t.tv_sec * 1000000ll + t.tv_usec; }

// The system call itself: x0 = NULL returns seconds and microseconds in x0, x1.
static int64_t kernel_usec(void) {
    register uint64_t x0 __asm__("x0") = 0, x1 __asm__("x1") = 0, x2 __asm__("x2") = 0, x16 __asm__("x16") = 116;
    __asm__ volatile("svc #0x80" : "+r"(x0), "+r"(x1), "+r"(x2) : "r"(x16) : "memory", "cc", "x17");
    return (int64_t)x0 * 1000000 + (int64_t)x1;
}

static _Atomic int64_t back;
static void *run(void *unused) {
    (void)unused;
    int64_t last = 0, last_monotonic = 0;
    const uint64_t end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + 2500000000ull; // over two refreshes
    while (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < end)
        for (int i = 0; i < 500; ++i) {
            struct timeval t;
            gettimeofday(&t, 0);
            struct timespec m;
            clock_gettime(CLOCK_MONOTONIC, &m);
            const int64_t now = usec(t), monotonic = m.tv_sec * 1000000000ll + m.tv_nsec;
            if (now < last || monotonic < last_monotonic) atomic_fetch_add(&back, 1);
            last = now;
            last_monotonic = monotonic;
        }
    return 0;
}

int main(void) {
    struct timeval t, boot;
    size_t size = sizeof boot;
    int name[2] = {CTL_KERN, KERN_BOOTTIME};
    CHECK(!gettimeofday(&t, 0) && !sysctl(name, 2, &boot, &size, 0, 0));
    const volatile uint64_t *page = (const volatile uint64_t *)0xFFFFFC000;
    CHECK(page[0xA0 / 8] == (uint64_t)usec(boot));
    CHECK(page[0x120 / 8] && page[0x120 / 8] <= mach_absolute_time() && page[0x140 / 8] == 24000000);
    CHECK(page[0x128 / 8] >= (uint64_t)t.tv_sec - 1 && page[0x138 / 8] == 768614336404ull);
    // The page and the kernel agree. The kernel is asked before and after.
    for (int i = 0; i < 2000; ++i) {
        const int64_t before = kernel_usec();
        CHECK(!gettimeofday(&t, 0));
        const int64_t after = kernel_usec();
        CHECK(before <= usec(t) + 1 && usec(t) <= after + 1);
    }
    struct timespec m;
    CHECK(!clock_gettime(CLOCK_MONOTONIC, &m) && !gettimeofday(&t, 0));
    const int64_t apart = usec(t) - usec(boot) - (m.tv_sec * 1000000ll + m.tv_nsec / 1000);
    CHECK(apart >= 0 && apart < 20000);
    pthread_t threads[3];
    for (int i = 0; i < 3; ++i) CHECK(!pthread_create(&threads[i], 0, run, 0));
    for (int i = 0; i < 3; ++i) pthread_join(threads[i], 0);
    CHECK(!back);
    // After more than a second without a system call the page is refreshed by the next one.
    const uint64_t old = page[0x120 / 8];
    usleep(1100000);
    CHECK(!gettimeofday(&t, 0) && page[0x120 / 8] > old);
    puts("PASS calendar page");
    return 0;
}
