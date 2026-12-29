// What memory calls cost: allocate, touch and free again, alone and beside threads that only compute, and the
// questions Apps ask about their own memory. Prints microseconds for one of each.
#include <mach/mach.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static atomic_bool done;
static void *spin(void *unused) {
    (void)unused;
    uint64_t x = 1;
    while (!atomic_load_explicit(&done, memory_order_relaxed))
        for (int i = 0; i < 1000; ++i) x = x * 6364136223846793005u + 1;
    return (void *)x;
}

static double now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e3; }

static void churn(const char *beside, size_t size) {
    enum { kRounds = 2000 };
    double map = 0, touch = 0, unmap = 0;
    for (int i = 0; i < kRounds; ++i) {
        vm_address_t at = 0;
        const double a = now();
        if (vm_allocate(mach_task_self(), &at, size, VM_FLAGS_ANYWHERE)) exit(printf("allocate failed\n"));
        const double b = now();
        for (size_t p = 0; p < size; p += 4096) {
            if (((volatile uint8_t *)at)[p]) exit(printf("not zero\n"));
            ((volatile uint8_t *)at)[p] = 1;
        }
        const double c = now();
        if (vm_deallocate(mach_task_self(), at, size)) exit(printf("deallocate failed\n"));
        const double d = now();
        map += b - a, touch += c - b, unmap += d - c;
    }
    printf("%s %4zu KB map: %.2f us\n", beside, size >> 10, map / kRounds);
    printf("%s %4zu KB touch: %.2f us\n", beside, size >> 10, touch / kRounds);
    printf("%s %4zu KB unmap: %.2f us\n", beside, size >> 10, unmap / kRounds);
}

int main(void) {
    enum { kThreads = 8, kHeap = 64 };
    const size_t sizes[] = {16 << 10, 48 << 10, 256 << 10, 1 << 20};
    for (int i = 0; i < 4; ++i) churn("alone", sizes[i]);
    pthread_t threads[kThreads];
    for (int i = 0; i < kThreads; ++i) pthread_create(&threads[i], NULL, spin, NULL);
    for (int i = 0; i < 4; ++i) churn("beside 8", sizes[i]);
    done = 1;
    for (int i = 0; i < kThreads; ++i) pthread_join(threads[i], NULL);

    // A heap in large parts, each used here and there.
    for (int i = 0; i < kHeap; ++i) {
        volatile uint8_t *part = malloc(8 << 20);
        for (size_t p = 0; p < 8 << 20; p += 1 << 20) part[p] = 1;
    }
    double at = now();
    for (int i = 0; i < 200; ++i) {
        task_vm_info_data_t info;
        mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
        if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count)) return printf("task_info failed\n"), 1;
    }
    printf("task_info TASK_VM_INFO: %.2f us\n", (now() - at) / 200);
    at = now();
    for (int i = 0; i < 200; ++i) {
        mach_task_basic_info_data_t info;
        mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
        if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&info, &count)) return printf("task_info failed\n"), 1;
    }
    printf("task_info MACH_TASK_BASIC_INFO: %.2f us\n", (now() - at) / 200);
    return 0;
}
