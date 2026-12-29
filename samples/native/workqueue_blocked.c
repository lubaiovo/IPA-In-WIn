// Constrained workqueue requests while earlier work items are blocked.
// xnu-10002.81.5 pthread_workqueue.c workq_constrained_allowance counts only
// threads that run, or blocked within WQ_STALLED_WINDOW_USECS, against the
// QoS parallelism; blocked threads leave room up to the pool limit (workqueue_limit.c).
#include <dispatch/dispatch.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/sysctl.h>

int main(void) {
    int ncpu = 0;
    size_t size = sizeof ncpu;
    if (sysctlbyname("hw.ncpu", &ncpu, &size, NULL, 0) || ncpu < 1) return 1;
    const int blocked = ncpu + 2;
    dispatch_queue_t queue = dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
    dispatch_semaphore_t gate = dispatch_semaphore_create(0), started = dispatch_semaphore_create(0);
    dispatch_semaphore_t finished = dispatch_semaphore_create(0), done = dispatch_semaphore_create(0);
    static atomic_int running;
    for (int i = 0; i < blocked; ++i) {
        dispatch_async(queue, ^{
            atomic_fetch_add(&running, 1);
            dispatch_semaphore_signal(started);
            dispatch_semaphore_wait(gate, DISPATCH_TIME_FOREVER);
            dispatch_semaphore_signal(finished);
        });
    }
    for (int i = 0; i < blocked; ++i)
        if (dispatch_semaphore_wait(started, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC))) {
            printf("only %d of %d blocked items started\n", atomic_load(&running), blocked);
            return 2;
        }
    // Every constrained thread so far is blocked; one more item still runs.
    dispatch_async(queue, ^{ dispatch_semaphore_signal(done); });
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC))) return 3;
    for (int i = 0; i < blocked; ++i) dispatch_semaphore_signal(gate);
    for (int i = 0; i < blocked; ++i)
        if (dispatch_semaphore_wait(finished, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC))) return 4;
    printf("constrained workqueue ran %d blocked items and one more past ncpu=%d\n", blocked, ncpu);
    return 0;
}
