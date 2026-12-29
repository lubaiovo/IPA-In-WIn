// XNU 10002.81.5 sys_ulock.c sys_ulock_wait2:
// ULF_WAIT_WORKQ_DATA_CONTENTION requests THREAD_WAIT_NOREPORT.
// Hold every constrained lane at the same QoS with a bounded ulock wait.
#include <dispatch/dispatch.h>
#include <errno.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/sysctl.h>
#include <unistd.h>

extern int __ulock_wait(uint32_t, void *, uint64_t, uint32_t);
extern int __ulock_wait2(uint32_t, void *, uint64_t, uint64_t, uint64_t);
extern int __ulock_wake(uint32_t, void *, uint64_t);
enum { Compare=1, All=0x100, Data=0x10000, NoErrno=0x1000000 };
static atomic_uint word, started, done, errors, extra;

int main(int argc, char **argv) {
    unsigned ncpu=0;
    size_t size=sizeof ncpu;
    if (sysctlbyname("hw.ncpu",&ncpu,&size,NULL,0) || ncpu<1 || ncpu>64) return 1;
    const unsigned data = argc>1 && atoi(argv[1]) ? Data : 0;
    const unsigned wait2 = argc>2 && atoi(argv[2]);
    dispatch_queue_t queue = dispatch_get_global_queue(QOS_CLASS_DEFAULT,0);
    for (unsigned i=0; i<ncpu; ++i) {
        dispatch_async(queue, ^{
            atomic_fetch_add(&started,1);
            const int ret = wait2 ?
                __ulock_wait2(Compare|NoErrno|data,&word,0,6000000000ull,0) :
                __ulock_wait(Compare|NoErrno|data,&word,0,6000000);
            if (ret < 0 || atomic_load(&word)!=1) atomic_fetch_add(&errors,1);
            atomic_fetch_add(&done,1);
        });
    }
    for (unsigned i=0; i<2000 && atomic_load(&started)<ncpu; ++i) usleep(1000);
    if (atomic_load(&started)!=ncpu) return 2;
    usleep(30000);
    dispatch_async(queue, ^{ atomic_fetch_add(&extra,1); });
    for (unsigned i=0; i<(data ? 100 : 1000) && !atomic_load(&extra); ++i) usleep(1000);
    const unsigned before = atomic_load(&extra);
    atomic_store(&word,1);
    int woke = __ulock_wake(Compare|All|NoErrno,&word,0);
    for (unsigned i=0; i<2000 && (atomic_load(&done)!=ncpu || !atomic_load(&extra)); ++i) usleep(1000);
    printf("ncpu=%u wait2=%u contention=%u before=%u after=%u done=%u errors=%u wake=%d\n",
           ncpu,wait2,!!data,before,atomic_load(&extra),atomic_load(&done),atomic_load(&errors),woke);
    if (woke || atomic_load(&done)!=ncpu || atomic_load(&extra)!=1 || atomic_load(&errors)) return 3;
    if (before != !data) return 4;
    puts("workqueue contention accounting verified");
    return 0;
}
