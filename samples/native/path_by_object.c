#include "bsd_probe.h"
#include <fcntl.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void) {
    const char *path = "/private/var/tmp/path-by-object";
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    struct stat st;
    struct statfs fs;
    CHECK(fd >= 0 && !fstat(fd, &st) && !fstatfs(fd, &fs));
    CHECK(st.st_ino != 2);
    uintptr_t id = (uintptr_t)&fs.f_fsid;
    char dst[1024];
    CHECK(probe_call(217, 0, 0, 0, 0, 1, 0, 0) == -EINVAL);
    CHECK(probe_call(217, 0, 0, 0, 0, 0, 0, 0) == -EFAULT);
    CHECK(probe_call(217, (uintptr_t)dst, 1, id, st.st_ino, 0, 0, 0) == -ENOSPC);
    CHECK(probe_call(217, (uintptr_t)dst, sizeof dst, id, st.st_ino, 0x280, 0, 0) == (int64_t)strlen(path) + 1);
    CHECK(!strcmp(dst, path));
    struct statfs root;
    CHECK(!statfs("/", &root));
    CHECK(probe_call(217, (uintptr_t)dst, sizeof dst, (uintptr_t)&root.f_fsid,
                     st.st_ino, 0, 0, 0) == -ENOENT);
    CHECK(probe_call(217, (uintptr_t)dst, sizeof dst, id, 2, 0x200, 0, 0) > 0);
    CHECK(!strcmp(dst, fs.f_mntonname));
    CHECK(!close(fd) && !unlink(path));
    puts("extended object path verified");
    return 0;
}
