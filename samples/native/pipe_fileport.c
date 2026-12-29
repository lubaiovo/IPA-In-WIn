// FigRemoteQueue uses XPC file descriptors for both notification directions.
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <stdio.h>
#include <sys/event.h>
#include <unistd.h>

extern int fileport_makeport(int, mach_port_t *);
extern int fileport_makefd(mach_port_t);

int main(void) {
    int ends[2];
    mach_port_t in, out;
    if (pipe(ends) || fcntl(ends[0], F_SETFL, O_NONBLOCK) ||
        fileport_makeport(ends[0], &in) || fileport_makeport(ends[1], &out)) return 1;
    if (close(ends[0]) || close(ends[1])) return 2;
    int r = fileport_makefd(in), w = fileport_makefd(out), dupw = fileport_makefd(out);
    if (r < 0 || w < 0 || dupw < 0 || dupw == w || fcntl(r, F_GETFD) != FD_CLOEXEC ||
        !(fcntl(r, F_GETFL) & O_NONBLOCK)) return 3;
    if (mach_port_deallocate(mach_task_self(), in) || close(w)) return 4;
    char byte = 0;
    if (write(dupw, "a", 1) != 1 || close(dupw) || read(r, &byte, 1) != 1 || byte != 'a') return 5;
    if (read(r, &byte, 1) != -1 || errno != EAGAIN) return 6;
    int q = kqueue();
    struct kevent event;
    EV_SET(&event, r, EVFILT_READ, EV_ADD, 0, 0, NULL);
    if (q < 0 || kevent(q, &event, 1, NULL, 0, NULL)) return 7;
    if (mach_port_deallocate(mach_task_self(), out)) return 8;
    struct timespec timeout = {2, 0};
    if (kevent(q, NULL, 0, &event, 1, &timeout) != 1 || !(event.flags & EV_EOF) || read(r, &byte, 1)) return 9;
    close(q);
    close(r);
    puts("pipe fileports, aliases and EOF OK");
    return 0;
}
