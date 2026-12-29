// XNU 10002.81.5 sys_ulock.c UL_COMPARE_AND_WAIT. Pass a token in both
// directions while unrelated file kqueues and Mach receives are asleep.
// Wall time includes guest scheduling and wakeup, not just the syscall.
#include <mach/mach.h>
#include <dlfcn.h>
#include <pthread.h>
#include <stdatomic.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <time.h>
#include <unistd.h>

extern int __ulock_wait(uint32_t, void *, uint64_t, uint32_t);
extern int __ulock_wake(uint32_t, void *, uint64_t);
static atomic_uint turn, entered;
static unsigned count;
static mach_port_t inbox;
static int kq;

// libpthread-519 workqueue_private.h. Keep a single outstanding request
// and check that it always ran off the main thread. Completion wakes only
// the token waiter; the Mach receives and kevent sleepers are unrelated.
static atomic_uint done, finished, errors;
static void work_item(unsigned long priority) {
    if (pthread_main_np() || priority != 0x800008ff) ++errors;
    ++done;
    if (__ulock_wake(1,&done,0) == -1 && errno != ENOENT) ++errors;
    ++finished;
}
static int requests(void) {
    int (*setup)(void (*)(unsigned long), int, int) = dlsym(RTLD_DEFAULT,"_pthread_workqueue_init");
    int (*request)(int,unsigned long) = dlsym(RTLD_DEFAULT,"_pthread_workqueue_addthreads");
    if (!setup || !request || setup(work_item,0,0)) return 15;
    for (unsigned i=0; i<count; ++i) {
        if (request(1,0x800008ff)) return 16;
        while (atomic_load(&done) == i) {
            if (__ulock_wait(1,&done,i,2000000) == -1 && errno != EINTR) return 17;
        }
        if (atomic_load(&done) != i+1) return 18;
    }
    return 0;
}

// XNU 10002.81.5 event_private.h kevent_qos_s, kern_event.c
// filt_wlattach/touch/drop. A preposted wake makes the subsequent wait
// return its receipt without blocking. No change concerns the idle queues.
struct wl_event {
    uint64_t ident;
    int16_t filter;
    uint16_t flags;
    int32_t qos;
    uint64_t udata;
    uint32_t fflags, xflags;
    int64_t data;
    uint64_t ext[4];
};
extern int kevent_id(uint64_t, const struct wl_event*, int, struct wl_event*, int,
                     void*, size_t*, unsigned);
static int workloops(void) {
    const unsigned disabled = EV_ADD | EV_DISABLE;
    for (unsigned i = 0; i < count; ++i) {
        struct wl_event e = {.ident=0x33, .filter=-17, .flags=disabled, .qos=0x20ff, .fflags=8};
        if (kevent_id(0x77,&e,1,NULL,0,NULL,NULL,0x400) != 0) return 11;
        e.fflags = 4;
        e.flags |= EV_RECEIPT;
        struct wl_event out = {0};
        if (kevent_id(0x77,&e,1,&out,1,NULL,NULL,0x402) != 1 ||
            !(out.flags & EV_ERROR) || out.ident != e.ident || out.filter != e.filter || out.data) return 12;
        e.fflags = 8;
        e.flags = EV_DELETE;
        if (kevent_id(0x77,&e,1,NULL,0,NULL,NULL,0x400) != 0) return 13;
    }
    if (kevent_id(0x77,NULL,0,NULL,0,NULL,NULL,0x20400) != -1 || errno != ENOENT) return 14;
    return 0;
}

static void *idle(void *arg) {
    atomic_fetch_add(&entered, 1);
    if ((uintptr_t)arg & 1) {
        struct kevent note;
        const int n = kevent(kq, NULL, 0, &note, 1, NULL);
        if (n != 1 || note.filter != EVFILT_USER || note.ident != 17) return (void *)1;
    } else {
        struct { mach_msg_header_t h; uint8_t trailer[128]; } msg;
        if (mach_msg(&msg.h, MACH_RCV_MSG, 0, sizeof msg, inbox, 0, 0) || msg.h.msgh_id != 42)
            return (void *)2;
    }
    return NULL;
}

static void *exchange_token(atomic_uint *word, unsigned me) {
    for (unsigned i = 0; i < count; ++i) {
        const unsigned expected = 2*i + me;
        for (;;) {
            const unsigned observed = atomic_load(word);
            if (observed == expected) break;
            if (observed + 1 != expected) return (void *)3;
            if (__ulock_wait(1, word, observed, 2000000) == -1 && errno != EINTR) return (void *)4;
        }
        atomic_store(word, expected + 1);
        if (__ulock_wake(1, word, 0) == -1 && errno != ENOENT) return (void *)5;
    }
    return NULL;
}

static void *pass(void *arg) {
    return exchange_token(&turn, (unsigned)(uintptr_t)arg);
}

// Independent 32-bit keys while a separate pair of threads exercises
// the IPC name table. Use the same amount of guest work on both versions.
static _Alignas(64) atomic_uint words[16][16];
static atomic_uint start;
static void *pair_worker(void *arg) {
    unsigned index = (unsigned)(uintptr_t)arg;
    ++entered;
    while (!atomic_load(&start)) usleep(100);
    if (index >= 32) {
        for (unsigned i=0; i<count; ++i) {
            mach_port_urefs_t refs;
            if (mach_port_get_refs(mach_task_self(), inbox, MACH_PORT_RIGHT_SEND, &refs) || refs != 1)
                return (void *)6;
        }
        return NULL;
    }
    return exchange_token(&words[index/2][0], index%2);
}

static int pairs(unsigned n, unsigned ipc) {
    pthread_t threads[34];
    if (!n || n>16) return 21;
    for (unsigned i=0; i<2*n+ipc; ++i)
        if (pthread_create(threads+i, NULL, pair_worker, (void *)(uintptr_t)(i<2*n ? i : 32+i-2*n))) return 22;
    while (atomic_load(&entered) != 2*n+ipc) usleep(100);
    uint64_t t = clock_gettime_nsec_np(CLOCK_MONOTONIC);
    atomic_store(&start,1);
    for (unsigned i=0; i<2*n+ipc; ++i) {
        void *result = NULL;
        if (pthread_join(threads[i], &result) || result) return 23;
    }
    t = clock_gettime_nsec_np(CLOCK_MONOTONIC)-t;
    for (unsigned i=0; i<n; ++i)
        if (atomic_load(&words[i][0]) != 2*count) return 24;
    if (close(kq) || mach_port_destroy(mach_task_self(),inbox)) return 25;
    printf("pairs=%u handoffs=%u ipc=%u elapsed_us=%llu\n",n,2*n*count,ipc*count,(unsigned long long)(t/1000));
    return 0;
}

// One acknowledgement per wake, on a different word. Keep several threads
// queued on the first word while other threads translate Mach port names.
static atomic_uint stop, acknowledged, multi;
static void *contender(void *arg) {
    ++entered;
    while (!atomic_load(&stop)) {
        int remaining = __ulock_wait(1, &stop, 0, 5000000);
        if (atomic_load(&stop)) break;
        if (remaining < 0) {
            if (errno == EINTR) continue;
            return (void *)7;
        }
        if (remaining > 0) ++multi;
        ++acknowledged;
        if (__ulock_wake(1, &acknowledged, 0) < 0 && errno != ENOENT) return (void *)8;
    }
    return NULL;
}

static int contenders(unsigned n, unsigned ipc) {
    pthread_t threads[40];
    if (n < 2 || n > 32 || ipc > 8) return 31;
    for (unsigned i=0; i<n+ipc; ++i)
        if (pthread_create(threads+i, NULL, i<n ? contender : pair_worker, (void *)(uintptr_t)(32+i))) return 32;
    while (atomic_load(&entered) != n+ipc) usleep(100);
    usleep(30000);
    uint64_t t = clock_gettime_nsec_np(CLOCK_MONOTONIC);
    atomic_store(&start, 1);
    for (unsigned i=0; i<count; ++i) {
        while (__ulock_wake(1, &stop, 0) < 0) {
            if (errno != ENOENT) return 33;
            usleep(100);
        }
        while (atomic_load(&acknowledged) == i)
            if (__ulock_wait(1, &acknowledged, i, 5000000) < 0 && errno != EINTR) return 34;
        if (atomic_load(&acknowledged) != i+1) return 35;
    }
    t = clock_gettime_nsec_np(CLOCK_MONOTONIC)-t;
    atomic_store(&stop, 1);
    if (__ulock_wake(0x101, &stop, 0) < 0 && errno != ENOENT) return 36;
    for (unsigned i=0; i<n+ipc; ++i) {
        void *result = NULL;
        if (pthread_join(threads[i], &result) || result) return 37;
    }
    if (!multi || acknowledged != count || close(kq) || mach_port_destroy(mach_task_self(), inbox)) return 38;
    printf("contenders=%u grants=%u ipc=%u multi=%u elapsed_us=%llu\n", n, count, ipc*count,
           atomic_load(&multi), (unsigned long long)(t/1000));
    return 0;
}

int main(int argc, char **argv) {
    pthread_t sleepers[64], worker;
    const unsigned n = argc > 1 ? (unsigned)atoi(argv[1]) : 16;
    count = argc > 2 ? (unsigned)atoi(argv[2]) : 2000;
    const int loops = argc == 4 && !strcmp(argv[3],"workloop");
    const int jobs = argc == 4 && !strcmp(argv[3],"jobs");
    if (n > 64 || !count || count > 1000000) return 1;
    if ((kq = kqueue()) < 0 || mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &inbox) ||
        mach_port_insert_right(mach_task_self(), inbox, inbox, MACH_MSG_TYPE_MAKE_SEND)) return 2;
    if (argc==4 && !strcmp(argv[3],"pairs")) return pairs(n,0);
    if (argc==4 && !strcmp(argv[3],"mixed")) return pairs(n,2);
    if (argc==4 && !strcmp(argv[3],"contenders")) return contenders(n,0);
    if (argc==4 && !strcmp(argv[3],"contenders-ipc")) return contenders(n,6);
    struct kevent event;
    EV_SET(&event, 17, EVFILT_USER, EV_ADD, 0, 0, NULL);
    if (kevent(kq, &event, 1, NULL, 0, NULL)) return 3;
    for (unsigned i = 0; i < n; ++i)
        if (pthread_create(&sleepers[i], NULL, idle, (void *)(uintptr_t)i)) return 4;
    while (atomic_load(&entered) != n) usleep(1000);
    usleep(30000);
    if (!loops && !jobs && pthread_create(&worker, NULL, pass, (void *)1)) return 5;
    struct timespec a, b;
    void *result;
    clock_gettime(CLOCK_MONOTONIC, &a);
    if (loops || jobs) {
        const int error = loops ? workloops() : requests();
        if (error) return error;
    } else if (pass(NULL) || pthread_join(worker, &result) || result || atomic_load(&turn) != 2*count) return 6;
    clock_gettime(CLOCK_MONOTONIC, &b);
    EV_SET(&event, 17, EVFILT_USER, 0, NOTE_TRIGGER, 0, NULL);
    if (kevent(kq, &event, 1, NULL, 0, NULL)) return 7;
    for (unsigned i = 0; i < n; i += 2) {
        mach_msg_header_t msg = {.msgh_bits=MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,0),
                                 .msgh_size=sizeof msg, .msgh_remote_port=inbox, .msgh_id=42};
        if (mach_msg(&msg, MACH_SEND_MSG, sizeof msg, 0, 0, 0, 0)) return 8;
    }
    for (unsigned i = 0; i < n; ++i)
        if (pthread_join(sleepers[i], &result) || result) return 9;
    if (close(kq) || mach_port_destroy(mach_task_self(), inbox)) return 10;
    if (jobs) for (unsigned i=0; i<1000 && finished<count; ++i) usleep(1000);
    if (jobs && (errors || done != count || finished != count)) {
        printf("callback errors=%u done=%u\n",atomic_load(&errors),atomic_load(&done));
        return 19;
    }
    printf("%s=%u sleepers=%u elapsed_us=%lld\n", jobs ? "jobs" : loops ? "workloops" : "handoffs", (loops || jobs) ? count : 2*count, n,
           (long long)(b.tv_sec-a.tv_sec)*1000000 + (b.tv_nsec-a.tv_nsec)/1000);
    return 0;
}
