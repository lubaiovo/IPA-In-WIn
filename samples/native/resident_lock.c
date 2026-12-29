// A guest view of samples/host/resident_lock.cpp, including Mach copyout.
// getrusage scans a mostly untouched map without holding IPC for the scan.
#include <mach/mach.h>
#include <mach/vm_purgable.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <time.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "resident lock line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
static uint64_t now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static atomic_int ready, done;
enum { rounds = 4000 };
static uint64_t times[3][rounds];

static void *sample(void *unused) {
    struct rusage usage;
    int queries = 0;
    ready = 1;
    do {
        CHECK(!getrusage(RUSAGE_SELF, &usage));
        ++queries;
    } while (!done);
    printf("queries=%d\n", queries);
    return NULL;
}

static int compare(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}

int main(void) {
    mach_port_t task = mach_task_self(), port;
    vm_address_t big = 0, object = 0;
    CHECK(!vm_allocate(task, &big, 64 << 20, VM_FLAGS_ANYWHERE));
    *(volatile char *)big = 1;
    CHECK(!vm_allocate(task, &object, vm_page_size, VM_FLAGS_ANYWHERE | VM_FLAGS_PURGABLE));
    CHECK(!mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &port));
    pthread_t thread;
    CHECK(!pthread_create(&thread, NULL, sample, NULL));
    while (!ready) sched_yield();
    for (int i = 0; i < rounds; ++i) {
        int state = (i & 1) ? VM_PURGABLE_NONVOLATILE : VM_PURGABLE_VOLATILE;
        uint64_t start = now();
        CHECK(!vm_purgable_control(task, object, VM_PURGABLE_SET_STATE, &state));
        times[0][i] = now() - start;
        CHECK(state == (i & 1));
        vm_address_t addr = 0;
        start = now();
        CHECK(!vm_allocate(task, &addr, vm_page_size, VM_FLAGS_ANYWHERE));
        times[1][i] = now() - start;
        CHECK(!vm_deallocate(task, addr, vm_page_size));
        union { mach_msg_header_t h; uint64_t words[32]; } msg = {0};
        msg.h.msgh_remote_port = port;
        msg.h.msgh_id = 10000 + i;
        msg.h.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0);
        CHECK(!mach_msg(&msg.h, MACH_SEND_MSG, sizeof(msg.h), 0, 0, 0, 0));
        msg.h.msgh_id = 0;
        start = now();
        CHECK(!mach_msg(&msg.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(msg), port, 2000, 0));
        times[2][i] = now() - start;
        CHECK(msg.h.msgh_id == 10000 + i && msg.h.msgh_local_port == port);
    }
    done = 1;
    CHECK(!pthread_join(thread, NULL));
    const char *names[] = {"purgable_control", "vm_allocate", "mach_msg_receive"};
    for (int i = 0; i < 3; ++i) {
        qsort(times[i], rounds, sizeof(uint64_t), compare);
        printf("%s n=%d p50=%.3f p99=%.3f max=%.3f us\n", names[i], rounds,
               times[i][rounds/2]/1e3, times[i][rounds*99/100]/1e3, times[i][rounds-1]/1e3);
    }
    return 0;
}
