// The guest clock must include the CPU time of busy and terminated workers,
// but exclude intervals in which the whole task is asleep. Other threads of
// the task may run meanwhile (IPAShim registers its audio component on one at
// launch, about 230 ms of CPU), so the 500 ms sleep must cost well under 500 ms.
#include <mach/mach.h>
#include <pthread.h>
#include <stdio.h>
#include <time.h>

static clock_t worker_start, worker_end;
static uint64_t worker_ns;
static uint64_t self_ns(void) {
    // A just-started worker can have zero accounted CPU time.
    return clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID);
}
static int refused;
static void* burn_cpu(void* unused) {
    // Libc takes a count of 0 from the kernel for a failure: JavaScriptCore stops an App for it.
    struct timespec first;
    refused = clock_gettime(CLOCK_THREAD_CPUTIME_ID, &first);
    uint64_t start = self_ns();
    worker_start = clock();
    volatile unsigned value = 1;
    for (unsigned i = 0; i < 80000000; ++i) value = value * 33 + i;
    worker_end = clock();
    uint64_t end = self_ns();
    if (end != UINT64_MAX && end > start) worker_ns = end - start;
    return NULL;
}

int main(void) {
    semaphore_t timer;
    if (semaphore_create(mach_task_self(), &timer, SYNC_POLICY_FIFO, 0)) return 1;
    uint64_t main_start = self_ns();
    clock_t before = clock();
    if (semaphore_timedwait(timer, (mach_timespec_t){0, 500000000}) != KERN_OPERATION_TIMED_OUT) return 2;
    clock_t after = clock();
    pthread_t worker;
    if (pthread_create(&worker, NULL, burn_cpu, NULL) || pthread_join(worker, NULL)) return 3;
    clock_t joined = clock();
    if (refused) return 5;
    uint64_t main_end = self_ns();
    printf("thread_cpu_ns=%llu waiting_thread_ns=%llu\n", worker_ns, main_end - main_start);
    if (main_end == UINT64_MAX || main_end < main_start || !worker_ns || main_end - main_start >= worker_ns) return 4;
    printf("sleep_cpu_us=%lu worker_cpu_us=%lu task_after_join_us=%lu\n",
           after - before, worker_end - worker_start, joined);
    return !(before != (clock_t)-1 && after >= before && after - before < 400000 &&
             worker_start >= after && worker_end > worker_start && joined >= worker_end);
}
