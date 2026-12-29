#include "bsd_probe.h"
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void) {
    int dir = open("/private/var/tmp", O_RDONLY | O_DIRECTORY);
    const uintptr_t path = (uintptr_t)"protected-relative";
    CHECK(dir >= 0);
    CHECK(probe_call(218, dir, path, O_CREAT, 0, 4, 0600, dir) == -EINVAL);
    CHECK(probe_call(218, dir, path, O_RDONLY, 0, 4, 0, -9) == -EBADF);
    CHECK(probe_call(218, dir, path, O_RDONLY, 0, 4, 0, dir) == -ENOENT);
    int fd = probe_call(218, dir, path, O_CREAT | O_EXCL | O_RDWR, 3, 0, 0600, -1);
    struct stat st;
    CHECK(fd >= 0 && !fstat(fd, &st) && (st.st_mode & 07777) == 0600);
    CHECK(probe_call(218, fd, path, O_RDONLY, 0, 0, 0, -1) == -ENOTDIR);
    CHECK(probe_call(218, dir, path, O_RDONLY, 0, 4, 0, dir) == -ENOTSUP);
    CHECK(probe_call(218, dir, path, O_RDONLY, 0, 2, 0, -1) == -EPERM);
    CHECK(!close(fd) && !unlinkat(dir, (const char *)path, 0) && !close(dir));
    puts("relative protected open verified");
    return 0;
}
