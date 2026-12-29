// xnu-10002.81.5 bsd/netinet/in_mcast.c, netinet6/in6_mcast.c: the group options
// of a datagram socket; in_pcb.c inp_bindif and in_pcbbind (SO_REUSEPORT);
// ip_input.c ip_savecontrol. The groups are joined on lo0, nothing leaves the device.
#include <arpa/inet.h>
#include <errno.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "multicast line %d: %s (errno %d)\n", __LINE__, #expr, errno); return 1; } } while (0)
#define FAILS(call, code) CHECK((errno = 0, (call) == -1) && errno == (code))

static int set(int fd, int level, int name, const void *value, socklen_t size) { return setsockopt(fd, level, name, value, size); }
static int number(int fd, int level, int name) {
    int value = -1; socklen_t size = sizeof value;
    return getsockopt(fd, level, name, &value, &size) || size != sizeof value ? -1000 - errno : value;
}
static struct sockaddr_in at(const char *host, in_port_t port) {
    struct sockaddr_in a = {sizeof a, AF_INET, port};
    a.sin_addr.s_addr = inet_addr(host);
    return a;
}
static in_port_t port_of(int fd) {
    struct sockaddr_storage a; socklen_t size = sizeof a;
    return getsockname(fd, (struct sockaddr *)&a, &size) ? 0 : ((struct sockaddr_in *)&a)->sin_port;
}

int main(int argc, char **argv) {
    const int online = argc > 1 && !strcmp(argv[1], "online");
    const unsigned lo = if_nametoindex("lo0");
    CHECK(lo);
    const char *group = "239.77.12.9";
    int in = socket(AF_INET, SOCK_DGRAM, 0), out = socket(AF_INET, SOCK_DGRAM, 0), tcp = socket(AF_INET, SOCK_STREAM, 0),
        six = socket(AF_INET6, SOCK_DGRAM, 0);
    CHECK(in >= 0 && out >= 0 && tcp >= 0 && six >= 0);
    const struct timeval wait = {2, 0};
    CHECK(!set(in, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof wait));

    // Defaults, and one byte or an int.
    unsigned char byte = 9; socklen_t size = 1;
    CHECK(!getsockopt(out, IPPROTO_IP, IP_MULTICAST_TTL, &byte, &size) && size == 1 && byte == 1);
    CHECK(number(out, IPPROTO_IP, IP_MULTICAST_TTL) == 1 && number(out, IPPROTO_IP, IP_MULTICAST_LOOP) == 1);
    CHECK(number(out, IPPROTO_IP, IP_MULTICAST_IF) == 0 && number(out, IPPROTO_IP, IP_MULTICAST_IFINDEX) == 0);
    int v = 0;
    CHECK(!set(out, IPPROTO_IP, IP_MULTICAST_LOOP, &v, sizeof v) && number(out, IPPROTO_IP, IP_MULTICAST_LOOP) == 0);
    v = 256; CHECK(!set(out, IPPROTO_IP, IP_MULTICAST_LOOP, &v, sizeof v) && number(out, IPPROTO_IP, IP_MULTICAST_LOOP) == 0);
    byte = 7; CHECK(!set(out, IPPROTO_IP, IP_MULTICAST_LOOP, &byte, 1) && number(out, IPPROTO_IP, IP_MULTICAST_LOOP) == 1);
    v = 256; FAILS(set(out, IPPROTO_IP, IP_MULTICAST_TTL, &v, sizeof v), EINVAL);
    FAILS(set(out, IPPROTO_IP, IP_MULTICAST_TTL, &v, 2), EINVAL);
    byte = 3; CHECK(!set(out, IPPROTO_IP, IP_MULTICAST_TTL, &byte, 1) && number(out, IPPROTO_IP, IP_MULTICAST_TTL) == 3);
    v = 1; FAILS(set(tcp, IPPROTO_IP, IP_MULTICAST_TTL, &v, sizeof v), EOPNOTSUPP);
    FAILS(set(six, IPPROTO_IP, IP_MULTICAST_TTL, &v, sizeof v), EINVAL);
    FAILS(set(out, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, &v, sizeof v), EINVAL);
    FAILS(set(out, IPPROTO_IP, 39, &v, sizeof v), ENOPROTOOPT);
    FAILS(set(six, IPPROTO_IPV6, 100, &v, sizeof v), ENOPROTOOPT);

    // Membership by address.
    struct ip_mreq request = {{inet_addr(group)}, {htonl(INADDR_LOOPBACK)}};
    struct ip_mreq none = {{inet_addr("10.1.2.3")}, {htonl(INADDR_LOOPBACK)}}, away = {{inet_addr(group)}, {inet_addr("203.0.113.9")}};
    FAILS(set(in, IPPROTO_IP, IP_ADD_MEMBERSHIP, &none, sizeof none), EINVAL);
    FAILS(set(in, IPPROTO_IP, IP_ADD_MEMBERSHIP, &away, sizeof away), EADDRNOTAVAIL);
    FAILS(set(in, IPPROTO_IP, IP_ADD_MEMBERSHIP, &request, 4), EINVAL);
    FAILS(set(in, IPPROTO_IP, IP_DROP_MEMBERSHIP, &request, sizeof request), EADDRNOTAVAIL);
    CHECK(!set(in, IPPROTO_IP, IP_ADD_MEMBERSHIP, &request, sizeof request));
    FAILS(set(in, IPPROTO_IP, IP_ADD_MEMBERSHIP, &request, sizeof request), EADDRINUSE);
    request.imr_interface.s_addr = INADDR_ANY; // any membership of the group
    CHECK(!set(in, IPPROTO_IP, IP_DROP_MEMBERSHIP, &request, sizeof request));
    if (!online) FAILS(set(in, IPPROTO_IP, IP_ADD_MEMBERSHIP, &request, sizeof request), EADDRNOTAVAIL); // lo0 is no default

    // By interface index (RFC 3678), with and without a source.
    struct group_req by_index = {lo};
    *(struct sockaddr_in *)&by_index.gr_group = at(group, 5);
    struct group_req nowhere = by_index; nowhere.gr_interface = 60000;
    FAILS(set(in, IPPROTO_IP, MCAST_JOIN_GROUP, &nowhere, sizeof nowhere), EADDRNOTAVAIL);
    CHECK(!set(in, IPPROTO_IP, MCAST_JOIN_GROUP, &by_index, sizeof by_index));
    struct group_source_req from = {lo, by_index.gr_group};
    *(struct sockaddr_in *)&from.gsr_source = at("127.0.0.9", 0);
    FAILS(set(in, IPPROTO_IP, MCAST_JOIN_SOURCE_GROUP, &from, sizeof from), EINVAL);
    FAILS(set(in, IPPROTO_IP, MCAST_UNBLOCK_SOURCE, &from, sizeof from), EADDRNOTAVAIL);
    CHECK(!set(in, IPPROTO_IP, MCAST_BLOCK_SOURCE, &from, sizeof from));
    CHECK(!set(in, IPPROTO_IP, MCAST_UNBLOCK_SOURCE, &from, sizeof from));

    // A datagram to the group, and where it was sent.
    struct sockaddr_in any = at("0.0.0.0", 0);
    int on = 1;
    CHECK(!bind(in, (struct sockaddr *)&any, sizeof any));
    CHECK(!set(in, IPPROTO_IP, IP_RECVDSTADDR, &on, sizeof on) && !set(in, IPPROTO_IP, IP_RECVIF, &on, sizeof on));
    CHECK(number(in, IPPROTO_IP, IP_RECVDSTADDR) == 1 && number(in, IPPROTO_IP, IP_RECVIF) == 1 && number(in, IPPROTO_IP, IP_RECVPKTINFO) == 0);
    struct in_addr self = {htonl(INADDR_LOOPBACK)}, read = {0};
    struct in_addr missing = {inet_addr("203.0.113.9")};
    FAILS(set(out, IPPROTO_IP, IP_MULTICAST_IF, &missing, sizeof missing), EADDRNOTAVAIL);
    CHECK(!set(out, IPPROTO_IP, IP_MULTICAST_IF, &self, sizeof self));
    size = sizeof read;
    CHECK(!getsockopt(out, IPPROTO_IP, IP_MULTICAST_IF, &read, &size) && size == 4 && read.s_addr == self.s_addr);
    CHECK(number(out, IPPROTO_IP, IP_MULTICAST_IFINDEX) == (int)lo);
    struct sockaddr_in to = at(group, port_of(in));
    CHECK(sendto(out, "found", 5, 0, (struct sockaddr *)&to, sizeof to) == 5);
    char data[16]; _Alignas(struct cmsghdr) char control[256];
    struct iovec vector = {data, sizeof data};
    struct msghdr message = {NULL, 0, &vector, 1, control, sizeof control, 0};
    CHECK(recvmsg(in, &message, 0) == 5 && !memcmp(data, "found", 5));
    int records = 0;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&message); c; c = CMSG_NXTHDR(&message, c), ++records) {
        CHECK(c->cmsg_level == IPPROTO_IP);
        if (!records) CHECK(c->cmsg_type == IP_RECVDSTADDR && !memcmp(CMSG_DATA(c), &to.sin_addr, 4));
        else {
            struct sockaddr_dl link; memcpy(&link, CMSG_DATA(c), 12);
            CHECK(c->cmsg_type == IP_RECVIF && link.sdl_family == AF_LINK && link.sdl_index == lo && link.sdl_nlen == 3 && !memcmp(link.sdl_data, "lo0", 3));
        }
    }
    CHECK(records == 2);

    // Two sockets on one port: both opt in, each hears the group, one gets the rest.
    int one = socket(AF_INET, SOCK_DGRAM, 0), two = socket(AF_INET, SOCK_DGRAM, 0), late = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(!set(one, SOL_SOCKET, SO_REUSEPORT, &on, sizeof on) && !set(two, SOL_SOCKET, SO_REUSEPORT, &on, sizeof on));
    CHECK(!set(one, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof wait) && !set(two, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof wait));
    CHECK(!bind(one, (struct sockaddr *)&any, sizeof any));
    struct sockaddr_in shared = at("0.0.0.0", port_of(one)), taken = at("0.0.0.0", port_of(in));
    CHECK(!bind(two, (struct sockaddr *)&shared, sizeof shared) && port_of(two) == port_of(one));
    CHECK(number(two, SOL_SOCKET, SO_REUSEADDR) == 0);
    FAILS(bind(late, (struct sockaddr *)&shared, sizeof shared), EADDRINUSE);
    CHECK(!set(late, SOL_SOCKET, SO_REUSEPORT, &on, sizeof on));
    FAILS(bind(late, (struct sockaddr *)&taken, sizeof taken), EADDRINUSE);
    CHECK(!set(one, IPPROTO_IP, MCAST_JOIN_GROUP, &by_index, sizeof by_index) && !set(two, IPPROTO_IP, MCAST_JOIN_GROUP, &by_index, sizeof by_index));
    to.sin_port = port_of(one);
    CHECK(sendto(out, "both", 4, 0, (struct sockaddr *)&to, sizeof to) == 4);
    CHECK(recv(one, data, sizeof data, 0) == 4 && recv(two, data, sizeof data, 0) == 4);
    struct sockaddr_in direct = at("127.0.0.1", port_of(one));
    CHECK(sendto(out, "one", 3, 0, (struct sockaddr *)&direct, sizeof direct) == 3);
    CHECK(recv(one, data, sizeof data, 0) == 3);

    // IPv6.
    CHECK(number(six, IPPROTO_IPV6, IPV6_MULTICAST_HOPS) == 1 && number(six, IPPROTO_IPV6, IPV6_MULTICAST_LOOP) == 1);
    v = -1; CHECK(!set(six, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, &v, sizeof v) && number(six, IPPROTO_IPV6, IPV6_MULTICAST_HOPS) == 1);
    v = 2; FAILS(set(six, IPPROTO_IPV6, IPV6_MULTICAST_LOOP, &v, sizeof v), EINVAL);
    FAILS(set(six, IPPROTO_IPV6, IPV6_MULTICAST_LOOP, &byte, 1), EINVAL);
    unsigned zero = 0;
    FAILS(set(six, IPPROTO_IPV6, IPV6_MULTICAST_IF, &zero, sizeof zero), EADDRNOTAVAIL);
    CHECK(!set(six, IPPROTO_IPV6, IPV6_MULTICAST_IF, &lo, sizeof lo) && number(six, IPPROTO_IPV6, IPV6_MULTICAST_IF) == (int)lo);
    struct ipv6_mreq request6 = {{{{0xff, 0x01, [15] = 0x77}}}, lo};
    CHECK(!set(six, IPPROTO_IPV6, IPV6_JOIN_GROUP, &request6, sizeof request6));
    FAILS(set(six, IPPROTO_IPV6, IPV6_JOIN_GROUP, &request6, sizeof request6), EADDRINUSE);
    CHECK(!set(six, IPPROTO_IPV6, IPV6_LEAVE_GROUP, &request6, sizeof request6));

    // The interface of a socket.
    CHECK(number(out, IPPROTO_IP, IP_BOUND_IF) == 0);
    unsigned far = 60000;
    FAILS(set(out, IPPROTO_IP, IP_BOUND_IF, &far, sizeof far), ENXIO);
    CHECK(!set(out, IPPROTO_IP, IP_BOUND_IF, &lo, sizeof lo) && number(out, IPPROTO_IP, IP_BOUND_IF) == (int)lo);
    CHECK(sendto(out, "bound", 5, 0, (struct sockaddr *)&direct, sizeof direct) == 5 && recv(one, data, sizeof data, 0) == 5);
    CHECK(!set(out, IPPROTO_IP, IP_BOUND_IF, &zero, sizeof zero) && number(out, IPPROTO_IP, IP_BOUND_IF) == 0);
    CHECK(!set(six, IPPROTO_IPV6, IPV6_BOUND_IF, &lo, sizeof lo) && number(six, IPPROTO_IPV6, IPV6_BOUND_IF) == (int)lo);
    v = IP_PORTRANGE_HIGH; CHECK(!set(tcp, IPPROTO_IP, IP_PORTRANGE, &v, sizeof v) && number(tcp, IPPROTO_IP, IP_PORTRANGE) == v);
    v = 9; FAILS(set(tcp, IPPROTO_IP, IP_PORTRANGE, &v, sizeof v), EINVAL);
    printf("multicast: groups, sources, shared port and bound interface verified\n");
    return 0;
}
