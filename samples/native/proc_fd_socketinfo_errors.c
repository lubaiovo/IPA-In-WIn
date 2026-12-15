// xnu-10002.81.5 bsd/kern/proc_info.c::proc_pidfdinfo: the socket-info
// structure size is checked before process lookup, then same-user policy,
// then fd type (ENOTSOCK for a live non-socket descriptor).
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

extern int proc_pidfdinfo(int pid, int fd, int flavor, void *buffer, int size);

// The ABI size is intentionally expressed by this opaque buffer. The actual
// return length is checked against the iOS SDK's PROC_PIDFDSOCKETINFO_SIZE
// in the verifier, so this sample does not mirror the implementation layout.
struct socket_info_storage { uint64_t words[128]; };

static int call(int pid, int fd, void *buffer, int size, int expected_errno) {
    errno = 0;
    int result = proc_pidfdinfo(pid, fd, 3 /* PROC_PIDFDSOCKETINFO */, buffer, size);
    int actual_errno = errno;
    printf("case pid=%d fd=%d size=%d result=%d errno=%d expected=%d\n",
           pid, fd, size, result, actual_errno, expected_errno);
    // libproc's proc_pidfdinfo returns 0 when __proc_info reports an error;
    // the errno value retains the kernel's Darwin error.
    return result == 0 && actual_errno == expected_errno;
}

static int call_flavor(int pid, int fd, int flavor, void *buffer, int size,
                       int expected_errno) {
    errno = 0;
    int result = proc_pidfdinfo(pid, fd, flavor, buffer, size);
    int actual_errno = errno;
    printf("case pid=%d fd=%d flavor=%d size=%d result=%d errno=%d expected=%d\n",
           pid, fd, flavor, size, result, actual_errno, expected_errno);
    return result == 0 && actual_errno == expected_errno;
}

int main(void) {
    struct socket_info_storage storage = {{0}};
    int sock = socket(AF_INET, SOCK_STREAM, 0), pipefd[2];
    if (sock < 0 || pipe(pipefd) < 0) return 1;

    // arm64 clang layout: proc_fileinfo (24) + socket_info (768) = 792 bytes.
    // Both undersized buffers must fail before process or fd lookup.
    int short_first = call(99999, -1, &storage, 1, ENOMEM);
    int one_byte_short = call(99999, -1, &storage, 791, ENOMEM);
    // proc_pidfdinfo's public wrapper forwards an unknown flavor and the
    // kernel rejects it before examining pid, fd, or buffer size.
    int unknown_flavor = call_flavor(99999, -1, 0x7fffffff, &storage, 0, EINVAL);
    // With enough room, process lookup precedes fd lookup.
    int missing_pid = call(99999, sock, &storage, 792, ESRCH);
    // A live process with a missing fd returns EBADF.
    int missing_fd = call(getpid(), 65535, &storage, 792, EBADF);
    // A live process with a non-socket fd returns ENOTSOCK before copyout.
    int wrong_type = call(getpid(), pipefd[0], &storage, 792, ENOTSOCK);
    printf("proc fd socketinfo errors: short1=%d short791=%d flavor=%d pid=%d fd=%d type=%d\n",
           short_first, one_byte_short, unknown_flavor, missing_pid, missing_fd, wrong_type);
    return short_first && one_byte_short && unknown_flavor && missing_pid && missing_fd && wrong_type ? 0 : 2;
}
