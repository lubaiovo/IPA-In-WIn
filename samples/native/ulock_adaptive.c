// XNU 10002.81.5 bsd/kern/sys_ulock.c sys_ulock_wait2 and ulock_wake.
// Adaptive unfair waits compare before ull_get. A normal wait must still
// see a conflicting opcode and report EDOM before testing the guest word.
#include <errno.h>
#include <mach/mach.h>
#include <os/lock.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

extern int __ulock_wait(uint32_t, void *, uint64_t, uint32_t);
extern int __ulock_wake(uint32_t, void *, uint64_t);
enum { Compare=1, Unfair=2, Adaptive=0x40000, NoErrno=0x1000000, Target=0x200 };
static unsigned word;
static os_unfair_lock guard = OS_UNFAIR_LOCK_INIT;
static int counter;
static atomic_int go;

static void *waiter(void *unused) {
    return (void *)(intptr_t)__ulock_wait(Compare|NoErrno, &word, 0, 4000000);
}

static void *increment(void *unused) {
    while (!atomic_load(&go)) usleep(100);
    for (int i=0; i<10000; ++i) {
        os_unfair_lock_lock(&guard);
        ++counter;
        os_unfair_lock_unlock(&guard);
    }
    return NULL;
}

int main(void) {
    pthread_t thread, group[6];
    if (__ulock_wake(Unfair|NoErrno, &word, 0) != -ENOENT ||
        __ulock_wake(Compare|Target|NoErrno, &word, 0) != -ESRCH ||
        __ulock_wake(Unfair|Target|NoErrno, &word, 0) != -EINVAL) return 1;
    if (__ulock_wait(Unfair|Adaptive|NoErrno, (void *)4, 1, 1) != -EFAULT ||
        __ulock_wait(Unfair|Adaptive|NoErrno, (void *)5, 1, 1) != -EINVAL) return 2;
    if (pthread_create(&thread, NULL, waiter, NULL)) return 3;
    // A non-adaptive wait with a different value can never block here.
    // EDOM proves the compare waiter has registered on the same key.
    int status = 0;
    for (int i=0; i<1000 && status==0; ++i) {
        usleep(1000);
        status = __ulock_wait(Unfair|NoErrno, &word, 1, 1);
    }
    if (status != -EDOM) return 4;
    if (__ulock_wait(Unfair|Adaptive|NoErrno, &word, 1, 1)) return 5;
    if (__ulock_wait(Unfair|Adaptive|NoErrno, &word, 0, 1) != -EDOM) return 6;
    if (__ulock_wake(Unfair|NoErrno, &word, 0) != -EDOM) return 7;
    void *result;
    if (__ulock_wake(Compare|Target, &word, pthread_mach_thread_np(thread)) ||
        pthread_join(thread, &result) || result) return 8;
    if (__ulock_wake(Compare|NoErrno, &word, 0) != -ENOENT) return 9;
    for (int i=0; i<6; ++i) if (pthread_create(&group[i], NULL, increment, NULL)) return 10;
    atomic_store(&go, 1);
    for (int i=0; i<6; ++i) if (pthread_join(group[i], &result) || result) return 11;
    if (counter != 60000) return 12;
    puts("adaptive compare, opcode conflict, target and 60000 unfair increments verified");
    return 0;
}
