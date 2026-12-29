// Sandbox 21D61 call 261. Even a development signature claiming the
// class must not let an App create, overwrite or remove the protected xattr.
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

int main(void) {
    char path[] = "/tmp/storage.XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) return 1;
    unlink(path);
    char large[128];
    memset(large, 'a', sizeof large);
    struct { int64_t fd; const char *name; } args = { -1, NULL };
    if (syscall(381, "Sandbox", 261, NULL) != -1 || errno != EFAULT) return 2;
    if (syscall(381, "Sandbox", 261, &args) != -1 || errno != EFAULT) return 3;
    args.name = large;
    if (syscall(381, "Sandbox", 261, &args) != -1 || errno != ENAMETOOLONG) return 4;
    args.name = "TestStorage";
    if (syscall(381, "Sandbox", 261, &args) != -1 || errno != EPERM) return 5;
    args.fd = fd;
    if (syscall(381, "Sandbox", 261, &args) != -1 || errno != EPERM) return 6;
    if (fsetxattr(fd, "com.apple.rootless", args.name, strlen(args.name), 0, 0) != -1 || errno != EPERM) return 7;
    if (fremovexattr(fd, "com.apple.rootless", 0) != -1 || errno != EPERM) return 8;
    if (fchflags(fd, 0x80) != -1 || errno != EPERM) return 9;
    if (fgetxattr(fd, "com.apple.rootless", NULL, 0, 0, 0) != -1 || errno != ENOATTR) return 10;
    close(fd);
    puts("storage class denied");
    return 0;
}
