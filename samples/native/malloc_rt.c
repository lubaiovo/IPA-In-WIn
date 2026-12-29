// Build with build_system_sample("NativeMallocRT", "malloc_rt.c", "-fno-builtin").
// Optional argument: iteration count for a single 64-byte malloc/free trace.
#include <os/lock.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "failed line %d\n", __LINE__); abort(); } } while (0)

static uint64_t now(void) { return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW); }

static void report(const char *name, unsigned size, unsigned count, uint64_t start) {
    uint64_t elapsed = now() - start;
    printf("%s %u %u %llu ns\n", name, size, count, (unsigned long long)elapsed);
}

static uintptr_t tsd(void) {
    uintptr_t p;
    __asm volatile("mrs %0, tpidrro_el0" : "=r"(p));
    return p;
}

// xnu-10002.81.5 osfmk/arm64/machine_routines.c platform_syscall.
static void set_tsd(uintptr_t p) {
    register uintptr_t x0 __asm("x0") = p, x3 __asm("x3") = 2, x16 __asm("x16") = 0x80000000;
    __asm volatile("svc #0x80" : "+r"(x0), "+r"(x3), "+r"(x16) :: "memory", "cc");
}

static void verify_tsd(void) {
    uintptr_t saved = tsd(), local = (uintptr_t)&saved;
    set_tsd(local);
    uintptr_t a = tsd();
    set_tsd(UINTPTR_MAX);
    uintptr_t b = tsd();
    set_tsd(saved);
    CHECK(saved && a == local && !b && tsd() == saved);
    // Restore the Darwin CPU number before calling back into libSystem.
    uintptr_t cpu, observed;
    __asm volatile("mrs %0, tpidr_el0\n"
                   "msr tpidr_el0, %2\n"
                   "mrs %1, tpidr_el0\n"
                   "msr tpidr_el0, %0"
                   : "=&r"(cpu), "=&r"(observed) : "r"(local) : "memory");
    CHECK(observed == local);
}

static void churn(unsigned n, unsigned size) {
    for (unsigned i = 0; i < n; ++i) {
        unsigned char *p = malloc(size);
        CHECK(p);
        p[size - 1] = i;
        free(p);
    }
}

static void allocate(unsigned n, unsigned size) {
    uint64_t start = now();
    churn(n, size);
    report("malloc_free", size, n, start);
}

static void reusable(unsigned n) {
    const unsigned size = 65536;
    volatile unsigned char *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    CHECK(p != MAP_FAILED);
    uint64_t start = now();
    for (unsigned i = 0; i < n; ++i) {
        CHECK(!madvise((void *)p, size, MADV_FREE_REUSABLE));
        CHECK(!madvise((void *)p, size, MADV_FREE_REUSE));
        // The old contents need not survive. Check that the mapping does.
        p[size - 1] = i;
        CHECK(p[size - 1] == (unsigned char)i);
    }
    report("reuse_touch", size, n, start);
    CHECK(!munmap((void *)p, size));
}

static void resize(unsigned n, unsigned size) {
    uint64_t start = now();
    for (unsigned i = 0; i < n; ++i) {
        unsigned char *p = calloc(1, size);
        CHECK(p && !p[0] && !p[size - 1]);
        p[size - 1] = 123;
        free(p);
    }
    report("calloc_free", size, n, start);
    start = now();
    for (unsigned i = 0; i < n; ++i) {
        unsigned char *p = malloc(size);
        CHECK(p);
        p[size - 1] = 123;
        p = realloc(p, size * 2);
        CHECK(p && p[size - 1] == 123);
        free(p);
    }
    report("grow_free", size, n, start);
}

static void buffers(unsigned n, unsigned size) {
    unsigned char *a = malloc(size + 17), *b = malloc(size + 17);
    CHECK(a && b);
    memset(a, 'x', size + 17);
    memset(b, 'y', size + 17);
    uint64_t start = now();
    for (unsigned i = 0; i < n; ++i) memset(b + 1, 0, size);
    report("clear", size, n, start);
    CHECK(b[0] == 'y' && b[size + 1] == 'y');
    for (unsigned i = 1; i <= size; ++i) CHECK(!b[i]);
    start = now();
    for (unsigned i = 0; i < n; ++i) memmove(b + 1, a, size);
    report("move", size, n, start);
    b[size + 1] = 0;
    start = now();
    for (unsigned i = 0; i < n; ++i) CHECK(!memcmp(b + 1, a, size));
    report("compare", size, n, start);
    start = now();
    for (unsigned i = 0; i < n; ++i) CHECK(strlen((char *)b + 1) == size);
    report("strlen", size, n, start);
    for (unsigned i = 0; i < size; ++i) a[i] = i;
    memmove(a + 7, a, size);
    memmove(a, a + 7, size);
    for (unsigned i = 0; i < size; ++i) CHECK(a[i] == (unsigned char)i);
    free(a);
    free(b);
}

static os_unfair_lock unfair = OS_UNFAIR_LOCK_INIT;
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static unsigned counter;
static atomic_uint ready, go;
enum test { Unfair, Mutex, Cross, Parallel };
enum { Batch = 256 };
static unsigned char *slots[Batch];
static atomic_uint turn;

struct job { enum test test; unsigned n, id; };

static void *worker(void *arg) {
    struct job j = *(struct job *)arg;
    verify_tsd();
    uintptr_t base = tsd();
    atomic_fetch_add(&ready, 1);
    while (!atomic_load(&go)) usleep(20);
    if (j.test == Parallel) {
        churn(j.n, 1024);
        CHECK(tsd() == base);
        return NULL;
    }
    for (unsigned i = 0; i < j.n; ++i) {
        if (j.test == Cross) {
            while (atomic_load(&turn) != j.id) {}
            for (unsigned k = 0; k < Batch; ++k) {
                unsigned size = 16 << (k % 7);
                if (!j.id) {
                    slots[k] = malloc(size);
                    CHECK(slots[k]);
                    slots[k][size - 1] = i + k;
                } else {
                    CHECK(slots[k][size - 1] == (unsigned char)(i + k));
                    free(slots[k]);
                }
            }
            atomic_store(&turn, 1 - j.id);
        } else if (j.test == Unfair) {
            os_unfair_lock_lock(&unfair);
            ++counter;
            os_unfair_lock_unlock(&unfair);
        } else {
            CHECK(!pthread_mutex_lock(&mutex));
            ++counter;
            CHECK(!pthread_mutex_unlock(&mutex));
        }
    }
    CHECK(tsd() == base);
    return NULL;
}

static void threaded(enum test test, unsigned n, unsigned threads) {
    pthread_t t[2];
    struct job jobs[2];
    counter = ready = go = turn = 0;
    for (unsigned i = 0; i < threads; ++i) {
        jobs[i] = (struct job){test, n, i};
        CHECK(!pthread_create(&t[i], NULL, worker, &jobs[i]));
    }
    while (atomic_load(&ready) != threads) usleep(20);
    uint64_t start = now();
    atomic_store(&go, 1);
    for (unsigned i = 0; i < threads; ++i) CHECK(!pthread_join(t[i], NULL));
    static const char *names[] = {"unfair", "mutex", "cross", "parallel_tiny"};
    report(names[test], threads, test == Cross ? n * Batch : threads * n, start);
    if (test == Cross) CHECK(!atomic_load(&turn));
    if (test == Unfair || test == Mutex) CHECK(counter == n * threads);
}

int main(int argc, char **argv) {
    verify_tsd();
    if (argc > 1) {
        allocate(atoi(argv[1]), 64);
        return 0;
    }
    for (unsigned pass = 0; pass < 3; ++pass) {
        unsigned n = pass ? 100000 : 1000;
        printf("pass %u\n", pass);
        pthread_t self = pthread_self();
        uint64_t start = now();
        for (unsigned i = 0; i < n * 20; ++i) CHECK(*(volatile pthread_t *)tsd() == self);
        report("tls_self", 0, n * 20, start);
        for (unsigned size = 16; size <= 4096; size *= 4) {
            allocate(n, size);
            resize(n / 4, size);
        }
        buffers(n, 64);
        buffers(n / 100, 65536);
        threaded(Unfair, n * 4, 1);
        threaded(Mutex, n * 4, 1);
        threaded(Unfair, n / 5, 2);
        threaded(Mutex, n / 5, 2);
        threaded(Cross, n / Batch, 2);
        threaded(Parallel, n, 2);
        reusable(n / 100);
    }
    puts("malloc_rt verified");
    return 0;
}
