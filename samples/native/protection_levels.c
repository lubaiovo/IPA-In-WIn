#include "bsd_probe.h"
#include <fcntl.h>
#include <unistd.h>

int main(void) {
    int dir = open("/private/var/tmp", O_RDONLY | O_DIRECTORY);
    int dev = open("/dev/null", O_RDONLY), p[2];
    CHECK(dir >= 0 && dev >= 0 && !pipe(p));
    for (int cmd = 77; cmd <= 79; cmd += 2) {
        CHECK(fcntl(dir, cmd, 0) == -1 && errno == ENOTSUP);
        CHECK(fcntl(dev, cmd, 0) == -1 && errno == ENODEV);
        CHECK(fcntl(p[0], cmd, 0) == -1 && errno == EBADF);
    }
    CHECK(!close(dir) && !close(dev) && !close(p[0]) && !close(p[1]));
    puts("protection level queries verified");
    return 0;
}
