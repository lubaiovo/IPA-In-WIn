#include "bsd_probe.h"
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void) {
    const uintptr_t path = (uintptr_t)"/private/var/tmp/guard-protected";
    uint64_t key = 37;
    const int flags = O_CREAT | O_RDWR | O_CLOEXEC;
    CHECK(probe_call(484, path, 0, 3, O_RDWR, 0, 0, 0600) == -EINVAL);
    CHECK(probe_call(484, path, 0, 3, flags, 0, 0, 0600) == -EFAULT);
    CHECK(probe_call(484, path, (uintptr_t)&key, 3, flags, 0, 1, 0600) == -EINVAL);
    int fd = probe_call(484, path, (uintptr_t)&key, 3, flags | O_EXCL, 3, 0, 06700);
    struct stat st;
    CHECK(fd >= 0 && fstat(fd, &st) == 0 && (st.st_mode & 07777) == 0700);
    CHECK(write(fd, "x", 1) == 1 && !probe_call(442, fd, (uintptr_t)&key, 0, 0, 0, 0, 0));
    CHECK(probe_call(484, path, (uintptr_t)&key, 3, O_CLOEXEC, 0, 2, 0) == -EPERM);
    fd = probe_call(216, path, O_RDONLY, 0, 1, 0, 0, 0);
    char data;
    CHECK(fd >= 0 && fcntl(fd, F_GETFL) == 0x02000000 && read(fd, &data, 1) == 1 && data == 'x');
    CHECK(!close(fd) && !unlink((const char *)path));
    puts("guarded protected open verified");
    return 0;
}
