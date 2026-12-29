// xnu-10002.81.5 uipc_syscalls.c sendit, sockargs and copyout_sa.
#include <arpa/inet.h>
#include <errno.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

int main(void) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in addr = {.sin_len=16, .sin_family=AF_INET, .sin_addr.s_addr=htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof addr;
    if (fd < 0 || bind(fd, (struct sockaddr *)&addr, len) ||
        getsockname(fd, (struct sockaddr *)&addr, &len)) return 1;
    char byte = 'x', control[1031] = {0};
    struct iovec v = {&byte, 1};
    struct msghdr msg = {.msg_name=&addr, .msg_namelen=len, .msg_iov=&v, .msg_iovlen=1, .msg_control=control};
    const unsigned lengths[] = {0, 11, sizeof control};
    for (unsigned i=0; i<3; ++i) {
        msg.msg_controllen = lengths[i];
        if (sendmsg(fd, &msg, 0) != -1 || errno != EINVAL) return 2;
    }
    msg.msg_control = NULL;
    msg.msg_controllen = 0;
    if (sendmsg(fd, &msg, 0) != 1) return 3;
    unsigned char name[3] = {0, 0, 42};
    msg.msg_name = name;
    msg.msg_namelen = 2;
    if (recvmsg(fd, &msg, MSG_PEEK) != 1 || !(msg.msg_flags & MSG_PEEK) ||
        msg.msg_namelen != len || name[0] != len || name[1] != AF_INET || name[2] != 42) return 4;
    msg.msg_name = NULL;
    msg.msg_namelen = 7;
    if (recvmsg(fd, &msg, 0) != 1 || msg.msg_namelen != 7 || close(fd)) return 5;
    puts("UDP control bounds, peek flags and short source address verified");
    return 0;
}
