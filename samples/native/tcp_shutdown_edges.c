// xnu-10002.81.5 uipc_socket.c soshutdownlock_final and filt_soread_common.
#include <arpa/inet.h>
#include <errno.h>
#include <stdio.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <unistd.h>

int main(void) {
    int s = socket(AF_INET, SOCK_STREAM, 0), c = socket(AF_INET, SOCK_STREAM, 0), q = kqueue();
    struct sockaddr_in a = {.sin_len=16, .sin_family=AF_INET, .sin_addr.s_addr=htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof a;
    if (s < 0 || c < 0 || q < 0 || bind(s, (struct sockaddr *)&a, len) ||
        getsockname(s, (struct sockaddr *)&a, &len) || listen(s, 1) || connect(c, (struct sockaddr *)&a, len)) return 1;
    int p = accept(s, NULL, NULL);
    struct kevent ev;
    const struct timespec now = {0};
    EV_SET(&ev, c, EVFILT_READ, EV_ADD | EV_CLEAR, NOTE_LOWAT, 100, NULL);
    if (p < 0 || kevent(q, &ev, 1, NULL, 0, NULL) || shutdown(c, SHUT_RD)) return 2;
    if (kevent(q, NULL, 0, &ev, 1, &now) != 1 || !(ev.flags & EV_EOF) || ev.data || ev.fflags) return 3;
    if (shutdown(c, SHUT_RDWR) != -1 || errno != ENOTCONN || kevent(q, NULL, 0, &ev, 1, &now)) return 4;
    char b;
    if (write(c, "x", 1) != 1 || read(p, &b, 1) != 1 || b != 'x') return 5;
    if (shutdown(p, SHUT_WR) || shutdown(p, SHUT_WR) != -1 || errno != ENOTCONN) return 6;
    if (shutdown(p, SHUT_RDWR) != -1 || errno != ENOTCONN || recv(p, &b, 1, MSG_DONTWAIT)) return 7;
    if (close(c) || close(p) || close(s) || close(q)) return 8;
    puts("TCP local EOF, repeated and partial shutdown verified");
    return 0;
}
