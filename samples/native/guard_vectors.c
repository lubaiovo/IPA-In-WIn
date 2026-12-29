#include "bsd_probe.h"
#include <fcntl.h>
#include <string.h>
#include <sys/uio.h>
#include <unistd.h>

int main(void) {
    const char *path = "/private/var/tmp/guard-vectors";
    uint64_t key = 77, other = 78;
    int fd = probe_call(441, (uintptr_t)path, (uintptr_t)&key, 19, O_CREAT | O_TRUNC | O_RDWR | O_CLOEXEC, 0600, 0, 0);
    CHECK(fd >= 0);
    struct iovec v[] = {{"ab", 2}, {"c", 1}};
    CHECK(probe_call(487, fd, 0, 0, 0, 0, 0, 0) == -EFAULT);
    CHECK(probe_call(487, fd, (uintptr_t)&other, 0, 0, 0, 0, 0) == -EINVAL);
    CHECK(probe_call(487, fd, (uintptr_t)&other, 0, 2, 0, 0, 0) == -EFAULT);
    CHECK(probe_call(487, fd, (uintptr_t)&other, (uintptr_t)v, 2, 0, 0, 0) == -EPERM);
    CHECK(probe_call(487, fd, (uintptr_t)&key, (uintptr_t)v, 2, 0, 0, 0) == 3);
    char dst[3];
    CHECK(lseek(fd, 0, SEEK_CUR) == 3 && pread(fd, dst, 3, 0) == 3 && !memcmp(dst, "abc", 3));
    CHECK(!probe_call(442, fd, (uintptr_t)&key, 0, 0, 0, 0, 0) && !unlink(path));
    puts("guarded vectors verified");
    return 0;
}
