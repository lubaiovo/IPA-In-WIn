// xnu-10002.81.5 bsd/kern/kern_event.c kqueue_threadreq_initiate and
// bsd/pthread/pthread_workqueue.c workq_kern_threadreq_initiate: once the
// process is exiting, a workloop's thread request is forgotten. A kevent_id
// that is already in the kernel must not change how the process ends.
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/event.h>

struct event {
    uint64_t ident;
    int16_t filter;
    uint16_t flags;
    int32_t qos;
    uint64_t udata;
    uint32_t fflags, xflags;
    int64_t data;
    uint64_t ext[4];
};
extern int kevent_id(uint64_t, const struct event*, int, struct event*, int, void*, size_t*, unsigned);
typedef int (*setup_fn)(void (*)(unsigned long), void (*)(void**, int*),
                        void (*)(uint64_t*, void**, int*), int, int);

enum { count = 200000 };
static atomic_int requesting;
static struct event requests[count];

static void unexpected_worker(unsigned long priority) { __builtin_trap(); }
static void unexpected_event(void **events, int *n) { __builtin_trap(); }
static void process_events(uint64_t *id, void **events, int *n) { *n = 0; }

static void spin(uint64_t us) {
    mach_timebase_info_data_t base;
    mach_timebase_info(&base);
    const uint64_t end = mach_absolute_time() + us * 1000 * base.denom / base.numer;
    while (mach_absolute_time() < end) {}
}

static void *leave(void *term) {
    while (!atomic_load(&requesting)) {}
    spin(500);
    if (term) kill(getpid(), SIGTERM);
    _exit(7);
}

int main(int argc, char **argv) {
    const int term = argc == 2 && !strcmp(argv[1], "term");
    setup_fn setup = (setup_fn)dlsym(RTLD_DEFAULT, "_pthread_workqueue_init_with_workloop");
    if (!setup || setup(unexpected_worker, unexpected_event, process_events, 0, 0)) return 1;
    for (int i = 0; i < count; ++i)
        requests[i] = (struct event){.ident=42, .filter=EVFILT_USER, .flags=EV_ADD | EV_ONESHOT, .qos=0x8ff};
    requests[count - 1].flags = 0;
    requests[count - 1].fflags = NOTE_TRIGGER;
    pthread_t t;
    if (pthread_create(&t, NULL, leave, (void *)(intptr_t)term)) return 2;
    // The main thread stays in the kernel for the whole list. Only the last
    // change, when the exit has begun, makes the first thread request of the
    // process: there is no worker, and no new one can be created.
    atomic_store(&requesting, 1);
    if (kevent_id(71, requests, count, NULL, 0, NULL, NULL, 0x400)) return 3;
    for (;;) pause();
}
