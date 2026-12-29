// Hold a loopback TCP port without listening. XNU soreceive(MSG_PEEK)
// leaves the failed nonblocking connect's so_error for getsockopt.
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <unistd.h>

int main(void) {
    int held = socket(AF_INET, SOCK_STREAM, 0), fd = socket(AF_INET, SOCK_STREAM, 0), q = kqueue();
    struct sockaddr_in addr = {.sin_len=16, .sin_family=AF_INET, .sin_addr.s_addr=htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof addr;
    if (held < 0 || fd < 0 || q < 0 || bind(held, (struct sockaddr *)&addr, len) ||
        getsockname(held, (struct sockaddr *)&addr, &len) || fcntl(fd, F_SETFL, O_NONBLOCK)) return 1;
    if (connect(fd, (struct sockaddr *)&addr, len) != -1 || errno != EINPROGRESS) return 2;
    struct kevent ev;
    const struct timespec limit = {5, 0};
    EV_SET(&ev, fd, EVFILT_WRITE, EV_ADD | EV_ONESHOT, 0, 0, NULL);
    if (kevent(q, &ev, 1, &ev, 1, &limit) != 1 || !(ev.flags & EV_EOF) || ev.fflags != ECONNREFUSED) return 3;
    char byte;
    int error;
    len = sizeof error;
    if (recv(fd, &byte, 1, MSG_PEEK) != -1 || errno != ECONNREFUSED) return 4;
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) || error != ECONNREFUSED) return 5;
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) || error || recv(fd, &byte, 1, 0)) return 6;
    if (close(held) || close(fd) || close(q)) return 7;
    puts("connect refusal, peek and one-shot SO_ERROR verified");
    return 0;
}
