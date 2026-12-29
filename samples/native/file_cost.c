// Run with a fresh --device-state. Exclude setup, warm-up and result checking.
#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/attr.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { printf("line %d errno %d\n", __LINE__, errno); exit(1); } } while (0)
static mach_timebase_info_data_t clock_scale;
static uint64_t times[4096];
static int compare(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}
static void report(const char *op, int count) {
    qsort(times, count, sizeof(*times), compare);
    double us = (double)clock_scale.numer / clock_scale.denom / 1000;
    printf("%s n=%d p50=%.3f p95=%.3f max=%.3f us\n", op, count, times[count/2]*us,
           times[count*95/100]*us, times[count-1]*us);
}
#define MEASURE(name, n, setup, call, verify) do { \
    for (int i = -16; i < (n); ++i) { \
        setup; \
        uint64_t begin = mach_absolute_time(); \
        call; \
        uint64_t elapsed = mach_absolute_time() - begin; \
        CHECK(verify); \
        if (i >= 0) times[i] = elapsed; \
    } \
    report(name, n); \
} while (0)

// xnu-10002.81.5 bsd/kern/syscalls.master getdirentries64.
static long entries(int fd, void *buf, uint64_t *base) {
    register long x0 asm("x0") = fd, x2 asm("x2") = 4096, nr asm("x16") = 344;
    register void *x1 asm("x1") = buf;
    register uint64_t *x3 asm("x3") = base;
    asm volatile("svc #0x80\ncneg x0,x0,cs" : "+r"(x0), "+r"(x1) : "r"(x2),"r"(x3),"r"(nr) : "memory","cc");
    return x0;
}
static int writer;
static atomic_int phase;
static void *sync_thread(void *arg) {
    while (!atomic_load(&phase)) usleep(100);
    for (int i = 0; i < 80; ++i) {
        CHECK(pwrite(writer, &i, sizeof i, 0) == sizeof i);
        CHECK(*(int *)arg ? !fcntl(writer, F_FULLFSYNC) : !fsync(writer));
        usleep(100);
    }
    atomic_store(&phase, 2);
    return NULL;
}

int main(void) {
    CHECK(!mach_timebase_info(&clock_scale));
    char dir[1024];
    snprintf(dir, sizeof dir, "%s/tmp/cost", getenv("HOME"));
    CHECK(!mkdir(dir, 0700) && !chdir(dir));
    char buf[4096] = {1};
    int fd = open("file", O_CREAT | O_RDWR, 0600);
    CHECK(fd >= 0 && write(fd, buf, sizeof buf) == sizeof buf);
    writer = open("writer", O_CREAT | O_RDWR, 0600);
    CHECK(writer >= 0 && !symlink("file","a") && !symlink("a","b") && !symlink("b","c") && !symlink("c","d"));
    CHECK(!fsync(fd));
    struct stat st;
    struct attrlist attrs = {.bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_NAME | ATTR_CMN_FILEID};
    int rc, f;
    long bytes;
    uint64_t base;
    void *view;
    MEASURE("timer", 512, (void)0, (void)0, 1);
    MEASURE("open", 512, (void)0, f = open("file", O_RDONLY), f >= 0 && !close(f));
    MEASURE("open-miss", 512, (void)0, f = open("absent", O_RDONLY), f == -1 && errno == ENOENT);
    MEASURE("close", 512, CHECK((f = open("file", O_RDONLY)) >= 0), rc = close(f), !rc);
    MEASURE("stat", 512, (void)0, rc = stat("file", &st), !rc && st.st_size == sizeof buf);
    MEASURE("stat-miss", 512, (void)0, rc = stat("absent", &st), rc == -1 && errno == ENOENT);
    MEASURE("stat-alternate-miss", 512, (void)0, rc = stat(i & 1 ? "absent" : "missing", &st), rc == -1 && errno == ENOENT);
    MEASURE("stat-4links", 512, (void)0, rc = stat("d", &st), !rc && st.st_size == sizeof buf);
    MEASURE("lstat", 512, (void)0, rc = lstat("file", &st), !rc && S_ISREG(st.st_mode));
    MEASURE("lstat-link", 512, (void)0, rc = lstat("d", &st), !rc && S_ISLNK(st.st_mode));
    MEASURE("lstat-miss", 512, (void)0, rc = lstat("absent", &st), rc == -1 && errno == ENOENT);
    MEASURE("access", 512, (void)0, rc = access("file", F_OK), !rc);
    MEASURE("access-miss", 512, (void)0, rc = access("absent", F_OK), rc == -1 && errno == ENOENT);
    MEASURE("getattrlist", 512, (void)0, rc = getattrlist("file", &attrs, buf, sizeof buf, 0), !rc);
    MEASURE("getattrlist-miss", 512, (void)0, rc = getattrlist("absent", &attrs, buf, sizeof buf, 0), rc == -1 && errno == ENOENT);
    MEASURE("getdirentries64", 256, CHECK((f = open(".", O_RDONLY)) >= 0), bytes = entries(f, buf, &base), bytes > 0 && !base && !close(f));
    MEASURE("pread4k", 512, (void)0, bytes = pread(fd, buf, sizeof buf, 0), bytes == sizeof buf);
    MEASURE("mmap4k", 256, (void)0, view = mmap(NULL, sizeof buf, PROT_READ, MAP_PRIVATE, fd, 0),
            view != MAP_FAILED && *(volatile char *)view == 1 && !munmap(view, sizeof buf));
    MEASURE("write4k", 512, CHECK(!lseek(fd, 0, SEEK_SET)), bytes = write(fd, buf, sizeof buf), bytes == sizeof buf);
    MEASURE("fsync-clean", 512, (void)0, rc = fsync(fd), !rc);
    MEASURE("fsync-dirty", 256, CHECK(pwrite(fd, buf, 1, 0) == 1), rc = fsync(fd), !rc);
    MEASURE("close-dirty", 192, CHECK((f = open("file", O_WRONLY)) >= 0 && write(f, buf, 1) == 1), rc = close(f), !rc);
    MEASURE("rename", 256, (void)0, rc = rename("file", "other"), !rc && !rename("other", "file"));
    MEASURE("rename-miss", 256, (void)0, rc = rename("absent", "other"), rc == -1 && errno == ENOENT);
    MEASURE("unlink", 192, CHECK(!link("file", "other")), rc = unlink("other"), !rc);
    MEASURE("unlink-miss", 256, (void)0, rc = unlink("absent"), rc == -1 && errno == ENOENT);
    for (int full = 0; full < 2; ++full) {
        pthread_t thread;
        atomic_store(&phase, 0);
        CHECK(!pthread_create(&thread, NULL, sync_thread, &full));
        atomic_store(&phase, 1);
        int n = 0;
        while (atomic_load(&phase) != 2 && n < 4096) {
            uint64_t begin = mach_absolute_time();
            rc = stat("file", &st);
            times[n++] = mach_absolute_time() - begin;
            CHECK(!rc);
            usleep(50);
        }
        CHECK(!pthread_join(thread, NULL) && n);
        report(full ? "stat-vs-fullfsync" : "stat-vs-fsync", n);
    }
    CHECK(!close(writer) && !close(fd));
    return 0;
}
