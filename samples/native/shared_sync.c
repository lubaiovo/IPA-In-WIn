// Process-shared pthread objects and shared ulocks reached through two
// addresses of one VM object. libpthread-519 kern_synch.c ksyn_wqfind keys a
// PTHREAD_PROCESS_SHARED queue by VM object and offset (ksyn_findobj), and
// xnu-10002.81.5 sys_ulock.c does the same for UL_COMPARE_AND_WAIT_SHARED.
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

extern int __ulock_wait(uint32_t operation, void *addr, uint64_t value, uint32_t timeout);
extern int __ulock_wake(uint32_t operation, void *addr, uint64_t wake_value);
#define UL_COMPARE_AND_WAIT_SHARED 3

struct shared {
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    pthread_rwlock_t rwlock;
    volatile int flag, stage;
    volatile uint32_t word;
};

static struct shared *a, *b; // two addresses of one page

static void *waiter(void *unused) {
    (void)unused;
    // Blocks in psynch_mutexwait through the alias while main holds the mutex.
    if (pthread_mutex_lock(&b->mutex)) return (void *)1;
    b->stage = 1;
    while (!b->flag) if (pthread_cond_wait(&b->cond, &b->mutex)) return (void *)2;
    if (pthread_mutex_unlock(&b->mutex)) return (void *)3;
    // Blocks in psynch_rw_rdlock through the alias while main writes.
    if (pthread_rwlock_rdlock(&b->rwlock)) return (void *)4;
    const int stage = b->stage;
    if (pthread_rwlock_unlock(&b->rwlock)) return (void *)5;
    if (stage != 2) return (void *)6;
    // Shared compare-and-wait on the alias, woken through the original.
    while (b->word == 0) {
        int r = __ulock_wait(UL_COMPARE_AND_WAIT_SHARED, (void *)&b->word, 0, 0);
        if (r < 0 && errno != EINTR) return (void *)7;
    }
    return NULL;
}

int main(void) {
    // Two MAP_SHARED views of one vnode page.
    const size_t size = (size_t)getpagesize();
    const char *path = "/var/tmp/shared-sync";
    unlink(path);
    const int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0 || ftruncate(fd, (off_t)size)) return 1;
    a = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    b = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (a == MAP_FAILED || b == MAP_FAILED || a == b) return 2;
    a->word = 7;
    if (b->word != 7) return 3;
    a->word = 0;
    pthread_mutexattr_t ma;
    pthread_condattr_t ca;
    pthread_rwlockattr_t ra;
    if (pthread_mutexattr_init(&ma) || pthread_mutexattr_setpshared(&ma, PTHREAD_PROCESS_SHARED) ||
        pthread_mutex_init(&a->mutex, &ma)) return 4;
    if (pthread_condattr_init(&ca) || pthread_condattr_setpshared(&ca, PTHREAD_PROCESS_SHARED) ||
        pthread_cond_init(&a->cond, &ca)) return 5;
    if (pthread_rwlockattr_init(&ra) || pthread_rwlockattr_setpshared(&ra, PTHREAD_PROCESS_SHARED) ||
        pthread_rwlock_init(&a->rwlock, &ra)) return 6;

    if (pthread_mutex_lock(&a->mutex)) return 7;
    pthread_t thread;
    if (pthread_create(&thread, NULL, waiter, NULL)) return 8;
    usleep(100000);
    if (pthread_mutex_unlock(&a->mutex)) return 9;
    for (;;) {
        if (pthread_mutex_lock(&a->mutex)) return 10;
        if (a->stage == 1) break;
        if (pthread_mutex_unlock(&a->mutex)) return 11;
        usleep(1000);
    }
    if (pthread_rwlock_wrlock(&a->rwlock)) return 12;
    a->flag = 1;
    if (pthread_cond_signal(&a->cond) || pthread_mutex_unlock(&a->mutex)) return 13;
    usleep(100000);
    a->stage = 2;
    if (pthread_rwlock_unlock(&a->rwlock)) return 14;
    usleep(100000);
    a->word = 1;
    const int woke = __ulock_wake(UL_COMPARE_AND_WAIT_SHARED, (void *)&a->word, 0);
    void *result = (void *)-1;
    if (pthread_join(thread, &result)) return 15;
    if (result) { printf("waiter failed at %ld\n", (long)result); return 16; }
    if (pthread_mutex_destroy(&a->mutex) || pthread_cond_destroy(&a->cond) || pthread_rwlock_destroy(&a->rwlock)) return 17;
    munmap(a, size);
    munmap(b, size);
    close(fd);
    unlink(path);
    printf("process-shared mutex, cond, rwlock and shared ulock meet across aliases (wake=%d)\n", woke);
    return woke == 0 ? 0 : 18;
}
