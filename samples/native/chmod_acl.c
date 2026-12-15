// XNU kauth.h KAUTH_FILESEC_SIZE, vfs_syscalls.c chmod_extended_init,
// kpi_vfs.c vnode_setattr on a mount without extended security.
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

int main(void) {
    const char *path = "/var/tmp/acl-probe";
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0) return 1;
    uint32_t sec[17] = {0x012cc16d, [9] = 1, [15] = 1, [16] = 2};
    if (syscall(282, path, -101, -101, -1, sec) != -1 || errno != ENOTSUP ||
        syscall(283, fd, -101, -101, 0777, sec) != -1 || errno != ENOTSUP) return 2;
    struct stat st;
    if (fstat(fd, &st) || (st.st_mode & 0777) != 0600) return 3;
    if (syscall(282, "/var/tmp/no-such-probe", -101, -101, -1, sec) != -1 || errno != ENOENT ||
        syscall(283, -1, -101, -101, -1, sec) != -1 || errno != EBADF) return 4;
    sec[9] = 129;
    if (syscall(283, -1, -101, -101, -1, sec) != -1 || errno != EINVAL ||
        syscall(282, path, -101, -101, -1, (void *)2) != -1 || errno != EFAULT) return 5;
    if (close(fd) || unlink(path)) return 6;
    puts("ACL: copyin, lookup, ENOTSUP and unchanged mode");
    return 0;
}
