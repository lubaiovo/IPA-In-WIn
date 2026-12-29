// recvmsg control messages of IP_RECVTTL/IP_RECVTOS and IPV6_RECVHOPLIMIT/
// IPV6_RECVTCLASS on loopback UDP. xnu-10002.81.5 netinet/ip_input.c
// ip_savecontrol, netinet6/ip6_input.c ip6_savecontrol, kern/uipc_syscalls.c
// copyout_control (MSG_CTRUNC).
#define __APPLE_USE_RFC_3542 1  // netinet6/in6.h: the RFC 3542 option names
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/ioctl.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int receive(int fd, unsigned char *control, socklen_t room, int *flags) {
    char payload[16];
    struct iovec vector = {payload, sizeof payload};
    struct msghdr message = {0};
    message.msg_iov = &vector;
    message.msg_iovlen = 1;
    message.msg_control = control;
    message.msg_controllen = room;
    if (recvmsg(fd, &message, 0) != 4 || memcmp(payload, "ping", 4)) return -1;
    *flags = message.msg_flags;
    return (int)message.msg_controllen;
}

static int ipv4(void) {
    int in = socket(AF_INET, SOCK_DGRAM, 0), out = socket(AF_INET, SOCK_DGRAM, 0), on = 1, ttl = 77;
    struct sockaddr_in address = {sizeof address, AF_INET, 0, {htonl(INADDR_LOOPBACK)}};
    socklen_t size = sizeof address;
    if (in < 0 || out < 0 || bind(in, (struct sockaddr *)&address, size) ||
        getsockname(in, (struct sockaddr *)&address, &size)) return 1;
    // sys_generic.c ioctl: FIOCLEX/FIONCLEX set FP_CLOEXEC of any descriptor.
    if (ioctl(in, FIOCLEX) || fcntl(in, F_GETFD) != FD_CLOEXEC || ioctl(in, FIONCLEX) || fcntl(in, F_GETFD) != 0) return 8;
    if (setsockopt(in, IPPROTO_IP, IP_RECVTTL, &on, sizeof on) || setsockopt(in, IPPROTO_IP, IP_RECVTOS, &on, sizeof on) ||
        setsockopt(out, IPPROTO_IP, IP_TTL, &ttl, sizeof ttl)) return 2;
    int value = 0;
    socklen_t length = sizeof value;
    if (getsockopt(in, IPPROTO_IP, IP_RECVTTL, &value, &length) || value != 1) return 3;
    unsigned char control[64];
    int flags = 0;
    // copyout_control enters the next cmsghdr only if len > 0. Cutting
    // *inside* a record sets MSG_CTRUNC, ending exactly between them does not.
    const socklen_t rooms[] = {sizeof control, CMSG_SPACE(1), CMSG_SPACE(1) + 1};
    for (int round = 0; round < 3; ++round) {
        if (sendto(out, "ping", 4, 0, (struct sockaddr *)&address, size) != 4) return 4;
        memset(control, 0xcc, sizeof control);
        const int got = receive(in, control, rooms[round], &flags);
        if (got < 0 || got >= (int)sizeof control || control[got] != 0xcc) return 9;
        struct msghdr message = {.msg_control = control, .msg_controllen = (socklen_t)got};
        struct cmsghdr *first = CMSG_FIRSTHDR(&message);
        if (!first || first->cmsg_level != IPPROTO_IP || first->cmsg_type != IP_RECVTTL ||
            first->cmsg_len != CMSG_LEN(1) || *CMSG_DATA(first) != 77) return 5;
        struct cmsghdr *second = CMSG_NXTHDR(&message, first);
        if (!round && (got != 2 * (int)CMSG_SPACE(1) || !second || second->cmsg_type != IP_RECVTOS ||
                       second->cmsg_len != CMSG_LEN(1) || (flags & MSG_CTRUNC))) return 6;
        if (round && (got != rooms[round] || !!(flags & MSG_CTRUNC) != (round == 2))) return 7;
    }
    close(in);
    close(out);
    return 0;
}

// The IPv6 options are set and read back. Delivery over ::1 is not part of
// the check: a Windows host without IPv6 loopback drops those datagrams.
static int ipv6(void) {
    int in = socket(AF_INET6, SOCK_DGRAM, 0), on = 1, value = 0;
    socklen_t length = sizeof value;
    if (in < 0 || setsockopt(in, IPPROTO_IPV6, IPV6_RECVHOPLIMIT, &on, sizeof on) ||
        setsockopt(in, IPPROTO_IPV6, IPV6_RECVTCLASS, &on, sizeof on)) return 11;
    if (getsockopt(in, IPPROTO_IPV6, IPV6_RECVHOPLIMIT, &value, &length) || value != 1) return 12;
    on = 0;
    if (setsockopt(in, IPPROTO_IPV6, IPV6_RECVTCLASS, &on, sizeof on) ||
        getsockopt(in, IPPROTO_IPV6, IPV6_RECVTCLASS, &value, &length) || value != 0) return 13;
    // ip6_pcbopt IPV6_DONTFRAG: any nonzero int sets the flag, read back as 1,
    // on UDP and TCP sockets alike.
    int tcp = socket(AF_INET6, SOCK_STREAM, 0);
    on = 5;
    if (tcp < 0 || setsockopt(in, IPPROTO_IPV6, IPV6_DONTFRAG, &on, sizeof on) ||
        setsockopt(tcp, IPPROTO_IPV6, IPV6_DONTFRAG, &on, sizeof on)) return 14;
    if (getsockopt(in, IPPROTO_IPV6, IPV6_DONTFRAG, &value, &length) || value != 1 ||
        getsockopt(tcp, IPPROTO_IPV6, IPV6_DONTFRAG, &value, &length) || value != 1) return 15;
    on = 0;
    if (setsockopt(in, IPPROTO_IPV6, IPV6_DONTFRAG, &on, sizeof on) ||
        getsockopt(in, IPPROTO_IPV6, IPV6_DONTFRAG, &value, &length) || value != 0) return 16;
    close(tcp);
    close(in);
    return 0;
}

int main(void) {
    int result = ipv4();
    if (result) return result;
    result = ipv6();
    if (result) return result;
    puts("UDP receive control: TTL 77, TOS and MSG_CTRUNC delivered; IPv6 hop limit/class options kept");
    return 0;
}
