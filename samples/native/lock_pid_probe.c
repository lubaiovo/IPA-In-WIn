#include "bsd_probe.h"
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

int main(void) {
    const char *path = "/private/var/tmp/lock-pid";
    int a = open(path, O_CREAT | O_EXCL | O_RDWR, 0600), b = open(path, O_RDWR);
    CHECK(a >= 0 && b >= 0);
    struct flock set = {1, 3, 0, F_WRLCK, SEEK_SET};
    CHECK(!fcntl(a, F_SETLK, &set));
    struct flock q = {0, 0, getpid() + 1, F_WRLCK, SEEK_SET};
    CHECK(!fcntl(b, 94, &q) && q.l_type == F_UNLCK);
    q = (struct flock){0, 0, getpid(), F_RDLCK, SEEK_SET};
    CHECK(!fcntl(b, 94, &q) && q.l_type == F_WRLCK && q.l_start == 1 && q.l_len == 3 && q.l_pid == getpid());
    CHECK(!fcntl(b, 66, &q) && q.l_type == F_UNLCK);
    set.l_type = F_UNLCK;
    CHECK(!fcntl(a, F_SETLK, &set) && !flock(a, LOCK_EX | LOCK_NB));
    q = (struct flock){0, 0, getpid() + 1, F_WRLCK, SEEK_SET};
    CHECK(!fcntl(b, 66, &q) && q.l_type == F_WRLCK && q.l_pid == -1);
    CHECK(!close(a) && !close(b) && !unlink(path));
    puts("lock pid queries verified");
    return 0;
}
