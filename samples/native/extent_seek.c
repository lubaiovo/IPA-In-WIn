#include "bsd_probe.h"
#include <fcntl.h>
#include <unistd.h>

int main(void) {
    const char *path = "/private/var/tmp/seek-extents";
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0 && write(fd, "ab", 2) == 2);
    CHECK(lseek(fd, 0, 3) == -1 && errno == ENOTSUP);
    CHECK(lseek(fd, 0, 4) == -1 && errno == ENOTSUP);
    CHECK(lseek(fd, INT64_MAX, SEEK_CUR) == -1 && errno == EOVERFLOW);
    CHECK(lseek(fd, -3, SEEK_CUR) == -1 && errno == EINVAL);
    CHECK(lseek(fd, 0, SEEK_CUR) == 2 && !close(fd) && !unlink(path));
    fd = open("/dev/null", O_RDONLY);
    CHECK(fd >= 0 && lseek(fd, 0, 4) == -1 && errno == ENODEV && !close(fd));
    int p[2];
    CHECK(!pipe(p) && lseek(p[0], 0, 3) == -1 && errno == ESPIPE);
    CHECK(!close(p[0]) && !close(p[1]));
    puts("extent seek verified");
    return 0;
}
