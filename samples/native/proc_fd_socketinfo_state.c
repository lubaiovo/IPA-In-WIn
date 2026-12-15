// xnu-10002.81.5 kern_descrip.c, proc_info.c::proc_pidfdinfo and
// socket_info.c::fill_sockbuf_info. No bind, connect or network required.
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

extern int proc_pidfdinfo(int pid, int fd, int flavor, void *buffer, int size);

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "line %d: %s errno=%d\n", __LINE__, #expr, errno); return 1; \
} } while (0)

static int rejected(int fd, int error) {
    // proc_fd_socketinfo_layout.c pins socket_fdinfo at 792 bytes.
    unsigned char bytes[792];
    memset(bytes, 0xa5, sizeof bytes);
    errno = 0;
    if (proc_pidfdinfo(getpid(), fd, 3, bytes, sizeof bytes) || errno != error) return 0;
    for (size_t i = 0; i < sizeof bytes; ++i) if (bytes[i] != 0xa5) return 0;
    return 1;
}

int main(int argc, char **argv) {
    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    CHECK(fcntl(fd, F_SETFD, FD_CLOEXEC) == 0);
    const int alias = dup(fd);
    CHECK(alias >= 0 && fcntl(alias, F_GETFD) == 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC);
    CHECK(fcntl(alias, F_SETFL, O_NONBLOCK) == 0);
    CHECK(fcntl(fd, F_GETFL) == (O_RDWR | O_NONBLOCK));
    const int names[] = { SO_REUSEADDR, SO_SNDBUF, SO_RCVBUF };
    const int values[] = { 1, 16384, 32768 };
    for (int i = 0; i < 3; ++i) {
        CHECK(setsockopt(fd, SOL_SOCKET, names[i], &values[i], sizeof(int)) == 0);
        int value = -1;
        socklen_t size = sizeof value;
        CHECK(getsockopt(alias, SOL_SOCKET, names[i], &value, &size) == 0);
        CHECK(size == sizeof value && (i ? value == values[i] : value > 0));
    }
    const struct timeval times[] = { {0, 9999}, {1, 234567} };
    for (int i = 0; i < 2; ++i) {
        const int name = i ? SO_RCVTIMEO : SO_SNDTIMEO;
        CHECK(setsockopt(alias, SOL_SOCKET, name, &times[i], sizeof times[i]) == 0);
        struct timeval got = {0};
        socklen_t size = sizeof got;
        CHECK(getsockopt(fd, SOL_SOCKET, name, &got, &size) == 0 && size == sizeof got);
        CHECK(got.tv_sec == times[i].tv_sec && got.tv_usec == times[i].tv_usec);
    }
    int pipefd[2];
    CHECK(pipe(pipefd) == 0);
    CHECK(close(alias) == 0 && rejected(alias, EBADF));
    CHECK(dup2(pipefd[0], alias) == alias && rejected(alias, ENOTSOCK));
    CHECK(dup2(fd, alias) == alias && fcntl(alias, F_GETFD) == 0);
    CHECK(dup2(pipefd[0], alias) == alias && rejected(alias, ENOTSOCK));
    CHECK(fcntl(fd, F_GETFD) == FD_CLOEXEC && fcntl(fd, F_GETFL) == (O_RDWR | O_NONBLOCK));
    CHECK(close(alias) == 0 && close(pipefd[0]) == 0 && close(pipefd[1]) == 0);
    puts("socketinfo descriptor state and reuse verified");
    if (argc == 2 && !strcmp(argv[1], "inspect")) {
        // Trace-only probe. An unsupported query must stop before copyout.
        uint64_t storage[99];
        fflush(stdout);
        int result = proc_pidfdinfo(getpid(), fd, 3, storage, sizeof storage);
        fprintf(stderr, "socketinfo query returned %d errno=%d\n", result, errno);
        return 2;
    }
    CHECK(close(fd) == 0 && rejected(fd, EBADF));
    return 0;
}
