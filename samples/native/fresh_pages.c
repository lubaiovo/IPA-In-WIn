// A store that touches new pages while other threads change the address space has to stay a plain store: the page
// arrives (vm_fault, xnu-10002.81.5) and nothing about the instruction changes. Afterwards, with everything quiet,
// the loop that went through it runs as fast as a copy of it that did not.
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>

static atomic_int done;
static void *churn(void *unused) {
    while (!atomic_load(&done)) {
        void *p = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        if (p == MAP_FAILED || mprotect(p, 1 << 20, PROT_READ) || munmap(p, 1 << 20)) return (void *)1;
    }
    return NULL;
}
#define FILL(name) __attribute__((noinline)) static void name(volatile uint8_t *p, size_t n) { for (size_t i = 0; i < n; ++i) p[i] = (uint8_t)i; }
FILL(disturbed)
FILL(quiet)

static double seconds(void (*fill)(volatile uint8_t *, size_t), uint8_t *p, size_t n) {
    mach_timebase_info_data_t base;
    mach_timebase_info(&base);
    double best = 1e9;
    for (int i = 0; i < 5; ++i) {
        const uint64_t begin = mach_absolute_time();
        fill(p, n);
        const double took = (double)(mach_absolute_time() - begin) * base.numer / base.denom / 1e9;
        if (took < best) best = took;
    }
    return best;
}

int main(void) {
    enum { THREADS = 4, SIZE = 32 << 20 };
    pthread_t threads[THREADS];
    for (int i = 0; i < THREADS; ++i) pthread_create(&threads[i], NULL, churn, NULL);
    for (int i = 0; i < 8; ++i) {
        uint8_t *p = mmap(NULL, SIZE, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        if (p == MAP_FAILED) return 1;
        disturbed(p, SIZE);
        for (size_t at = 0; at < SIZE; at += 4097) if (p[at] != (uint8_t)at) return 2;
        munmap(p, SIZE);
    }
    atomic_store(&done, 1);
    for (int i = 0; i < THREADS; ++i) {
        void *failed;
        pthread_join(threads[i], &failed);
        if (failed) return 3;
    }
    uint8_t *p = mmap(NULL, SIZE / 4, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (p == MAP_FAILED) return 1;
    const double plain = seconds(quiet, p, SIZE / 4), after = seconds(disturbed, p, SIZE / 4);
    printf("fresh pages: undisturbed %.4f s, disturbed before %.4f s\n", plain, after);
    return after < plain * 4 ? 0 : 4;
}
