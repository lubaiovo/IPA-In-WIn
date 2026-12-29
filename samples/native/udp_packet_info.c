// xnu-10002.81.5 bsd/netinet/{in.h,ip_output.c,ip_input.c}:
// ip_ctloutput options and ip_savecontrol records on a wildcard listener;
// netinet6/ip6_input.c ip6_savecontrol_v4 for IPv4 datagrams on a dual-stack one.
#define __APPLE_USE_RFC_3542 1
#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "UDP pktinfo line %d: %s (errno %d)\n", __LINE__, #expr, errno); \
    return 1; } } while (0)

static unsigned loopback(void) {
    struct ifaddrs *list = NULL;
    if (getifaddrs(&list)) return 0;
    unsigned index = 0;
    for (struct ifaddrs *p = list; p; p = p->ifa_next) {
        if (p->ifa_addr && p->ifa_addr->sa_family == AF_INET &&
            ((struct sockaddr_in *)p->ifa_addr)->sin_addr.s_addr == htonl(INADDR_LOOPBACK)) {
            index = if_nametoindex(p->ifa_name);
            break;
        }
    }
    freeifaddrs(list);
    return index;
}

static int option(int fd, int expected) {
    int value = -1;
    socklen_t size = sizeof value;
    return !getsockopt(fd, IPPROTO_IP, IP_RECVPKTINFO, &value, &size) &&
           size == sizeof value && value == expected;
}

int main(void) {
    _Static_assert(sizeof(struct in_pktinfo) == 12, "Darwin packet info ABI");
    unsigned index = loopback();
    CHECK(index);
    int in = socket(AF_INET, SOCK_DGRAM, 0), out = socket(AF_INET, SOCK_DGRAM, 0);
    int six = socket(AF_INET6, SOCK_DGRAM, 0), tcp = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(in >= 0 && out >= 0 && six >= 0 && tcp >= 0);
    struct sockaddr_in to = {sizeof to, AF_INET};
    socklen_t size = sizeof to;
    CHECK(!bind(in, (struct sockaddr *)&to, size));
    CHECK(!getsockname(in, (struct sockaddr *)&to, &size) && to.sin_port);
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int on = 7, off = 0, ttl = 77;
    CHECK(option(in, 0));
    CHECK(setsockopt(in, IPPROTO_IP, IP_RECVPKTINFO, &on, 1) == -1 && errno == EINVAL);
    CHECK(option(in, 0));
    CHECK(!setsockopt(in, IPPROTO_IP, IP_RECVPKTINFO, &on, sizeof on));
    CHECK(option(in, 1) && option(out, 0));
    CHECK(!setsockopt(tcp, IPPROTO_IP, IP_RECVPKTINFO, &on, sizeof on) && option(tcp, 1));
    // udp_ctloutput dispatches PF_INET6 to ip6_ctloutput, which rejects IPPROTO_IP.
    CHECK(setsockopt(six, IPPROTO_IP, IP_RECVPKTINFO, &on, sizeof on) == -1 && errno == EINVAL);
    socklen_t optlen = sizeof on;
    CHECK(getsockopt(six, IPPROTO_IP, IP_RECVPKTINFO, &on, &optlen) == -1 && errno == EINVAL);
    CHECK(!setsockopt(out, IPPROTO_IP, IP_TTL, &ttl, sizeof ttl));

    enum { info = CMSG_SPACE(sizeof(struct in_pktinfo)), byte = CMSG_SPACE(1) };
    for (int round = 0; round < 3; ++round) {
        if (round == 1) {
            CHECK(!setsockopt(in, IPPROTO_IP, IP_RECVTOS, &on, sizeof on));
            CHECK(!setsockopt(in, IPPROTO_IP, IP_RECVTTL, &on, sizeof on));
        }
        if (round == 2) {
            CHECK(!setsockopt(in, IPPROTO_IP, IP_RECVPKTINFO, &off, sizeof off));
            CHECK(option(in, 0));
        }
        CHECK(sendto(out, "ping", 4, 0, (struct sockaddr *)&to, size) == 4);
        char payload[4];
        struct iovec v = {payload, sizeof payload};
        _Alignas(struct cmsghdr) unsigned char buf[info + 2 * byte + 1];
        memset(buf, 0xcc, sizeof buf);
        struct msghdr msg = {.msg_iov = &v, .msg_iovlen = 1, .msg_control = buf,
                             .msg_controllen = sizeof buf - 1};
        if (!round) {
            // recvit skips copyout_control for NULL, even with nonzero size.
            // With a pointer, len=0 skips the loop, and a short record copies
            // just the requested prefix. MSG_PEEK must leave the packet intact.
            struct msghdr peek = msg;
            peek.msg_control = NULL;
            peek.msg_controllen = 17;
            CHECK(recvmsg(in, &peek, MSG_PEEK) == 4 && !(peek.msg_flags & MSG_CTRUNC) &&
                  peek.msg_controllen == 17);
            peek = msg;
            peek.msg_controllen = 0;
            CHECK(recvmsg(in, &peek, MSG_PEEK) == 4 && !(peek.msg_flags & MSG_CTRUNC) &&
                  !peek.msg_controllen && buf[0] == 0xcc);
            peek = msg;
            peek.msg_controllen = info - 1;
            CHECK(recvmsg(in, &peek, MSG_PEEK) == 4 && (peek.msg_flags & MSG_CTRUNC) &&
                  peek.msg_controllen == info - 1 && buf[info - 1] == 0xcc);
            CHECK(CMSG_FIRSTHDR(&peek)->cmsg_len == info);
        }
        CHECK(recvmsg(in, &msg, 0) == 4 && !memcmp(payload, "ping", 4));
        CHECK(!(msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)));
        CHECK(msg.msg_controllen == (round == 2 ? 0 : info) + (round ? 2 * byte : 0));
        CHECK(buf[msg.msg_controllen] == 0xcc);
        struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
        if (round) {
            CHECK(c && c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_RECVTTL &&
                  c->cmsg_len == CMSG_LEN(1) && *CMSG_DATA(c) == ttl);
            c = CMSG_NXTHDR(&msg, c);
        }
        if (round != 2) {
            struct in_pktinfo pi;
            CHECK(c && c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_RECVPKTINFO &&
                  c->cmsg_len == CMSG_LEN(sizeof pi));
            memcpy(&pi, CMSG_DATA(c), sizeof pi);
            CHECK(pi.ipi_ifindex == index && pi.ipi_spec_dst.s_addr == INADDR_ANY &&
                  pi.ipi_addr.s_addr == to.sin_addr.s_addr);
            c = CMSG_NXTHDR(&msg, c);
        }
        if (round) {
            CHECK(c && c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_RECVTOS &&
                  c->cmsg_len == CMSG_LEN(1));
            c = CMSG_NXTHDR(&msg, c);
        }
        CHECK(!c);
    }
    // IPV6_RECVPKTINFO: the destination of an IPv4 datagram is a mapped address.
    struct sockaddr_in6 any = {.sin6_len = sizeof any, .sin6_family = AF_INET6};
    socklen_t any_size = sizeof any;
    int value = -1;
    optlen = sizeof value;
    CHECK(!setsockopt(six, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof off));
    CHECK(!getsockopt(six, IPPROTO_IPV6, IPV6_RECVPKTINFO, &value, &optlen) && value == 0);
    CHECK(!setsockopt(six, IPPROTO_IPV6, IPV6_RECVPKTINFO, &on, sizeof on));
    CHECK(!getsockopt(six, IPPROTO_IPV6, IPV6_RECVPKTINFO, &value, &optlen) && value == 1);
    CHECK(setsockopt(in, IPPROTO_IPV6, IPV6_RECVPKTINFO, &on, sizeof on) == -1 && errno == EINVAL);
    CHECK(!bind(six, (struct sockaddr *)&any, any_size) && !getsockname(six, (struct sockaddr *)&any, &any_size));
    to.sin_port = any.sin6_port;
    CHECK(sendto(out, "ping", 4, 0, (struct sockaddr *)&to, size) == 4);
    char payload[4];
    struct iovec v = {payload, sizeof payload};
    _Alignas(struct cmsghdr) unsigned char buf[64];
    struct msghdr msg = {.msg_name = &any, .msg_namelen = sizeof any, .msg_iov = &v, .msg_iovlen = 1,
                         .msg_control = buf, .msg_controllen = sizeof buf};
    CHECK(recvmsg(six, &msg, 0) == 4 && !memcmp(payload, "ping", 4) && IN6_IS_ADDR_V4MAPPED(&any.sin6_addr));
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    struct in6_pktinfo pi;
    CHECK(c && c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_PKTINFO && c->cmsg_len == CMSG_LEN(sizeof pi) &&
          !CMSG_NXTHDR(&msg, c));
    memcpy(&pi, CMSG_DATA(c), sizeof pi);
    CHECK(pi.ipi6_ifindex == index && IN6_IS_ADDR_V4MAPPED(&pi.ipi6_addr) && !memcmp(&pi.ipi6_addr.s6_addr[12], &to.sin_addr, 4));
    close(in); close(out); close(tcp); close(six);
    puts("UDP pktinfo: loopback index, zero spec_dst, 127.0.0.1, TTL/info/TOS, disable, IPv6 EINVAL and mapped IPv6 info verified");
    return 0;
}
