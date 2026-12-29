// XNU filt_sowrite_common uses both endpoints; NOTE_LOWAT is bounded.
#include <stdio.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <unistd.h>

int main(void) {
    int f[2], q = kqueue(), high = 4096;
    char data[4096] = {0};
    struct kevent ev;
    const struct timespec now = {0};
    if (q < 0 || socketpair(AF_LOCAL, SOCK_STREAM, 0, f) ||
        setsockopt(f[1], SOL_SOCKET, SO_RCVBUF, &high, sizeof high)) return 1;
    EV_SET(&ev, f[0], EVFILT_WRITE, EV_ADD | EV_CLEAR, 0, 0, NULL);
    if (kevent(q, &ev, 1, &ev, 1, &now) != 1 || ev.data != high) return 2;
    if (write(f[0], data, high) != high || read(f[1], data, 1) != 1 ||
        kevent(q, NULL, 0, &ev, 1, &now)) return 3;
    if (write(f[0], data, 1) != 1) return 4;
    EV_SET(&ev, f[1], EVFILT_READ, EV_ADD | EV_CLEAR, NOTE_LOWAT, 10000, NULL);
    if (kevent(q, &ev, 1, &ev, 1, &now) != 1 || ev.filter != EVFILT_READ || ev.data != high) return 5;
    if (shutdown(f[1], SHUT_RD) || kevent(q, NULL, 0, &ev, 1, &now) != 1 || !(ev.flags & EV_EOF)) return 6;
    if (close(q) || close(f[0]) || close(f[1])) return 7;
    puts("local peer write space and read high water verified");
    return 0;
}
