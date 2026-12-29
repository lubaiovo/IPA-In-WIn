// The constrained pool: xnu-10002.81.5 bsd/pthread/workqueue_internal.h:62
// wq_max_constrained_threads = max(64, N_CPU * 5). Blocks that wait on a global
// queue each keep a worker: 64 of them run, the 65th only when one has ended.
#include <dispatch/dispatch.h>
#include <pthread/qos.h>
#include <stdatomic.h>
#include <stdio.h>
#include <unistd.h>
static _Atomic int started, last;
static int settled(int expected) {
    for (int i = 0; i < 200 && started < expected; ++i) usleep(50000);
    usleep(300000); // one too many would show now
    return started;
}
int main(void) {
    dispatch_semaphore_t gate = dispatch_semaphore_create(0);
    dispatch_queue_t queue = dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
    for (int i = 0; i < 64; ++i) dispatch_async(queue, ^{ ++started; dispatch_semaphore_wait(gate, DISPATCH_TIME_FOREVER); });
    const int full = settled(64);
    // The limit holds for every QoS.
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{ last = 1; });
    usleep(500000);
    const int held = !last;
    // An overcommit request is outside the pool.
    dispatch_semaphore_t serial = dispatch_semaphore_create(0);
    dispatch_async(dispatch_queue_create("overcommit", DISPATCH_QUEUE_SERIAL), ^{ dispatch_semaphore_signal(serial); });
    const int overcommit = !dispatch_semaphore_wait(serial, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC));
    dispatch_semaphore_signal(gate);
    for (int i = 0; i < 100 && !last; ++i) usleep(50000);
    printf("constrained started=%d held=%d overcommit=%d released=%d\n", full, held, overcommit, last);
    for (int i = 0; i < 64; ++i) dispatch_semaphore_signal(gate);
    return !(full == 64 && held && overcommit && last);
}
