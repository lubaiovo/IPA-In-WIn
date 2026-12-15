// xnu-10002.81.5 bsd/kern/kern_event.c: dynamic workloop references held
// through FILTER_REGISTER_WAIT continuations and released by wait_return.
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/event.h>
#include <unistd.h>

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
extern int kevent_id(uint64_t, const struct event*, int, struct event*, int,
                     void*, size_t*, unsigned);

enum { LOOP_ID = 0x5a00, SYNC_IDENT = 0x5a01, ITERATIONS = 256 };
static _Atomic int start_race;
static _Atomic int waiter_returned;
static _Atomic int saw_missing_while_waiter_live;
static _Atomic int unexpected_error;
static int waiter_error;
// The waiter requests EV_RECEIPT. XNU copies this receipt out from
// kevent_register_wait_return before releasing its retained workloop reference
// or returning to userspace. A zero flags word therefore means the waiter is
// still inside the syscall, independent of a userspace completion marker.
static struct event waiter_receipt;

static int submit(unsigned flags, unsigned calls, struct event* ev) {
    const int n = kevent_id(LOOP_ID, ev, ev ? 1 : 0, NULL, 0,
                            NULL, NULL, calls | flags | 0x400);
    if (n < 0) return errno;
    return 0;
}

static void* waiter_main(void* unused) {
    struct event wait = {.ident=SYNC_IDENT, .filter=-17,
        .flags=EV_ADD | EV_DISABLE | EV_RECEIPT, .qos=0x20ff, .fflags=4};
    waiter_receipt = (struct event){0};
    const int n = kevent_id(LOOP_ID, &wait, 1, &waiter_receipt, 1, NULL, NULL, 0x402);
    waiter_error = n < 0 ? errno : (n != 1 || !(waiter_receipt.flags & EV_ERROR) ||
                                   waiter_receipt.data != 0 ? EINVAL : 0);
    atomic_store_explicit(&waiter_returned, 1, memory_order_release);
    return NULL;
}

static void* deleter_main(void* unused) {
    while (!atomic_load_explicit(&start_race, memory_order_acquire)) sched_yield();
    struct event wake = {.ident=SYNC_IDENT, .filter=-17,
        .flags=EV_DELETE, .qos=0x20ff, .fflags=8};
    const int rc = submit(0, 0, &wake);
    if (rc) atomic_store(&unexpected_error, rc);
    return NULL;
}

static void* lookup_main(void* unused) {
    while (!atomic_load_explicit(&start_race, memory_order_acquire)) sched_yield();
    while (!atomic_load_explicit(&waiter_returned, memory_order_acquire)) {
        const int rc = submit(0x20000, 0, NULL); // MUST_EXIST
        if (rc == ENOENT) {
            // The receipt is copied by the kernel before the continuation
            // drops its workloop reference. Only count an ENOENT while that
            // kernel-side completion marker is still untouched.
            if (__atomic_load_n(&waiter_receipt.flags, __ATOMIC_ACQUIRE) == 0)
                atomic_store_explicit(&saw_missing_while_waiter_live, 1, memory_order_release);
            return NULL;
        }
        if (rc) {
            atomic_store(&unexpected_error, rc);
            return NULL;
        }
        sched_yield();
    }
    return NULL;
}

int main(void) {
    int hits = 0;
    for (uint64_t pass = 0; pass < ITERATIONS; ++pass) {
        // Keep the dynamic name constant so MUST_EXIST detects a removed
        // generation. The sync note is the only note and publishes the loop.
        pthread_t waiter, deleter, lookup;
        atomic_store(&waiter_returned, 0);
        atomic_store(&start_race, 0);
        atomic_store(&saw_missing_while_waiter_live, 0);
        atomic_store(&unexpected_error, 0);
        waiter_error = 0;
        if (pthread_create(&waiter, NULL, waiter_main, NULL)) return 11;

        int rc;
        do {
            rc = submit(0x20000, 0, NULL);
            if (rc == ENOENT) sched_yield();
            else if (rc) return 12;
        } while (rc == ENOENT);

        if (pthread_create(&deleter, NULL, deleter_main, NULL) ||
            pthread_create(&lookup, NULL, lookup_main, NULL)) return 13;
        atomic_store_explicit(&start_race, 1, memory_order_release);
        if (pthread_join(deleter, NULL) || pthread_join(lookup, NULL) ||
            pthread_join(waiter, NULL)) return 14;
        if (atomic_load(&unexpected_error)) {
            fprintf(stderr, "unexpected kevent errno=%d iteration=%llu\n",
                    atomic_load(&unexpected_error), (unsigned long long)pass);
            return 15;
        }
        if (waiter_error) {
            fprintf(stderr, "sync waiter errno=%d iteration=%llu\n",
                    waiter_error, (unsigned long long)pass);
            return 16;
        }
        // After the wait returns there are no notes or other owners left.
        if (submit(0x20000, 0, NULL) != ENOENT) return 17;
        if (atomic_load_explicit(&saw_missing_while_waiter_live, memory_order_acquire)) ++hits;
    }
    printf("workloop sync wait lifetime iterations=%d missing-before-receipt=%d\n",
           ITERATIONS, hits);
    // A positive result demonstrates an ENOENT while the prior wait syscall
    // still owns its continuation. Zero is inconclusive because the race may
    // consistently schedule the waiter to return first.
    return hits ? 18 : 0;
}
