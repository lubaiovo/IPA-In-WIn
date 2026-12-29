// mlock of a large range on one thread, while others map memory, wire the same pages and take a part away.
// xnu-10002.81.5 osfmk/vm/vm_map.c vm_map_wire_nested counts the wires, and unlocks the map to bring the pages in.
#include <errno.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <time.h>

enum { kSize = 256 << 20, kPage = 16384 };
static uint8_t *range;
static atomic_int started, finished;

static double now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6; }
static int fail(const char *what) { printf("%s: errno %d\n", what, errno); exit(1); }

static void *wire(void *took) {
    ++started;
    const double from = now();
    if (mlock(range, kSize)) fail("mlock");
    *(double *)took = now() - from;
    ++finished;
    return NULL;
}

int main(void) {
    // Each round has fresh pages, so that the wire has to bring them in.
    double wiring = 0, longest = 0;
    int calls = 0;
    for (int round = 0; round < 4; ++round) {
        range = mmap(NULL, kSize, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        if (range == MAP_FAILED) fail("mmap");
        const int two = round == 2, hole = round == 3;
        started = finished = 0;
        double took[2] = {0, 0};
        pthread_t threads[2];
        for (int i = 0; i <= two; ++i) pthread_create(&threads[i], NULL, wire, &took[i]);
        while (!started) sched_yield();
        if (hole) {
            // Away while it is wired, or before: then mlock finds the hole and says ENOMEM, which is right too.
            struct timespec rest = {0, 2000000};
            nanosleep(&rest, NULL);
            if (munmap(range + kSize - 64 * kPage, 32 * kPage)) fail("munmap");
        }
        while (finished <= two) {
            const double from = now();
            void *small = mmap(NULL, kPage, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
            if (small == MAP_FAILED || munmap(small, kPage)) fail("small");
            const double one = now() - from;
            if (round < 2) longest = one > longest ? one : longest, ++calls;
        }
        for (int i = 0; i <= two; ++i) pthread_join(threads[i], NULL);
        if (round < 2) wiring += took[0] / 2;
        for (size_t at = 0; at < kSize; at += kPage)
            if (!(hole && at >= kSize - 64 * kPage && at < kSize - 32 * kPage)) {
                char in = 0;
                if (mincore(range + at, kPage, &in) || !(in & 1)) return printf("page %zu is not resident\n", at / kPage), 1;
                range[at] = (uint8_t)at;
            }
        for (int i = 0; i <= two; ++i)
            if (munlock(range, kSize)) fail("munlock");
        // After as many unlocks the range is not wired any more: free pages can go.
        if (madvise(range, kPage, MADV_FREE)) fail("madvise");
        if (munmap(range, kSize)) fail("munmap all");
    }
    printf("wired in %.1f ms, meanwhile %d other mappings, the longest %.1f ms\n", wiring, calls, longest);
    if (calls < 50) return printf("other threads waited for the wire\n"), 1;
    printf("large wire OK\n");
    return 0;
}
