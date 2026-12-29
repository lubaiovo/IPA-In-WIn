// xnu-10002.81.5 kern_guarded.c, sys_generic.c preparefilewrite and sys_socket.c soo_write.
#include "bsd_probe.h"
#include <arpa/inet.h>
#include <fcntl.h>
#include <pthread.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

static uint64_t key = 21, wrong = 23;
#define KEY ((uintptr_t)&key)
#define WRONG ((uintptr_t)&wrong)

static int exercise(int domain, int type, const char *action) {
    int s[2];
    if (domain == AF_LOCAL) {
        CHECK(!socketpair(domain, type, 0, s));
    } else {
        struct sockaddr_in loop = {.sin_len = sizeof(loop), .sin_family = AF_INET,
                                   .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
        socklen_t n = sizeof(loop);
        int server = socket(domain, type, 0);
        CHECK(server >= 0 && !bind(server, (struct sockaddr *)&loop, n));
        CHECK(!getsockname(server, (struct sockaddr *)&loop, &n));
        if (type == SOCK_STREAM) CHECK(!listen(server, 1));
        s[0] = socket(domain, type, 0);
        CHECK(s[0] >= 0 && !probe_call(444, s[0], 0, 0, KEY, 18, 0, 0));
        CHECK(probe_call(485, s[0], KEY, 0, 1, 0, 0, 0) ==
              (type == SOCK_STREAM ? -ENOTCONN : -EDESTADDRREQ));
        int flags = 0;
        CHECK(!probe_call(444, s[0], KEY, 18, 0, 0, (uintptr_t)&flags, 0));
        CHECK(!connect(s[0], (struct sockaddr *)&loop, n));
        s[1] = type == SOCK_STREAM ? accept(server, NULL, NULL) : server;
        CHECK(s[1] >= 0);
        if (type == SOCK_STREAM) CHECK(!close(server));
    }
    int fd = s[0], old = 0;
    CHECK(probe_call(442, fd, KEY, 0, 0, 0, 0, 0) == -EINVAL);
    CHECK(!probe_call(444, fd, 0, 0, KEY, 19, (uintptr_t)&old, 0) && old == 0);
    CHECK(probe_call(444, fd, WRONG, 19, WRONG, 2, (uintptr_t)&old, 0) == -EPERM && old == 3);
    struct iovec v[] = {{"a", 1}, {NULL, 0}, {"bc", 2}}, bad = {NULL, 1};
    CHECK(probe_call(487, fd, 0, 0, 0, 0, 0, 0) == -EFAULT);
    CHECK(probe_call(487, fd, WRONG, 0, 1025, 0, 0, 0) == -EINVAL);
    CHECK(probe_call(487, fd, WRONG, 0, 1, 0, 0, 0) == -EFAULT);
    CHECK(probe_call(487, fd, WRONG, (uintptr_t)&bad, 1, 0, 0, 0) == -EPERM);
    CHECK(probe_call(485, fd, WRONG, 0, 1ULL << 31, 0, 0, 0) == -EINVAL);
    CHECK(probe_call(485, fd, WRONG, 0, 1, 0, 0, 0) == -EPERM);
    CHECK(probe_call(486, fd, WRONG, 0, 1, -1, 0, 0) == -EPERM);
    CHECK(probe_call(486, fd, KEY, 0, 1, -1, 0, 0) == -ESPIPE);
    if (action) {
        if (!strcmp(action, "local")) writev(fd, &bad, 1);
        if (!strcmp(action, "inet")) probe_call(412, fd, (uintptr_t)v, 3, 0, 0, 0, 0);
        if (!strcmp(action, "write")) write(fd, "x", 1);
        if (!strcmp(action, "close")) close(fd);
        if (!strcmp(action, "dup")) dup(fd);
        if (!strcmp(action, "clear")) fcntl(fd, F_SETFD, 0);
        return 2;
    }
    struct iovec huge = {NULL, UINT64_MAX};
    CHECK(probe_call(487, fd, WRONG, (uintptr_t)&huge, 1, 0, 0, 0) == -EPERM);
    CHECK(probe_call(487, fd, KEY, (uintptr_t)&huge, 1, 0, 0, 0) == -EINVAL);
    if (type == SOCK_DGRAM) {
        huge.iov_len = 1024 * 1024;
        CHECK(probe_call(487, fd, KEY, (uintptr_t)&huge, 1, 0, 0, 0) == -EMSGSIZE);
    }
    CHECK(probe_call(487, fd, KEY, (uintptr_t)&bad, 1, 0, 0, 0) == -EFAULT);
    CHECK(probe_call(487, fd, KEY, (uintptr_t)v, 3, 0, 0, 0) == 3);
    char buf[8];
    CHECK(recv(s[1], buf, type == SOCK_STREAM ? 3 : sizeof(buf), MSG_WAITALL) == 3 && !memcmp(buf, "abc", 3));
    CHECK(probe_call(121, fd, 0, 1, 0, 0, 0, 0) == -EFAULT);
    CHECK(probe_call(412, fd, 0, 0, 0, 0, 0, 0) == -EINVAL);
    CHECK(probe_call(485, fd, KEY, (uintptr_t)"d", 1, 0, 0, 0) == 1);
    CHECK(read(s[1], buf, 1) == 1 && *buf == 'd');
    // sendto/sendmsg use file_socket, not preparefilewrite.
    CHECK(send(fd, "e", 1, 0) == 1 && read(s[1], buf, 1) == 1 && *buf == 'e');
    CHECK(!probe_call(444, fd, KEY, 19, WRONG, 2, 0, 0));
    CHECK(probe_call(442, fd, KEY, 0, 0, 0, 0, 0) == -EPERM);
    CHECK(writev(fd, v, 3) == 3 && recv(s[1], buf, 3, MSG_WAITALL) == 3 && !memcmp(buf, "abc", 3));
    // sosendcheck precedes uiomove, even for a small, invalid payload.
    CHECK(!probe_call(444, fd, WRONG, 2, KEY, 19, 0, 0));
    int one = 1;
    CHECK(!setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)));
    CHECK(!shutdown(fd, SHUT_WR));
    CHECK(probe_call(485, fd, WRONG, 0, 1, 0, 0, 0) == -EPERM);
    CHECK(probe_call(485, fd, KEY, 0, 1, 0, 0, 0) == -EPIPE);
    CHECK(probe_call(487, fd, KEY, (uintptr_t)&bad, 1, 0, 0, 0) == -EPIPE);
    CHECK(!probe_call(442, fd, KEY, 0, 0, 0, 0, 0) && !close(s[1]));
    return 0;
}

// The first byte proves the writer has entered the transport. The second
// must never reach a replacement fileproc (kern_descrip.c fileproc_drain).
static void *blocked_writer(void *p) {
    struct iovec v[] = {{"a", 1}, {"b", 1}};
    return (void *)probe_call(487, *(int *)p, KEY, (uintptr_t)v, 2, 0, 0, 0);
}

static int reuse(void) {
    int s[2], other[2], one = 1;
    CHECK(!socketpair(AF_LOCAL, SOCK_STREAM, 0, s) && !socketpair(AF_LOCAL, SOCK_STREAM, 0, other));
    CHECK(!setsockopt(s[0], SOL_SOCKET, SO_SNDBUF, &one, sizeof(one)));
    CHECK(!probe_call(444, s[0], 0, 0, KEY, 18, 0, 0));
    pthread_t writer;
    void *result;
    char b;
    CHECK(!pthread_create(&writer, NULL, blocked_writer, s));
    CHECK(recv(s[1], &b, 1, MSG_PEEK) == 1 && b == 'a');
    CHECK(dup2(other[0], s[0]) == s[0]);
    CHECK(!pthread_join(writer, &result) && (intptr_t)result == -EBADF);
    CHECK(read(s[1], &b, 1) == 1 && b == 'a' && !read(s[1], &b, 1));
    CHECK(write(s[0], "c", 1) == 1 && read(other[1], &b, 1) == 1 && b == 'c');
    CHECK(!close(s[0]) && !close(s[1]) && !close(other[0]) && !close(other[1]));
    return 0;
}

// uipc_socket.c sosend copies only min(resid, space) before rechecking
// admission. The inaccessible second byte cannot fault a short write.
static int short_write(void) {
    int s[2], one = 1;
    CHECK(!socketpair(AF_LOCAL, SOCK_STREAM, 0, s));
    CHECK(!setsockopt(s[0], SOL_SOCKET, SO_SNDBUF, &one, sizeof(one)));
    CHECK(!fcntl(s[0], F_SETFL, O_NONBLOCK));
    CHECK(!probe_call(444, s[0], 0, 0, KEY, 18, 0, 0));
    struct iovec v[] = {{"a", 1}, {NULL, 1}};
    CHECK(probe_call(487, s[0], KEY, (uintptr_t)v, 2, 0, 0, 0) == 1);
    CHECK(probe_call(485, s[0], KEY, 0, 1, 0, 0, 0) == -EWOULDBLOCK);
    char b;
    CHECK(read(s[1], &b, 1) == 1 && b == 'a');
    CHECK(probe_call(485, s[0], KEY, 0, 1, 0, 0, 0) == -EFAULT);
    CHECK(!close(s[0]) && !close(s[1]));
    return 0;
}

int main(int argc, char **argv) {
    if (argc > 1) return exercise(!strcmp(argv[1], "inet") ? AF_INET : AF_LOCAL, SOCK_STREAM, argv[1]);
    CHECK(!exercise(AF_LOCAL, SOCK_STREAM, NULL) && !exercise(AF_LOCAL, SOCK_DGRAM, NULL));
    CHECK(!exercise(AF_INET, SOCK_STREAM, NULL) && !exercise(AF_INET, SOCK_DGRAM, NULL));
    int p[2];
    CHECK(!pipe(p) && !probe_call(444, p[0], 0, 0, KEY, 18, 0, 0));
    CHECK(probe_call(486, p[0], WRONG, 0, 1, 0, 0, 0) == -EPERM);
    CHECK(probe_call(486, p[0], KEY, 0, 1, 0, 0, 0) == -EBADF);
    CHECK(write(p[0], "x", 1) == -1 && errno == EBADF);
    CHECK(!close(p[0]) && !close(p[1]));
    CHECK(!reuse());
    CHECK(!short_write());
    puts("guarded sockets: local TCP UDP stream and datagram verified");
    return 0;
}
