// Large private allocations get their host memory in pieces, on first use.
// Whatever touches a page first (threads at once, a system call, a copy, a
// second mapping), the contents have to be those of zero-filled memory.
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define MB (1024ull * 1024)
#define PAGE 16384ull
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s (errno %d)\n", __LINE__, #c, errno); return 1; } } while (0)

static uint8_t *map(size_t size) {
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}

enum { THREADS = 8 };
static _Atomic int ready;
static uint8_t *shared;
static size_t shared_size;
static void *racer(void *argument) {
    (void)argument;
    ++ready;
    while (ready < THREADS) {}
    // Every thread is at the same page at about the same time.
    for (size_t at = 0; at < shared_size; at += PAGE) atomic_fetch_add((_Atomic uint32_t *)(shared + at + 64), 1);
    return NULL;
}

static sigjmp_buf back;
static void caught(int s) { (void)s; siglongjmp(back, 1); }
static int faults(volatile uint8_t *p, int writes) {
    if (sigsetjmp(back, 1)) return 1;
    if (writes) *p = 1; else (void)*p;
    return 0;
}

int main(void) {
    signal(SIGBUS, caught);
    signal(SIGSEGV, caught);

    // Threads at once.
    for (int round = 0; round < 6; ++round) {
        shared_size = 48 * MB;
        CHECK(shared = map(shared_size));
        ready = 0;
        pthread_t t[THREADS];
        for (int i = 0; i < THREADS; ++i) pthread_create(&t[i], NULL, racer, NULL);
        for (int i = 0; i < THREADS; ++i) pthread_join(t[i], NULL);
        for (size_t at = 0; at < shared_size; at += PAGE) {
            CHECK(*(uint32_t *)(shared + at + 64) == THREADS);
            CHECK(!*(uint32_t *)(shared + at) && !*(uint32_t *)(shared + at + PAGE - 4));
        }
        CHECK(!munmap(shared, shared_size));
    }

    // Holes, protections and fixed mappings inside pieces.
    uint8_t *p = map(128 * MB);
    CHECK(p);
    p[5 * MB] = 7;
    CHECK(!munmap(p + 5 * MB - PAGE, PAGE));
    CHECK(faults(p + 5 * MB - 1, 0) && p[5 * MB] == 7 && !p[5 * MB - PAGE - 1]);
    CHECK(mmap(p + 5 * MB - PAGE, PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == p + 5 * MB - PAGE);
    CHECK(!p[5 * MB - 1]);
    CHECK(!mprotect(p + 20 * MB, 3 * PAGE, PROT_READ));
    CHECK(!faults(p + 20 * MB, 0) && faults(p + 20 * MB, 1) && !faults(p + 20 * MB + 3 * PAGE, 1));
    CHECK(!mprotect(p + 40 * MB, 8 * MB, PROT_NONE));
    CHECK(faults(p + 44 * MB, 0));
    CHECK(!mprotect(p + 40 * MB, 8 * MB, PROT_READ | PROT_WRITE));
    CHECK(!p[44 * MB] && !faults(p + 47 * MB, 1));
    CHECK(mmap(p + 60 * MB, 10 * MB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) == p + 60 * MB);
    memset(p + 59 * MB, 3, 12 * MB);
    for (size_t at = 59 * MB; at < 71 * MB; at += 4096) CHECK(p[at] == 3);
    CHECK(!p[59 * MB - 1] && !p[71 * MB]);

    // Pages given back, one by one and in a run, and used again.
    for (size_t at = 60 * MB; at < 62 * MB; at += 2 * PAGE) CHECK(!madvise(p + at, PAGE, MADV_FREE_REUSABLE));
    for (size_t at = 60 * MB; at < 62 * MB; at += 2 * PAGE) {
        CHECK(!madvise(p + at, PAGE, MADV_FREE_REUSE));
        p[at] = 9;
        CHECK(p[at] == 9 && p[at + PAGE] == 3);
    }
    CHECK(!madvise(p + 64 * MB, 4 * MB, MADV_FREE));
    memset(p + 64 * MB, 5, 4 * MB);
    CHECK(p[64 * MB] == 5 && p[68 * MB - 1] == 5 && p[68 * MB] == 3);

    // The kernel is the first to touch a page: across two pieces.
    int fds[2];
    CHECK(!pipe(fds));
    static uint8_t block[3 * PAGE];
    memset(block, 0xa5, sizeof block);
    CHECK(write(fds[1], block, sizeof block) == sizeof block);
    CHECK(read(fds[0], p + 100 * MB - PAGE - 8, sizeof block) == sizeof block);
    CHECK(!p[100 * MB - PAGE - 9] && p[100 * MB - PAGE - 8] == 0xa5 && p[100 * MB + 2 * PAGE - 9] == 0xa5 && !p[100 * MB + 2 * PAGE - 8]);
    CHECK(write(fds[1], p + 110 * MB, 100) == 100 && read(fds[0], block, 100) == 100 && !block[0] && !block[99]);
    char path[1024];
    snprintf(path, sizeof path, "%s/lazy-commit", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
    int fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0600);
    CHECK(fd >= 0 && write(fd, p + 59 * MB, 2 * MB) == 2 * MB);
    CHECK(pread(fd, p + 120 * MB - 100, 2 * MB, 0) == 2 * MB && p[120 * MB - 100] == 3 && !p[122 * MB - 100]);
    close(fd);
    unlink(path);

    // Copies and a second mapping of memory that is partly unused.
    vm_address_t copy = 0;
    CHECK(!vm_allocate(mach_task_self(), &copy, 16 * MB, VM_FLAGS_ANYWHERE));
    CHECK(!vm_copy(mach_task_self(), (vm_address_t)p + 56 * MB, 16 * MB, copy));
    CHECK(!*(uint8_t *)(copy + 1) && *(uint8_t *)(copy + 8 * MB) == 5 && *(uint8_t *)(copy + 13 * MB) == 3);
    uint8_t *source = map(32 * MB);
    CHECK(source);
    source[9 * MB] = 1;
    vm_address_t alias = 0;
    vm_prot_t current, maximum;
    CHECK(!vm_remap(mach_task_self(), &alias, 32 * MB, 0, VM_FLAGS_ANYWHERE, mach_task_self(), (vm_address_t)source,
                         FALSE, &current, &maximum, VM_INHERIT_DEFAULT));
    CHECK(*(uint8_t *)(alias + 9 * MB) == 1 && !*(uint8_t *)(alias + 20 * MB));
    *(uint8_t *)(alias + 20 * MB) = 4;
    source[30 * MB] = 6;
    CHECK(source[20 * MB] == 4 && *(uint8_t *)(alias + 30 * MB) == 6);

    // What is counted as present is what was used.
    uint8_t *fresh = map(64 * MB);
    static char seen[4096];
    CHECK(fresh && !mincore(fresh, 64 * MB, seen));
    int present = 0;
    for (int i = 0; i < 4096; ++i) present += seen[i] & 1;
    CHECK(!present);
    for (int i = 0; i < 4096; i += 64) fresh[i * PAGE] = 1;
    CHECK(!mincore(fresh, 64 * MB, seen));
    for (int i = 0; i < 4096; ++i) present += seen[i] & 1;
    CHECK(present == 64);

    printf("lazy-commit ok\n");
    return 0;
}
