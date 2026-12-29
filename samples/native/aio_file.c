// xnu-10002.81.5 bsd/kern/kern_aio.c and bsd/sys/aio.h.
#include <aio.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <unistd.h>
#define CHECK(x) do { if (!(x)) { printf("aio line %d errno %d\n", __LINE__, errno); return 1; } } while (0)

static int ready(struct aiocb *cb) {
    const struct aiocb *list[] = {NULL, cb};
    struct timespec ts = {2, 0};
    return !aio_suspend(list, 2, &ts) && aio_error(cb) == 0;
}

int main(void) {
    _Static_assert(sizeof(struct aiocb) == 80, "arm64 aiocb");
    char path[] = "/var/tmp/async-file-XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0 && lseek(fd, 2, SEEK_SET) == 2);
    int kq = kqueue();
    struct kevent event;
    EV_SET(&event, fd, EVFILT_VNODE, EV_ADD | EV_CLEAR, NOTE_WRITE | NOTE_EXTEND, 0, NULL);
    CHECK(kq >= 0 && !kevent(kq, &event, 1, NULL, 0, NULL));
    char input[] = "abcdefgh", out[12] = {0};
    struct aiocb cb = {.aio_fildes=fd, .aio_offset=4, .aio_buf=input, .aio_nbytes=8};
    CHECK(aio_error(&cb) == -1 && errno == EINVAL);
    CHECK(!aio_write(&cb));
    CHECK(aio_write(&cb) == -1 && errno == EAGAIN);
    CHECK(ready(&cb) && aio_cancel(fd, &cb) == AIO_ALLDONE);
    CHECK(aio_return(&cb) == 8 && lseek(fd, 0, SEEK_CUR) == 2);
    CHECK(aio_return(&cb) == -1 && errno == EINVAL);
    struct timespec now = {0};
    CHECK(kevent(kq, NULL, 0, &event, 1, &now) == 1 &&
          (event.fflags & (NOTE_WRITE | NOTE_EXTEND)) == (NOTE_WRITE | NOTE_EXTEND));
    cb.aio_buf = out;
    cb.aio_nbytes = 12;
    CHECK(!aio_read(&cb) && ready(&cb) && aio_return(&cb) == 8);
    CHECK(!memcmp(out, input, 8) && lseek(fd, 0, SEEK_CUR) == 2);
    CHECK(!aio_fsync(O_SYNC, &cb) && ready(&cb) && !aio_return(&cb));
    CHECK(aio_fsync(123, &cb) == -1 && errno == EINVAL);
    cb.aio_offset = -1;
    CHECK(aio_read(&cb) == -1 && errno == EAGAIN);
    cb.aio_offset = 0;
    cb.aio_buf = (void *)(uintptr_t)1;
    CHECK(!aio_read(&cb));
    const struct aiocb *one[] = {&cb};
    struct timespec ts = {2, 0};
    CHECK(!aio_suspend(one, 1, &ts) && aio_error(&cb) == EFAULT && !aio_return(&cb));
    cb.aio_buf = input;
    cb.aio_nbytes = 1;
    struct aiocb many[9];
    for (int i = 0; i < 8; ++i) {
        many[i] = cb;
        many[i].aio_offset = i;
        many[i].aio_buf = &input[i];
        CHECK(!aio_write(&many[i]));
    }
    many[8] = cb;
    CHECK(aio_write(&many[8]) == -1 && errno == EAGAIN);
    CHECK(aio_suspend(one, 1, &now) == -1 && errno == EAGAIN);
    for (int i=0; i<8; ++i) CHECK(ready(&many[i]) && aio_return(&many[i]) == 1);
    CHECK(pread(fd, out, 8, 0) == 8 && !memcmp(input, out, 8));
    CHECK(!fcntl(fd, F_SETFL, O_APPEND));
    CHECK(!aio_write(&cb) && ready(&cb) && aio_return(&cb) == 1);
    CHECK(lseek(fd, 0, SEEK_CUR) == 13 && pread(fd, out, 1, 12) == 1 && out[0] == 'a');
    CHECK(!aio_write(&cb) && !close(fd));
    int readfd = open(path, O_RDONLY);
    CHECK(readfd == fd);
    int status = aio_error(&cb);
    CHECK((!status && aio_return(&cb) == 1) || (status == ECANCELED && aio_return(&cb) == -1));
    CHECK(aio_write(&cb) == -1 && errno == EAGAIN);
    CHECK(!close(readfd) && !close(kq) && !unlink(path));
    puts("aio positional, append, suspend, return, fsync, limits, close and vnode verified");
    return 0;
}
