// The main thread waits for threads of low priority, in each way that hands them its own for so long: a mutex, a
// serial queue and a request with a reply. Threads that never answer end with their request too.
#include <dispatch/dispatch.h>
#include <mach/mach.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

enum { kRounds = 200, kNoise = 4 };
typedef struct { mach_msg_header_t header; uint32_t value; mach_msg_trailer_t trailer; } Message;

static atomic_bool done;
static atomic_uint held, turn;
static pthread_mutex_t mutexes[3];

static uint64_t work(double us) {
    const uint64_t until = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + (uint64_t)(us * 1e3);
    uint64_t x = 1;
    while (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < until) x = x * 6364136223846793005u + 1;
    return x;
}

static void *noise(void *unused) {
    pthread_set_qos_class_self_np(QOS_CLASS_BACKGROUND, 0);
    while (!atomic_load(&done)) work(100);
    return unused;
}

// Takes each mutex in turn, tells main, and lets go after a while.
static void *holder(void *unused) {
    pthread_set_qos_class_self_np(QOS_CLASS_BACKGROUND, 0);
    for (unsigned i = 1; i <= 3 * kRounds; ++i) {
        while (atomic_load(&turn) != i) sched_yield();
        pthread_mutex_lock(&mutexes[i % 3]);
        atomic_store(&held, i);
        work(300);
        pthread_mutex_unlock(&mutexes[i % 3]);
    }
    return unused;
}

// Two more that want them, so that main is not always the next.
static void *rival(void *unused) {
    for (unsigned i = 0; !atomic_load(&done); ++i) {
        pthread_mutex_lock(&mutexes[i % 3]);
        work(20);
        pthread_mutex_unlock(&mutexes[i % 3]);
        usleep(50);
    }
    return unused;
}

static void *server(void *argument) {
    const mach_port_t port = (mach_port_t)(uintptr_t)argument;
    pthread_set_qos_class_self_np(QOS_CLASS_BACKGROUND, 0);
    for (;;) {
        Message m = {0};
        if (mach_msg(&m.header, MACH_RCV_MSG, 0, sizeof m, port, 0, 0)) exit(printf("server receive failed\n"));
        if (m.header.msgh_id == 0) return NULL;
        work(200);
        if (m.header.msgh_id % 5 == 0) {  // no answer: main gets the notification for its send-once right
            mach_msg_destroy(&m.header);
            continue;
        }
        Message r = {.header = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0), .msgh_size = 28,
                                .msgh_remote_port = m.header.msgh_remote_port, .msgh_id = m.header.msgh_id + 100}, .value = m.value * 3};
        if (mach_msg(&r.header, MACH_SEND_MSG, 28, 0, 0, 0, 0)) exit(printf("server send failed\n"));
    }
}

int main(void) {
    pthread_mutexattr_t attribute;
    for (int i = 0; i < 3; ++i) {
        pthread_mutexattr_init(&attribute);
        if (i == 1) pthread_mutexattr_settype(&attribute, PTHREAD_MUTEX_RECURSIVE);
        if (i == 2) pthread_mutexattr_setpolicy_np(&attribute, PTHREAD_MUTEX_POLICY_FAIRSHARE_NP);
        pthread_mutex_init(&mutexes[i], &attribute);
    }
    pthread_t noises[kNoise], hold, rivals[2], serve;
    for (int i = 0; i < kNoise; ++i) pthread_create(&noises[i], NULL, noise, NULL);
    pthread_create(&hold, NULL, holder, NULL);
    for (int i = 0; i < 2; ++i) pthread_create(&rivals[i], NULL, rival, NULL);

    unsigned sum = 0;
    for (unsigned i = 1; i <= 3 * kRounds; ++i) {
        atomic_store(&turn, i);
        while (atomic_load(&held) != i) sched_yield();
        pthread_mutex_lock(&mutexes[i % 3]);
        ++sum;
        pthread_mutex_unlock(&mutexes[i % 3]);
    }
    pthread_join(hold, NULL);
    printf("mutex %u\n", sum);

    const dispatch_queue_t queue = dispatch_queue_create("serial",
        dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_BACKGROUND, 0));
    __block unsigned order = 0;
    for (unsigned i = 0; i < kRounds; ++i) {
        dispatch_async(queue, ^{ work(200); ++order; });
        dispatch_sync(queue, ^{ if (++order != 2 * i + 2) exit(printf("wrong order\n")); });
    }
    printf("queue %u\n", order);

    mach_port_t port, reply;
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port) ||
        mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND) ||
        mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &reply)) return printf("ports failed\n");
    pthread_create(&serve, NULL, server, (void *)(uintptr_t)port);
    unsigned answers = 0, none = 0;
    for (unsigned i = 1; i <= kRounds; ++i) {
        Message m = {.header = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE), .msgh_size = 28,
                                .msgh_remote_port = port, .msgh_local_port = reply, .msgh_id = (mach_msg_id_t)i}, .value = i};
        const kern_return_t error = mach_msg(&m.header, MACH_SEND_MSG | MACH_RCV_MSG, 28, sizeof m, reply, 0, 0);
        if (error) return printf("request failed: %x\n", error);
        if (m.header.msgh_id == MACH_NOTIFY_SEND_ONCE) ++none;
        else if (m.header.msgh_id == (mach_msg_id_t)i + 100 && m.value == i * 3) ++answers;
        else return printf("wrong answer\n");
    }
    // The receiver of this one goes away while it waits in the queue: a dead port gives the send-once right back.
    mach_port_t gone;
    mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &gone);
    mach_port_insert_right(mach_task_self(), gone, gone, MACH_MSG_TYPE_MAKE_SEND);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_MSEC), dispatch_get_global_queue(QOS_CLASS_BACKGROUND, 0),
                   ^{ mach_port_mod_refs(mach_task_self(), gone, MACH_PORT_RIGHT_RECEIVE, -1); });
    Message m = {.header = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE), .msgh_size = 28,
                            .msgh_remote_port = gone, .msgh_local_port = reply, .msgh_id = 1}};
    if (mach_msg(&m.header, MACH_SEND_MSG | MACH_RCV_MSG, 28, sizeof m, reply, 0, 0) || m.header.msgh_id != MACH_NOTIFY_SEND_ONCE)
        return printf("no notification\n");
    // And one that is not answered in time.
    m = (Message){.header = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0), .msgh_size = 28, .msgh_remote_port = port}};
    if (mach_msg(&m.header, MACH_SEND_MSG, 28, 0, 0, 0, 0)) return printf("last request failed\n");
    pthread_join(serve, NULL);
    m = (Message){.header = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE), .msgh_size = 28,
                             .msgh_remote_port = port, .msgh_local_port = reply, .msgh_id = 2}};
    const kern_return_t late = mach_msg(&m.header, MACH_SEND_MSG | MACH_RCV_MSG | MACH_RCV_TIMEOUT, 28, sizeof m, reply, 30, 0);
    if (late != MACH_RCV_TIMED_OUT) return printf("expected a timeout: %x\n", late);
    printf("requests %u, without an answer %u\n", answers, none);

    atomic_store(&done, true);
    for (int i = 0; i < kNoise; ++i) pthread_join(noises[i], NULL);
    for (int i = 0; i < 2; ++i) pthread_join(rivals[i], NULL);
    puts("priority loans OK");
    return 0;
}
