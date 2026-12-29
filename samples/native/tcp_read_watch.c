// XNU 10002.81.5 kern_event.c knote_fdclose and uipc_socket.c
// filt_soread_common. A TCP connection survives dup2 through its other
// aliases. A read registration on the overwritten fileproc does not.
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "tcp watch line=%d errno=%d %s\n", __LINE__, errno, #x); return 1; } } while (0)
static const struct timespec now = {0}, limit = {3, 0};
static int watch(int q, int fd, int64_t low, long tag) {
    struct kevent ev;
    EV_SET(&ev, fd, EVFILT_READ, EV_ADD, NOTE_LOWAT, low, (void *)tag);
    return kevent(q, &ev, 1, NULL, 0, NULL);
}
static int set(int fd, int option, int value) {
    return setsockopt(fd, SOL_SOCKET, option, &value, sizeof(value));
}
static int queued(int fd, int expected) {
    for (int i=0; i<200; ++i) {
        int n = -1;
        if (ioctl(fd, FIONREAD, &n)) return 0;
        if (n == expected) return 1;
        usleep(5000);
    }
    return 0;
}
static void *lower(void *ptr) {
    usleep(30000);
    return (void *)(long)set(*(int *)ptr, SO_RCVLOWAT, 1);
}
int main(void) {
    struct sockaddr_in addr = {.sin_len=16, .sin_family=AF_INET, .sin_addr.s_addr=htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof(addr);
    struct kevent ev;
    int q = kqueue(), listener = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(q >= 0 && listener >= 0 && !bind(listener, (struct sockaddr *)&addr, len));
    CHECK(!getsockname(listener, (struct sockaddr *)&addr, &len));
    CHECK(!set(listener, SO_RCVBUF, 64) && !set(listener, SO_RCVLOWAT, 48));
    CHECK(!watch(q, listener, INT64_MAX, 7) && !listen(listener, 4));
    int peer[2], reader[2];
    for (int i=0; i<2; ++i) {
        peer[i] = socket(AF_INET, SOCK_STREAM, 0);
        CHECK(peer[i] >= 0 && !connect(peer[i], (struct sockaddr *)&addr, len));
        CHECK(kevent(q, NULL, 0, &ev, 1, &limit) == 1 && ev.ident == listener &&
              ev.data == 1 && ev.udata == (void *)7);
        reader[i] = accept(listener, NULL, NULL);
        CHECK(reader[i] >= 0 && !kevent(q, NULL, 0, &ev, 1, &now));
    }
    CHECK(!close(listener));
    int fd = reader[0], alias = dup(fd);
    CHECK(alias >= 0 && !watch(q, fd, 1, 11));
    CHECK(send(peer[0], "AB", 2, 0) == 2 && queued(alias, 2));
    CHECK(kevent(q, NULL, 0, &ev, 1, &now) == 1 && ev.data == 2 && ev.ident == fd);
    CHECK(!set(alias, SO_RCVLOWAT, 3) && !kevent(q, NULL, 0, &ev, 1, &now));
    CHECK(set(alias, SO_RCVLOWAT, 0) == -1 && errno == EINVAL);
    CHECK(!kevent(q, NULL, 0, &ev, 1, &now));
    pthread_t t;
    CHECK(!pthread_create(&t, NULL, lower, &alias));
    uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    CHECK(kevent(q, NULL, 0, &ev, 1, &limit) == 1 && ev.data == 2 && ev.udata == (void *)11);
    CHECK(clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - start < 2500000000ULL);
    void *result;
    CHECK(!pthread_join(t, &result) && !result);
    CHECK(!watch(q, fd, INT64_MAX, 12) && !kevent(q, NULL, 0, &ev, 1, &now));
    CHECK(!set(alias, SO_RCVBUF, 2));
    CHECK(kevent(q, NULL, 0, &ev, 1, &now) == 1 && ev.data == 2 && ev.udata == (void *)12);
    CHECK(!set(alias, SO_RCVBUF, 64) && !kevent(q, NULL, 0, &ev, 1, &now));
    CHECK(!watch(q, fd, 1, 13) && !fcntl(alias, F_SETFL, O_NONBLOCK));
    CHECK((fcntl(fd, F_GETFL) & O_NONBLOCK) != 0);
    CHECK(send(peer[1], "Z", 1, 0) == 1 && queued(reader[1], 1));
    for (int i=0; i<128; ++i) {
        int next = i % 3 ? alias : reader[1];
        CHECK(dup2(next, fd) == fd && !kevent(q, NULL, 0, &ev, 1, &now));
        CHECK(!watch(q, fd, 1, i + 20));
        CHECK(kevent(q, NULL, 0, &ev, 1, &now) == 1 && ev.ident == fd &&
              ev.data == (next == alias ? 2 : 1) && ev.udata == (void *)(long)(i + 20));
    }
    CHECK(!close(fd) && !kevent(q, NULL, 0, &ev, 1, &now));
    CHECK(!watch(q, alias, 1, 200) && !close(alias) && !kevent(q, NULL, 0, &ev, 1, &now));
    CHECK(!close(reader[1]) && !close(peer[0]) && !close(peer[1]) && !close(q));
    puts("TCP watch listener, alias thresholds, wake, resize, dup2=128 and close verified");
    return 0;
}
