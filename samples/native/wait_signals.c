// xnu-10002.81.5 kern_synch.c _sleep: a signal ends the wait of a file call with
// EINTR, or the call is issued again (ERESTART) when its handler has SA_RESTART.
// A cancelled thread leaves the calls that are cancellation points.
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <unistd.h>
#include "wait_for_block.h"
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#define F_OFD_SETLK 90 // sys/fcntl.h, private
#define F_OFD_SETLKW 91

#define CHECK(x) do { if (!(x)) { printf("line %d: %s errno=%d\n", __LINE__, #x, errno); return 1; } } while (0)

static atomic_int handled;
static void on_signal(int number) { atomic_fetch_add(&handled, 1); }

enum { PIPE_READ, PIPE_WRITE, PIPE_READV, PIPE_INDIRECT, STREAM_RECEIVE, STREAM_ACCEPT, INTERNET_ACCEPT, INTERNET_RECEIVE,
       WHOLE_LOCK, RECORD_LOCK, POLL, SELECT, FIFO_OPEN, WAITS };
static const char *names[] = {"read", "write", "readv", "syscall", "recv", "accept local", "accept", "recvfrom",
                              "flock", "fcntl", "poll", "select", "open"};

struct waiting { int kind, fd, other; long result; int error; atomic_int entered; };

static void *waiter(void *argument) {
    struct waiting *w = argument; char text[4] = {0};
    struct iovec vector = {text, 1}; struct pollfd p = {w->fd, POLLIN, 0};
    struct flock all = {0, 0, 0, F_WRLCK, SEEK_SET}; fd_set set;
    atomic_store(&w->entered, 1); errno = 0;
    switch (w->kind) {
    case PIPE_READ: w->result = read(w->fd, text, 1); break;
    case PIPE_WRITE: w->result = write(w->fd, text, 1); break;
    case PIPE_READV: w->result = readv(w->fd, &vector, 1); break;
    case PIPE_INDIRECT: w->result = syscall(SYS_read, w->fd, text, 1); break;
    case STREAM_RECEIVE: w->result = recv(w->fd, text, 1, 0); break;
    case STREAM_ACCEPT: case INTERNET_ACCEPT: w->result = accept(w->fd, 0, 0); break;
    case INTERNET_RECEIVE: w->result = recvfrom(w->fd, text, 1, 0, 0, 0); break;
    case WHOLE_LOCK: w->result = flock(w->fd, LOCK_EX); break;
    case RECORD_LOCK: w->result = fcntl(w->fd, F_OFD_SETLKW, &all); break;
    case POLL: w->result = poll(&p, 1, -1); break;
    case SELECT: FD_ZERO(&set); FD_SET(w->fd, &set); w->result = select(w->fd + 1, &set, 0, 0, 0); break;
    case FIFO_OPEN: w->result = open("waiting", O_RDONLY); break;
    }
    w->error = errno;
    return w;
}

static int file_with(const char *path) { return open(path, O_CREAT | O_RDWR, 0600); }

// A descriptor whose call of this kind waits, and what ends that wait.
static int prepare(struct waiting *w, int kind) {
    int two[2]; static char large[4096]; memset(w, 0, sizeof *w); w->kind = kind;
    struct flock all = {0, 0, 0, F_WRLCK, SEEK_SET};
    struct sockaddr_un { unsigned char size, family; char path[104]; } local = {0, AF_UNIX, "waits"};
    struct sockaddr_in any = {sizeof any, AF_INET, 0, {htonl(INADDR_LOOPBACK)}, {0}}; socklen_t size = sizeof any;
    switch (kind) {
    case PIPE_WRITE: // a full pipe
        CHECK(!pipe(two)); w->fd = two[1]; w->other = two[0];
        CHECK(!fcntl(w->fd, F_SETFL, O_NONBLOCK)); while (write(w->fd, large, 512) > 0) {}
        CHECK(errno == EAGAIN && !fcntl(w->fd, F_SETFL, 0)); break;
    case STREAM_RECEIVE: CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, two)); w->fd = two[0]; w->other = two[1]; break;
    case STREAM_ACCEPT:
        unlink("waits"); local.size = 2 + 6;
        CHECK((w->fd = socket(AF_UNIX, SOCK_STREAM, 0)) >= 0 && !bind(w->fd, (struct sockaddr *)&local, local.size) && !listen(w->fd, 1));
        CHECK((w->other = socket(AF_UNIX, SOCK_STREAM, 0)) >= 0); break;
    case INTERNET_ACCEPT: case INTERNET_RECEIVE:
        CHECK((w->fd = socket(AF_INET, kind == INTERNET_ACCEPT ? SOCK_STREAM : SOCK_DGRAM, 0)) >= 0);
        CHECK(!bind(w->fd, (struct sockaddr *)&any, size) && (kind != INTERNET_ACCEPT || !listen(w->fd, 1)));
        CHECK((w->other = socket(AF_INET, kind == INTERNET_ACCEPT ? SOCK_STREAM : SOCK_DGRAM, 0)) >= 0); break;
    case WHOLE_LOCK: CHECK((w->other = file_with("whole")) >= 0 && !flock(w->other, LOCK_EX) && (w->fd = file_with("whole")) >= 0); break;
    case RECORD_LOCK: CHECK((w->other = file_with("record")) >= 0 && !fcntl(w->other, F_OFD_SETLK, &all) && (w->fd = file_with("record")) >= 0); break;
    case FIFO_OPEN: unlink("waiting"); CHECK(!mkfifo("waiting", 0600)); w->fd = w->other = -1; break;
    default: CHECK(!pipe(two)); w->fd = two[0]; w->other = two[1]; break;
    }
    return 0;
}

static int finish(struct waiting *w) {
    struct sockaddr_storage name; socklen_t size = sizeof name; char some[4096];
    switch (w->kind) {
    case PIPE_WRITE: CHECK(read(w->other, some, sizeof some) == sizeof some); break;
    case STREAM_ACCEPT: case INTERNET_ACCEPT:
        CHECK(!getsockname(w->fd, (struct sockaddr *)&name, &size) && !connect(w->other, (struct sockaddr *)&name, size)); break;
    case INTERNET_RECEIVE:
        CHECK(!getsockname(w->fd, (struct sockaddr *)&name, &size) && sendto(w->other, "x", 1, 0, (struct sockaddr *)&name, size) == 1); break;
    case WHOLE_LOCK: case RECORD_LOCK: CHECK(!close(w->other)); w->other = -1; break;
    case FIFO_OPEN: CHECK((w->other = open("waiting", O_WRONLY)) >= 0); break;
    default: CHECK(write(w->other, "x", 1) == 1);
    }
    return 0;
}

static void clean(struct waiting *w) { if (w->fd >= 0) close(w->fd); if (w->other >= 0) close(w->other); }

static int run(int kind, int online) {
    if (getenv("WAITS_TRACE")) printf("%s\n", names[kind]);
    struct waiting w; pthread_t thread; void *value;
    if (!online && (kind == INTERNET_ACCEPT || kind == INTERNET_RECEIVE)) return 0;
    for (int restart = 0; restart < 2; ++restart) {
        struct sigaction action = {.sa_handler = on_signal, .sa_flags = restart ? SA_RESTART : 0};
        CHECK(!sigaction(SIGUSR1, &action, 0) && !prepare(&w, kind));
        const int before = atomic_load(&handled);
        // poll, select and open report EINTR whatever the handler asked for.
        const int again = restart && kind != POLL && kind != SELECT && kind != FIFO_OPEN;
        CHECK(!pthread_create(&thread, 0, waiter, &w));
        while (!atomic_load(&w.entered)) usleep(1000);
        CHECK(wait_for_block(thread) && !pthread_kill(thread, SIGUSR1));
        for (int i = 0; i < 500 && atomic_load(&handled) == before; ++i) usleep(2000);
        CHECK(atomic_load(&handled) == before + 1);
        if (again) CHECK(wait_for_block(thread) && !finish(&w));
        CHECK(!pthread_join(thread, &value));
        if (!(again ? w.result > 0 || ((kind == WHOLE_LOCK || kind == RECORD_LOCK) && w.result == 0) : w.result == -1 && w.error == EINTR)) {
            printf("%s restart=%d: result %ld errno %d\n", names[kind], restart, w.result, w.error); return 1;
        }
        if (again && (kind == STREAM_ACCEPT || kind == INTERNET_ACCEPT)) close((int)w.result);
        clean(&w);
    }
    // flock is no cancellation point: the thread goes on with the lock it waits for.
    CHECK(!prepare(&w, kind) && !pthread_create(&thread, 0, waiter, &w));
    while (!atomic_load(&w.entered)) usleep(1000);
    CHECK(wait_for_block(thread) && !pthread_cancel(thread));
    if (kind == WHOLE_LOCK) CHECK(wait_for_block(thread) && !finish(&w));
    CHECK(!pthread_join(thread, &value));
    if (kind != WHOLE_LOCK && kind != PIPE_INDIRECT) CHECK(value == PTHREAD_CANCELED);
    clean(&w);
    return 0;
}

int main(int argc, char **argv) {
    const char *home = getenv("HOME"); CHECK(home && !chdir(home) && !chdir("tmp"));
    signal(SIGPIPE, SIG_IGN); setvbuf(stdout, 0, _IONBF, 0);
    for (int kind = 0; kind < WAITS; ++kind)
        if (run(kind, argc > 1 && !strcmp(argv[1], "online"))) { printf("in %s\n", names[kind]); return 1; }
    printf("%d signals ended or repeated the waits of file calls\n", atomic_load(&handled));
    return 0;
}
