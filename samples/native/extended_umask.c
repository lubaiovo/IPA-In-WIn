#include "bsd_probe.h"
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void) {
    mode_t old = umask(022);
    CHECK(probe_call(278, 010077, 1, 0, 0, 0, 0, 0) == 022);
    const char *path = "/private/var/tmp/extended-umask";
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0666);
    struct stat st;
    CHECK(fd >= 0 && !fstat(fd, &st) && (st.st_mode & 0777) == 0600);
    CHECK(umask(old) == 077 && !close(fd) && !unlink(path));
    puts("extended umask verified");
    return 0;
}
