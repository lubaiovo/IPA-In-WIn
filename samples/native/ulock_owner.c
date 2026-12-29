// XNU 10002.81.5 sys_ulock.c: locked compare before owner translation,
// ulock_resolve_owner, and ULF_WAKE_THREAD. Like ulock_peer.c this uses
// the runner's movable thread send rights, not pinned thread ports.
#include <errno.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

extern int __ulock_wait(uint32_t, void *, uint64_t, uint32_t);
extern int __ulock_wait2(uint32_t, void *, uint64_t, uint64_t, uint64_t);
extern int __ulock_wake(uint32_t, void *, uint64_t);
enum { Wait = 0x1000002, Adaptive = 0x40000, Target = 0x1000201 };
#define CHECK(x) do { if (!(x)) { printf("owner failure line=%d errno=%d\n",__LINE__,errno); return 1; } } while (0)
static atomic_uint entered, start;
static mach_port_t port;
static unsigned rounds;

static void *holder(void *arg) {
    ++entered;
    for (;;) usleep(10000);
}

static void *query(void *arg) {
    ++entered;
    while (!atomic_load(&start)) usleep(100);
    for (unsigned i=0; i<rounds; ++i) {
        mach_port_urefs_t refs = 0;
        if (mach_port_get_refs(mach_task_self(),port,MACH_PORT_RIGHT_SEND,&refs) || refs!=1)
            return (void *)1;
    }
    return NULL;
}

// Each 1 ns wait must resolve the live thread before timing out. Multiple
// independent names compete for the translation cache while the other
// threads look up a Mach send right. Retire half the owners' send rights
// and check every name again while all the threads are still alive.
static int rotate(unsigned n, int drop) {
    enum { count = 48 };
    pthread_t owners[count], traffic[8];
    mach_port_t names[count];
    CHECK(!mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port));
    CHECK(!mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND));
    for (unsigned i=0; i<count; ++i) {
        CHECK(!pthread_create(owners+i,NULL,holder,NULL));
        names[i] = pthread_mach_thread_np(owners[i]);
        CHECK(MACH_PORT_VALID(names[i]));
        for (unsigned j=0; j<i; ++j) CHECK(names[i] != names[j]);
    }
    for (unsigned i=0; i<n; ++i) CHECK(!pthread_create(traffic+i,NULL,query,NULL));
    while (atomic_load(&entered)!=count+n) usleep(100);
    uint64_t t = clock_gettime_nsec_np(CLOCK_MONOTONIC);
    atomic_store(&start,1);
    for (unsigned i=0; i<rounds; ++i) {
        uint32_t word = names[i%count] & ~1u;
        CHECK(__ulock_wait2(Wait,&word,word,1,0)==-ETIMEDOUT);
    }
    t = clock_gettime_nsec_np(CLOCK_MONOTONIC)-t;
    for (unsigned i=0; i<n; ++i) {
        void *status;
        CHECK(!pthread_join(traffic[i],&status) && !status);
    }
    for (unsigned i=0; i<count; ++i) {
        uint32_t word = names[i] & ~1u;
        CHECK(__ulock_wait2(Wait,&word,word,1,0)==-ETIMEDOUT);
        if (i%2 && drop) {
            mach_port_urefs_t refs;
            CHECK(!mach_port_get_refs(mach_task_self(),names[i],MACH_PORT_RIGHT_SEND,&refs) && refs && refs<32);
            for (unsigned j=0; j<refs; ++j) CHECK(!mach_port_deallocate(mach_task_self(),names[i]));
        } else if (i%2) CHECK(!mach_port_destroy(mach_task_self(), names[i]));
        CHECK(__ulock_wait2(Wait,&word,word,1,0)==(i%2 ? -EOWNERDEAD : -ETIMEDOUT));
    }
    for (unsigned i=0; i<count; ++i) {
        uint32_t word = names[i] & ~1u;
        CHECK(__ulock_wait2(Wait|Adaptive,&word,word,1,0)==(i%2 ? -EOWNERDEAD : -ETIMEDOUT));
        CHECK(__ulock_wake(Target,&word,names[i])==(i%2 ? -ESRCH : -ENOENT));
    }
    CHECK(!mach_port_destroy(mach_task_self(),port));
    printf("rotating owners=48 revoked=24 waits=%u ipc=%u elapsed_us=%llu\n",
           rounds,n*rounds,(unsigned long long)(t/1000));
    fflush(stdout);
    _exit(0);
}

int main(int argc, char **argv) {
    const unsigned n = argc>1 ? atoi(argv[1]) : 2;
    rounds = argc>2 ? atoi(argv[2]) : 2000;
    CHECK(n<=8 && rounds && rounds<=100000);
    if (argc==4 && !strcmp(argv[3],"rotate")) return rotate(n,0);
    if (argc==4 && !strcmp(argv[3],"rotate-drop")) return rotate(n,1);
    pthread_t owner, traffic[8];
    CHECK(!pthread_create(&owner,NULL,holder,NULL));
    CHECK(!mach_port_allocate(mach_task_self(),MACH_PORT_RIGHT_RECEIVE,&port));
    CHECK(!mach_port_insert_right(mach_task_self(),port,port,MACH_MSG_TYPE_MAKE_SEND));
    for (unsigned i=0;i<n;++i) CHECK(!pthread_create(traffic+i,NULL,query,NULL));
    while (atomic_load(&entered)!=n+1) usleep(100);
    mach_port_t name = pthread_mach_thread_np(owner);
    uint32_t word = name & ~1u;
    CHECK(__ulock_wait(Wait,&word,word,1000)==-ETIMEDOUT);
    CHECK(__ulock_wait(Wait|Adaptive,&word,word,1000)==-ETIMEDOUT);
    CHECK(__ulock_wake(Target,&word,name)==-ENOENT);
    const uint64_t t = clock_gettime_nsec_np(CLOCK_MONOTONIC);
    atomic_store(&start,1);
    // Owner name does not resolve, but the compared value differs.
    for (unsigned i=0;i<rounds*10;++i)
        CHECK(!__ulock_wait(Wait,&word,0,1000));
    const uint64_t elapsed = clock_gettime_nsec_np(CLOCK_MONOTONIC)-t;
    for (unsigned i=0;i<n;++i) {
        void *status;
        CHECK(!pthread_join(traffic[i],&status) && !status);
    }
    // Refresh after the other threads have exited. A partial uref drop
    // must still resolve. Dropping the last uref must invalidate it even
    // though the pthread and its guest stack are still alive.
    CHECK(!mach_port_mod_refs(mach_task_self(),name,MACH_PORT_RIGHT_SEND,1));
    CHECK(__ulock_wait(Wait,&word,word,1000)==-ETIMEDOUT);
    CHECK(!mach_port_deallocate(mach_task_self(),name));
    CHECK(__ulock_wait(Wait,&word,word,1000)==-ETIMEDOUT);
    mach_port_urefs_t refs = 0;
    CHECK(!mach_port_get_refs(mach_task_self(),name,MACH_PORT_RIGHT_SEND,&refs) && refs && refs<32);
    for (unsigned i=0;i<refs;++i) CHECK(!mach_port_deallocate(mach_task_self(),name));
    CHECK(__ulock_wait(Wait,&word,word,1000)==-EOWNERDEAD);
    CHECK(__ulock_wait(Wait|Adaptive,&word,word,1000)==-EOWNERDEAD);
    CHECK(__ulock_wake(Target,&word,name)==-ESRCH);
    CHECK(!__ulock_wait(Wait,&word,0,1000));
    CHECK(!mach_port_destroy(mach_task_self(),port));
    printf("owner live right revoked, mismatch=%u ipc=%u elapsed_us=%llu\n",
           rounds*10,rounds*n,(unsigned long long)(elapsed/1000));
    // The deliberately revoked name is also cached by libpthread.
    // Leave its owner alive until process exit: pthread_join itself
    // needs that name when contending on the internal pthread list.
    fflush(stdout);
    _exit(0);
}
