// xnu-10002.81.5 net/necp.c and net/necp_client.c. Ordinary app, client fd.
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

static long call(long nr, long fd, long action, void *buf, long size) {
    register long x16 asm("x16") = nr, x0 asm("x0") = fd, x1 asm("x1") = action;
    register long x2 asm("x2") = 0, x3 asm("x3") = 0, x4 asm("x4") = (long)buf, x5 asm("x5") = size;
    int error;
    asm volatile("svc #0x80\n cset %w[err], cs"
        : "+r"(x0), "+r"(x1), [err]"=r"(error)
        : "r"(x16), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "cc", "memory");
    return error ? -x0 : x0;
}

int main(void) {
    uint32_t count = 0;
    int fd = (int)call(501, 0, 0, NULL, 0);
    if (fd < 0 || call(502, fd, 5, NULL, 0) != -EINVAL ||
        call(502, fd, 5, &count, sizeof count) != -EACCES) return 1;
    if (call(502, fd, 10, NULL, 0) != -ENOTSUP || call(502, fd, 15, NULL, 0) != -EINVAL ||
        call(502, fd, UINT32_MAX, NULL, 0) != -EINVAL) return 2;
    if (call(460, 0, 0, NULL, 0) != -EINVAL || call(522, 0, 0, NULL, 0) != -EACCES) return 3;
    if (call(523, fd, 0, NULL, 0) != -EINVAL || close(fd) || call(523, fd, 0, NULL, 0) != -EBADF) return 4;
    puts("NECP client and session errors verified");
    return 0;
}
