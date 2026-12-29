#include "bsd_probe.h"
#include <fcntl.h>
#include <sys/event.h>
#include <unistd.h>

int main(void) {
    uint64_t key = 0, other = 12;
    CHECK(probe_call(443, 0, 1, 0, 0, 0, 0, 0) == -EINVAL);
    CHECK(probe_call(443, 0, 3, 0, 0, 0, 0, 0) == -EFAULT);
    CHECK(probe_call(443, (uintptr_t)&key, 3, 0, 0, 0, 0, 0) == -EINVAL);
    key = 77;
    int fd = probe_call(443, (uintptr_t)&key, 3, 0, 0, 0, 0, 0);
    CHECK(fd >= 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC);
    CHECK(probe_call(442, fd, (uintptr_t)&other, 0, 0, 0, 0, 0) == -EPERM);
    CHECK(probe_call(442, fd, 0, 0, 0, 0, 0, 0) == -EFAULT);
    CHECK(probe_call(486, fd, (uintptr_t)&other, 0, 1, 0, 0, 0) == -EPERM);
    CHECK(probe_call(486, fd, (uintptr_t)&key, 0, 1, 0, 0, 0) == -ESPIPE);
    CHECK(probe_call(485, fd, (uintptr_t)&key, 0, 1, 0, 0, 0) == -ENXIO);
    int flags = 0;
    CHECK(!probe_call(444, fd, (uintptr_t)&key, 3, (uintptr_t)&other, 18, (uintptr_t)&flags, 0) && flags == 3);
    flags = 2;
    CHECK(!probe_call(444, fd, (uintptr_t)&other, 18, (uintptr_t)&key, 3, (uintptr_t)&flags, 0) && flags == 1);
    struct kevent change, event;
    struct timespec zero = {0};
    EV_SET(&change, 25, EVFILT_USER, EV_ADD | EV_CLEAR, NOTE_TRIGGER, 0, NULL);
    CHECK(kevent(fd, &change, 1, &event, 1, &zero) == 1 && event.ident == 25 && !(event.flags & EV_ERROR));
    CHECK(!probe_call(442, fd, (uintptr_t)&key, 0, 0, 0, 0, 0));
    CHECK(fcntl(fd, F_GETFD) == -1 && errno == EBADF);
    puts("guarded queue verified");
    return 0;
}
