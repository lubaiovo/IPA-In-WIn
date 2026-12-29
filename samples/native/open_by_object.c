#include "bsd_probe.h"
#include <fcntl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

// Run ad hoc or with the private open-by-id entitlement.
int main(void) {
    const char *path = "/private/var/tmp/open-by-object";
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    struct stat st;
    struct statfs fs;
    CHECK(fd >= 0 && !fstat(fd, &st) && !fstatfs(fd, &fs) && write(fd, "q", 1) == 1);
    int result = probe_call(479, (uintptr_t)&fs.f_fsid, (uintptr_t)&st.st_ino, O_RDONLY, 0, 0, 0, 0);
    if (result == -EPERM) {
        CHECK(probe_call(479, 0, 0, 0, 0, 0, 0, 0) == -EPERM);
        puts("open by id denied before copyin");
    } else {
        char ch;
        CHECK(result >= 0 && read(result, &ch, 1) == 1 && ch == 'q' && !close(result));
        CHECK(probe_call(479, 0, 0, 0, 0, 0, 0, 0) == -EFAULT);
        puts("entitled open by id verified");
    }
    CHECK(!close(fd) && !unlink(path));
    return 0;
}
