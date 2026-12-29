// The names of files and the contents of other files, when the runner is stopped between two commits of the data volume.
// On a device the kernel goes on after a process was killed: a rename that has returned is there, and what was written
// later never without it (xnu-10002.81.5 vfs_syscalls.c renameat_internal, linkat_internal, unlinkat_internal).
#include <aio.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#define AT "/var/tmp/order-"
static int put(const char* name, const char* text) {
    const int fd = open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    return fd < 0 || write(fd, text, strlen(text)) != (ssize_t)strlen(text) || close(fd) ? -1 : 0;
}
static int holds(const char* name, const char* text) {
    char is[32] = {0};
    const int fd = open(name, O_RDONLY);
    if (fd < 0) return 0;
    const ssize_t count = read(fd, is, sizeof is - 1);
    close(fd);
    return count == (ssize_t)strlen(text) && !strcmp(is, text);
}

int main(int argc, char** argv) {
    const char* how = argc > 1 ? argv[1] : "";
    if (!strcmp(how, "check")) {
        if (!holds(AT "log", "later") && !holds(AT "log", "")) return puts("order: the contents are not there"), 21;
        const int renamed = holds(AT "new", "one") && access(AT "old", F_OK) && errno == ENOENT;
        const int replaced = holds(AT "list", "second") && access(AT "list.tmp", F_OK) && errno == ENOENT;
        const int linked = holds(AT "link", "two"), removed = access(AT "gone", F_OK) && errno == ENOENT;
        printf("order restart renamed=%d replaced=%d linked=%d removed=%d\n", renamed, replaced, linked, removed);
        return 0;
    }
    if (!strcmp(how, "bench")) {
        const int log = open(AT "log", O_CREAT | O_RDWR, 0600);
        const uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC);
        for (int i = 0; i < 2000; ++i)
            if (put(AT "list.tmp", "again") || rename(AT "list.tmp", AT "list") || pwrite(log, "x", 1, i) != 1) return 31;
        printf("order 2000 elapsed_us=%llu\n", (clock_gettime_nsec_np(CLOCK_MONOTONIC) - start) / 1000);
        return 0;
    }
    if (put(AT "old", "one") || put(AT "target", "two") || put(AT "gone", "three") || put(AT "list", "first") || put(AT "list.tmp", "second") ||
        put(AT "log", "early")) return 1;
    const int log = open(AT "log", O_RDWR);
    if (log < 0) return 2;
    if (rename(AT "old", AT "new") || rename(AT "list.tmp", AT "list") || link(AT "target", AT "link") || unlink(AT "gone")) return 3;
    // One way to write each time, and no close: that would save everything.
    struct iovec parts[] = {{"la", 2}, {"ter", 3}};
    struct aiocb job = {.aio_fildes = log, .aio_buf = "later", .aio_nbytes = 5};
    const struct aiocb* jobs[] = {&job};
    if (!strcmp(how, "truncate")) {
        if (ftruncate(log, 0)) return 4;
        puts("order live check");
        fflush(stdout);
        sleep(30);
        return 15;
    }
    if (!strcmp(how, "write") ? write(log, "later", 5) != 5 : !strcmp(how, "pwrite") ? pwrite(log, "later", 5, 0) != 5 :
        !strcmp(how, "writev") ? writev(log, parts, 2) != 5 : aio_write(&job) || aio_suspend(jobs, 1, NULL) || aio_return(&job) != 5) return 5;
    puts("order live check");
    fflush(stdout);
    sleep(30);
    return 15;
}
