// xnu-10002.81.5 uipc_socket.c soexcept_filtops without NOTE_OOB.
#include <stdio.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <unistd.h>

int main(void) {
    int fd[2], q = kqueue();
    if (q < 0 || socketpair(AF_LOCAL, SOCK_STREAM, 0, fd)) return 1;
    struct kevent ev[2];
    const struct timespec now = {0};
    EV_SET(&ev[0], fd[0], EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, NULL);
    EV_SET(&ev[1], fd[0], -15, EV_ADD | EV_CLEAR, NOTE_LOWAT, 2, NULL);
    if (kevent(q, ev, 2, NULL, 0, NULL) || write(fd[1], "a", 1) != 1) return 2;
    if (kevent(q, NULL, 0, ev, 2, &now) != 1 || ev[0].filter != EVFILT_READ || ev[0].data != 1) return 3;
    if (write(fd[1], "b", 1) != 1 || kevent(q, NULL, 0, ev, 2, &now) != 2 ||
        ev[0].filter == ev[1].filter || ev[0].data != 2 || ev[1].data != 2) return 4;
    if (kevent(q, NULL, 0, ev, 2, &now) || shutdown(fd[1], SHUT_WR)) return 5;
    if (kevent(q, NULL, 0, ev, 2, &now) != 2 || !(ev[0].flags & ev[1].flags & EV_EOF)) return 6;
    if (close(fd[0]) || close(fd[1]) || close(q)) return 7;
    puts("distinct socket READ and EXCEPT low water, clear and EOF verified");
    return 0;
}
