// xnu-10002.81.5 bsd/kern/uipc_usrreq.c unp_bind, unp_connect, unp_internalize:
// a local stream socket with a path, and open files in its messages.
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "local names line %d: %s (errno %d)\n", __LINE__, #expr, errno); return 1; } } while (0)
#define FAILS(call, code) CHECK((errno = 0, (call) == -1) && errno == (code))

static char path[PATH_MAX];
static struct sockaddr_un address;

static int send_files(int to, const int *fds, int count, const char *text) {
    char control[CMSG_SPACE(4 * sizeof(int))] = {0};
    struct iovec data = {(void *)text, strlen(text)};
    struct msghdr m = {0, 0, &data, 1, control, (socklen_t)CMSG_SPACE(count * sizeof(int)), 0};
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    c->cmsg_len = CMSG_LEN(count * sizeof(int)); c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS;
    memcpy(CMSG_DATA(c), fds, count * sizeof(int));
    return (int)sendmsg(to, &m, 0);
}
static int take_files(int from, int *fds, int count) {
    char control[CMSG_SPACE(4 * sizeof(int))], text[8];
    struct iovec data = {text, sizeof text};
    struct msghdr m = {0, 0, &data, 1, control, (socklen_t)CMSG_SPACE(count * sizeof(int)), 0};
    if (recvmsg(from, &m, 0) <= 0) return -1;
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    if (!c || c->cmsg_type != SCM_RIGHTS || c->cmsg_len != CMSG_LEN(count * sizeof(int))) return -2;
    memcpy(fds, CMSG_DATA(c), count * sizeof(int));
    return 0;
}
static void *late_client(void *unused) {
    (void)unused;
    usleep(100000);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    return (void *)(intptr_t)(connect(fd, (struct sockaddr *)&address, sizeof address) ? -1 : fd);
}

int main(void) {
    char directory[PATH_MAX];
    snprintf(directory, sizeof directory, "%s/tmp", getenv("HOME"));
    CHECK(!chdir(directory));
    snprintf(path, sizeof path, "%s/n.sock", directory);
    // The path of a container is often too long for sun_path: applications change directory.
    address.sun_family = AF_UNIX; address.sun_len = sizeof address; strcpy(address.sun_path, "n.sock");
    unlink("n.sock");
    umask(022);

    int server = socket(AF_UNIX, SOCK_STREAM, 0), client = socket(AF_UNIX, SOCK_STREAM, 0), other = socket(AF_UNIX, SOCK_STREAM, 0);
    FAILS(listen(server, 5), EINVAL);
    FAILS(accept(server, 0, 0), EINVAL);
    FAILS(connect(client, (struct sockaddr *)&address, sizeof address), ENOENT);
    CHECK(!bind(server, (struct sockaddr *)&address, sizeof address));
    FAILS(bind(server, (struct sockaddr *)&address, sizeof address), EINVAL);
    FAILS(bind(other, (struct sockaddr *)&address, sizeof address), EADDRINUSE);
    FAILS(connect(client, (struct sockaddr *)&address, sizeof address), ECONNREFUSED);
    struct stat info;
    CHECK(!stat(path, &info) && S_ISSOCK(info.st_mode) && (info.st_mode & 0777) == 0755 && !info.st_size);
    FAILS(open(path, O_RDWR), EOPNOTSUPP);
    struct sockaddr_un name; socklen_t size = sizeof name;
    CHECK(!getsockname(server, (struct sockaddr *)&name, &size) && size == sizeof name && !strcmp(name.sun_path, "n.sock"));
    CHECK(!listen(server, 2) && !fcntl(server, F_SETFL, O_NONBLOCK));
    FAILS(accept(server, 0, 0), EWOULDBLOCK);
    FAILS(connect(server, (struct sockaddr *)&address, sizeof address), EOPNOTSUPP);

    // Readiness of the listener, and the queue limit.
    int queue = kqueue();
    struct kevent change, event; const struct timespec now = {0, 0}, second = {1, 0};
    EV_SET(&change, server, EVFILT_READ, EV_ADD, 0, 0, 0);
    CHECK(kevent(queue, &change, 1, &event, 1, &now) == 0);
    CHECK(!connect(client, (struct sockaddr *)&address, sizeof address) && !connect(other, (struct sockaddr *)&address, sizeof address));
    CHECK(kevent(queue, 0, 0, &event, 1, &second) == 1 && event.ident == (uintptr_t)server && event.data == 2);
    int third = socket(AF_UNIX, SOCK_STREAM, 0);
    FAILS(connect(third, (struct sockaddr *)&address, sizeof address), ECONNREFUSED);
    struct pollfd ready = {server, POLLIN, 0};
    CHECK(poll(&ready, 1, 0) == 1 && ready.revents == POLLIN);
    size = sizeof name;
    int accepted = accept(server, (struct sockaddr *)&name, &size), second_accepted = accept(server, 0, 0);
    CHECK(accepted >= 0 && second_accepted >= 0 && size == 16 && name.sun_family == AF_UNIX && !name.sun_path[0]);
    CHECK((fcntl(accepted, F_GETFL) & O_NONBLOCK) && kevent(queue, 0, 0, &event, 1, &now) == 0);
    size = sizeof name;
    CHECK(!getpeername(client, (struct sockaddr *)&name, &size) && size == sizeof name && !strcmp(name.sun_path, "n.sock"));
    char text[8];
    CHECK(write(client, "abc", 3) == 3 && read(accepted, text, 8) == 3 && !memcmp(text, "abc", 3));
    FAILS(connect(client, (struct sockaddr *)&address, sizeof address), EISCONN);

    // accept waits, and the socket outlives its name.
    CHECK(!fcntl(server, F_SETFL, 0));
    pthread_t thread; void *late;
    CHECK(!pthread_create(&thread, 0, late_client, 0));
    int waited = accept(server, 0, 0);
    CHECK(waited >= 0 && !pthread_join(thread, &late) && (intptr_t)late >= 0);
    CHECK(!close(server));
    FAILS(connect(third, (struct sockaddr *)&address, sizeof address), ECONNREFUSED);
    CHECK(!unlink("n.sock") && stat(path, &info) == -1 && errno == ENOENT);
    CHECK(write(accepted, "de", 2) == 2 && read(client, text, 8) == 2);
    CHECK(!close(waited) && read((int)(intptr_t)late, text, 8) == 0);

    // A file, a pipe end and shared memory in one message; the pipe end lives in it alone.
    int file = open("n.txt", O_RDWR | O_CREAT | O_TRUNC, 0600), ends[2], memory = shm_open("/names", O_RDWR | O_CREAT, 0600), got[3];
    CHECK(file >= 0 && !pipe(ends) && memory >= 0 && write(file, "file", 4) == 4);
    CHECK(send_files(client, (int[]){file, ends[1], memory}, 3, "x") == 1);
    CHECK(!close(ends[1]) && !fcntl(ends[0], F_SETFL, O_NONBLOCK));
    FAILS(read(ends[0], text, 8), EAGAIN);
    CHECK(!fcntl(accepted, F_SETFL, 0) && !take_files(accepted, got, 3));
    CHECK(lseek(got[0], 0, SEEK_CUR) == 4 && pread(got[0], text, 8, 0) == 4 && !memcmp(text, "file", 4));
    CHECK(write(got[1], "pipe", 4) == 4 && read(ends[0], text, 8) == 4 && !close(got[1]) && read(ends[0], text, 8) == 0);
    CHECK(!fstat(got[2], &info) && !shm_unlink("/names"));
    // One that nobody takes is closed with the socket.
    CHECK(!pipe(ends) && send_files(client, &ends[1], 1, "x") == 1 && !close(ends[1]) && !close(accepted));
    CHECK(!fcntl(ends[0], F_SETFL, O_NONBLOCK) && getpid() > 0);
    CHECK(read(ends[0], text, 8) == 0);
    int pair[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    FAILS(send_files(pair[0], &queue, 1, "x"), EINVAL);
    FAILS(send_files(pair[0], (int[]){999}, 1, "x"), EBADF);
    puts("path, queue, readiness, wait and passed files verified");
    return 0;
}
