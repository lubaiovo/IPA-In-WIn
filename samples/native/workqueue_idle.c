// Workers that nobody needs end after five seconds, down to one: xnu-10002.81.5 bsd/pthread/pthread_workqueue.c
// workq_death_policy_evaluate. The destructors of their thread values run then, and new work gets new workers.
#include <dispatch/dispatch.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>
enum { Workers = 6 };
static _Atomic int started, finished, ended;
static pthread_key_t key;
static void gone(void *value) { if (!pthread_main_np()) ++ended; }
static double now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9; }
static int threads(void) {
    thread_act_array_t list;
    mach_msg_type_number_t count = 0;
    if (task_threads(mach_task_self(), &list, &count)) return -1;
    for (unsigned i = 0; i < count; ++i) mach_port_deallocate(mach_task_self(), list[i]);
    vm_deallocate(mach_task_self(), (vm_address_t)list, count * sizeof *list);
    return (int)count;
}
// Each block keeps its worker until all have one.
static int work(void) {
    started = finished = 0;
    dispatch_queue_t queue = dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
    for (int i = 0; i < Workers; ++i) dispatch_async(queue, ^{
        pthread_setspecific(key, &key);
        ++started;
        for (int k = 0; k < 2000 && started < Workers; ++k) usleep(5000);
        ++finished;
    });
    for (int i = 0; i < 2000 && finished < Workers; ++i) usleep(5000);
    return started == Workers && finished == Workers;
}
int main(void) {
    pthread_key_create(&key, gone);
    if (!work()) { printf("started=%d finished=%d\n", started, finished); return 1; }
    const double parked = now();
    const int before = threads();
    usleep(4000000);
    const int early = ended;
    for (int i = 0; i < 200 && ended < Workers - 1; ++i) usleep(50000);
    const double took = now() - parked;
    usleep(300000); // the last one stays
    const int after = threads(), last = ended;
    printf("early=%d ended=%d after %.1f s, threads %d to %d\n", early, last, took, before, after);
    if (early || last != Workers - 1 || took > 9 || before - after < Workers - 1) return 2;
    // Workers come back, and a thread that ended left nothing broken behind.
    for (int i = 0; i < 3; ++i) if (!work()) { printf("again started=%d finished=%d\n", started, finished); return 3; }
    puts("idle workers ended and new ones ran");
    return 0;
}
