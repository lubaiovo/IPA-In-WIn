// Run only with --network and without --local-network. The runner must
// confine every listener below to the Windows loopback interfaces.
#define __APPLE_USE_RFC_3542 1
#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "local network line %d: %s (errno %d)\n", __LINE__, #expr, errno); \
    exit(1); } } while (0)
#define SA(x) ((struct sockaddr *)&(x))

static unsigned index4;
static struct in_addr self;
static struct sockaddr_in v4(uint32_t ip, uint16_t port) {
    struct sockaddr_in a = {sizeof a, AF_INET, port, {ip}};
    return a;
}
static void ready(int fd) {
    struct pollfd p = {fd, POLLIN, 0};
    CHECK(poll(&p, 1, 2000) == 1 && (p.revents & POLLIN));
}
static struct sockaddr_in name(int fd, int peer) {
    struct sockaddr_in a;
    socklen_t n = sizeof a;
    CHECK(!(peer ? getpeername(fd, SA(a), &n) : getsockname(fd, SA(a), &n)));
    CHECK(n == sizeof a && a.sin_family == AF_INET && a.sin_port);
    return a;
}
static void option(int fd, int level, int key) {
    int on = 1;
    CHECK(!setsockopt(fd, level, key, &on, sizeof on));
}
static int bound(int type, uint32_t ip, uint16_t port, int reuse, int error) {
    int fd = socket(AF_INET, type, 0);
    CHECK(fd >= 0);
    if (reuse) option(fd, SOL_SOCKET, reuse);
    struct sockaddr_in a = v4(ip, port);
    int r = bind(fd, SA(a), sizeof a);
    if (error) {
        CHECK(r == -1 && errno == error);
        close(fd);
        return -1;
    }
    CHECK(!r && name(fd, 0).sin_addr.s_addr == ip);
    return fd;
}
static void stream(int listener, uint16_t port, uint32_t ip, int six, int mapped_client) {
    int client = socket(mapped_client ? AF_INET6 : AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = v4(ip, port);
    struct sockaddr_in6 b = {sizeof b, AF_INET6, port};
    b.sin6_addr.s6_addr[10] = b.sin6_addr.s6_addr[11] = 255;
    memcpy(&b.sin6_addr.s6_addr[12], &ip, 4);
    CHECK(!connect(client, mapped_client ? SA(b) : SA(a), mapped_client ? sizeof b : sizeof a));
    uint16_t source;
    if (mapped_client) {
        struct sockaddr_in6 got;
        socklen_t n = sizeof got;
        CHECK(!getpeername(client, SA(got), &n) && got.sin6_port == port && IN6_ARE_ADDR_EQUAL(&got.sin6_addr, &b.sin6_addr));
        CHECK(!getsockname(client, SA(got), &n) && IN6_ARE_ADDR_EQUAL(&got.sin6_addr, &b.sin6_addr));
        source = got.sin6_port;
    } else {
        CHECK(name(client, 1).sin_addr.s_addr == ip && name(client, 1).sin_port == port);
        CHECK(name(client, 0).sin_addr.s_addr == ip);
        source = name(client, 0).sin_port;
    }
    CHECK(write(client, "x", 1) == 1);
    ready(listener);
    struct sockaddr_in6 peer;
    socklen_t n = sizeof peer;
    int child = accept(listener, SA(peer), &n);
    CHECK(child >= 0);
    if (six) {
        CHECK(n == sizeof peer && peer.sin6_port == source && IN6_ARE_ADDR_EQUAL(&peer.sin6_addr, &b.sin6_addr));
        CHECK(!getsockname(child, SA(peer), &n) && peer.sin6_port == port && IN6_ARE_ADDR_EQUAL(&peer.sin6_addr, &b.sin6_addr));
    } else {
        struct sockaddr_in *from = (struct sockaddr_in *)&peer;
        CHECK(n == sizeof *from && from->sin_addr.s_addr == ip && from->sin_port == source);
        CHECK(name(child, 1).sin_addr.s_addr == ip && name(child, 0).sin_addr.s_addr == ip && name(child, 0).sin_port == port);
    }
    char x;
    CHECK(read(child, &x, 1) == 1 && x == 'x');
    close(child);
    close(client);
}
static void datagrams(uint32_t bind_ip, int connected) {
    int server = bound(SOCK_DGRAM, bind_ip, 0, 0, 0);
    int client = bound(SOCK_DGRAM, INADDR_ANY, 0, 0, 0);
    uint16_t port = name(server, 0).sin_port, source = name(client, 0).sin_port;
    struct sockaddr_in dest = v4(self.s_addr, port);
    option(server, IPPROTO_IP, IP_RECVPKTINFO);
    if (connected) {
        CHECK(!connect(client, SA(dest), sizeof dest));
        CHECK(name(client, 0).sin_addr.s_addr == self.s_addr && name(client, 1).sin_addr.s_addr == self.s_addr);
        CHECK(sendto(client, "hi", 2, 0, SA(dest), sizeof dest) == -1 && errno == EISCONN);
        CHECK(send(client, "hi", 2, 0) == 2);
    } else {
        CHECK(sendto(client, "hi", 2, 0, SA(dest), sizeof dest) == 2);
        CHECK(!name(client, 0).sin_addr.s_addr);
    }
    ready(server);
    char bytes[2];
    struct sockaddr_in from;
    socklen_t n = sizeof from;
    CHECK(recvfrom(server, bytes, 1, MSG_PEEK, SA(from), &n) == 1 && from.sin_addr.s_addr == self.s_addr && from.sin_port == source);
    struct iovec iov = {bytes, 2};
    _Alignas(struct cmsghdr) char control[128];
    struct msghdr msg = {&from, sizeof from, &iov, 1, control, sizeof control, 0};
    CHECK(recvmsg(server, &msg, 0) == 2 && !memcmp(bytes, "hi", 2));
    CHECK(from.sin_port == source && from.sin_addr.s_addr == self.s_addr);
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    CHECK(c && c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_RECVPKTINFO);
    struct in_pktinfo info;
    memcpy(&info, CMSG_DATA(c), sizeof info);
    CHECK(info.ipi_addr.s_addr == self.s_addr && info.ipi_ifindex == index4 && !info.ipi_spec_dst.s_addr);
    CHECK(sendto(server, "ok", 2, 0, SA(from), n) == 2);
    close(server);
    ready(client);
    CHECK(recvfrom(client, bytes, 2, 0, SA(from), &n) == 2 && !memcmp(bytes, "ok", 2));
    CHECK(from.sin_addr.s_addr == self.s_addr && from.sin_port == port);
    close(client);
}
// A dual wildcard can receive from both Winsock families and the local
// adapter queue. A later arrival cannot replace a successful native peek.
static void mixed(int u, uint16_t port, int ipv6) {
    int v4fd = bound(SOCK_DGRAM, htonl(INADDR_LOOPBACK), 0, 0, 0);
    int v6fd = socket(AF_INET6, SOCK_DGRAM, 0);
    struct sockaddr_in6 dest6 = {sizeof dest6, AF_INET6, port, 0, IN6ADDR_LOOPBACK_INIT};
    struct sockaddr_in dest4 = v4(htonl(INADDR_LOOPBACK), port);
    if (ipv6) CHECK(v6fd >= 0 && sendto(v6fd, "six", 3, 0, SA(dest6), sizeof dest6) == 3);
    else CHECK(sendto(v4fd, "one", 3, 0, SA(dest4), sizeof dest4) == 3);
    ready(u);
    char buf[8];
    CHECK(recv(u, buf, 1, MSG_PEEK) == 1 && buf[0] == (ipv6 ? 's' : 'o'));
    CHECK(sendto(v4fd, "four", 4, 0, SA(dest4), sizeof dest4) == 4);
    if (index4) {
        int local = bound(SOCK_DGRAM, 0, 0, 0, 0);
        struct sockaddr_in dest = v4(self.s_addr, port);
        CHECK(sendto(local, "local", 5, 0, SA(dest), sizeof dest) == 5);
        close(local);
    }
    int n;
    CHECK(!ioctl(u, FIONREAD, &n) && n == 3);
    CHECK(recv(u, buf, sizeof buf, 0) == 3 && !memcmp(buf, ipv6 ? "six" : "one", 3));
    int seen = 0;
    for (int i = 0; i < (index4 ? 2 : 1); ++i) {
        ready(u);
        CHECK(!ioctl(u, FIONREAD, &n) && (n == 4 || n == 5));
        CHECK(recv(u, buf, sizeof buf, 0) == n && !memcmp(buf, n == 4 ? "four" : "local", n));
        seen |= 1 << n;
    }
    CHECK(seen == ((1 << 4) | (index4 ? 1 << 5 : 0)));
    close(v6fd);
    close(v4fd);
}
static void arrivals(int pause) { // sowakeup: each datagram is an event, also behind an unread one
    int in = bound(SOCK_DGRAM, htonl(INADDR_LOOPBACK), 0, 0, 0), out = socket(AF_INET, SOCK_DGRAM, 0), kq = kqueue();
    struct sockaddr_in to = name(in, 0);
    struct kevent ev;
    EV_SET(&ev, in, EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, NULL);
    CHECK(!kevent(kq, &ev, 1, NULL, 0, NULL));
    if (pause) {
        struct timespec wait = {2, 0}, quiet = {0, 100000000};
        CHECK(sendto(out, "", 0, 0, SA(to), sizeof to) == 0);
        CHECK(kevent(kq, NULL, 0, &ev, 1, &wait) == 1 && ev.data == 0);
        CHECK(!kevent(kq, NULL, 0, &ev, 1, &quiet));
        // Another empty record changes neither FIONREAD nor the head.
        CHECK(sendto(out, "", 0, 0, SA(to), sizeof to) == 0);
        CHECK(kevent(kq, NULL, 0, &ev, 1, &wait) == 1 && ev.data == 0);
        CHECK(!kevent(kq, NULL, 0, &ev, 1, &quiet));
        char c;
        CHECK(recv(in, &c, 1, MSG_DONTWAIT) == 0);
        CHECK(recv(in, &c, 1, MSG_DONTWAIT) == 0);
    }
    for (int i = 0; i < 3; ++i) {
        struct timespec wait = {2, 0}, quiet = {0, 100000000};
        CHECK(sendto(out, "ab", 2, 0, SA(to), sizeof to) == 2);
        CHECK(kevent(kq, NULL, 0, &ev, 1, &wait) == 1 && ev.data >= 2);
        if (pause) CHECK(!kevent(kq, NULL, 0, &ev, 1, &quiet));
    }
    char bytes[4];
    for (int i = 0; i < 3; ++i) CHECK(recv(in, bytes, sizeof bytes, MSG_DONTWAIT) == 2);
    CHECK(recv(in, bytes, sizeof bytes, MSG_DONTWAIT) == -1 && errno == EAGAIN);
    close(kq);
    close(out);
    close(in);
}
static void reuse(int type) {
    // xnu-10002.81.5 in_pcbbind: REUSEADDR turns off wildcard lookup,
    // but the same unicast tuple needs REUSEPORT on both sockets.
    int a = bound(type, 0, 0, SO_REUSEADDR, 0);
    uint16_t port = name(a, 0).sin_port;
    bound(type, 0, port, SO_REUSEADDR, EADDRINUSE);
    bound(type, 0, port, SO_REUSEPORT, EADDRINUSE);
    bound(type, self.s_addr, port, 0, EADDRINUSE);
    int b = bound(type, self.s_addr, port, SO_REUSEADDR, 0);
    if (type == SOCK_STREAM) {
        CHECK(!listen(a, 2) && !listen(b, 2));
        stream(b, port, self.s_addr, 0, 0);
        stream(a, port, htonl(INADDR_LOOPBACK), 0, 0);
    }
    close(b);
    close(a);
}
int main(int argc, char **argv) {
    struct ifaddrs *list;
    CHECK(!getifaddrs(&list));
    for (struct ifaddrs *i = list; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !(i->ifa_flags & IFF_UP) || i->ifa_flags & IFF_LOOPBACK) continue;
        self = ((struct sockaddr_in *)i->ifa_addr)->sin_addr;
        index4 = if_nametoindex(i->ifa_name);
        if (!strcmp(i->ifa_name, "en0")) break;
    }
    freeifaddrs(list);
    int s = bound(SOCK_STREAM, 0, 0, 0, 0);
    CHECK(!listen(s, 4) && !name(s, 0).sin_addr.s_addr);
    stream(s, name(s, 0).sin_port, htonl(INADDR_LOOPBACK), 0, 0);
    if (index4) stream(s, name(s, 0).sin_port, self.s_addr, 0, 0);
    int six = socket(AF_INET6, SOCK_STREAM, 0);
    struct sockaddr_in6 any = {sizeof any, AF_INET6};
    socklen_t n = sizeof any;
    CHECK(!listen(six, 4) && !getsockname(six, SA(any), &n) && any.sin6_port && IN6_IS_ADDR_UNSPECIFIED(&any.sin6_addr));
    int u = socket(AF_INET6, SOCK_DGRAM, 0);
    struct sockaddr_in6 v6 = {sizeof v6, AF_INET6};
    CHECK(!bind(u, SA(v6), sizeof v6) && !getsockname(u, SA(v6), &n) && IN6_IS_ADDR_UNSPECIFIED(&v6.sin6_addr));
    const uint16_t udp_port = v6.sin6_port;
    if (index4) {
        int out = socket(AF_INET, SOCK_DGRAM, 0);
        struct sockaddr_in dest = v4(self.s_addr, v6.sin6_port);
        CHECK(sendto(out, "6", 1, 0, SA(dest), sizeof dest) == 1);
        ready(u);
        char byte;
        CHECK(recvfrom(u, &byte, 1, 0, SA(v6), &n) == 1 && byte == '6' && IN6_IS_ADDR_V4MAPPED(&v6.sin6_addr));
        CHECK(!memcmp(&v6.sin6_addr.s6_addr[12], &self, 4));
        CHECK(sendto(u, "4", 1, 0, SA(v6), n) == 1);
        ready(out);
        CHECK(recv(out, &byte, 1, 0) == 1 && byte == '4');
        close(out);
    }
    mixed(u, udp_port, argc < 2 || strcmp(argv[1], "v4-only"));
    usleep(400000); // verify_local_network.py samples Windows TCP and UDP owner tables here.
    close(u);
    close(s);
    stream(six, any.sin6_port, htonl(INADDR_LOOPBACK), 1, 0);
    if (index4) stream(six, any.sin6_port, self.s_addr, 1, 1);
    close(six);
    if (!index4) {
        puts("SKIP no non-loopback IPv4 address");
        return 0;
    }
    arrivals(0);
    arrivals(1);
    datagrams(INADDR_ANY, 0);
    datagrams(self.s_addr, 1);
    reuse(SOCK_STREAM);
    reuse(SOCK_DGRAM);
    int udp = bound(SOCK_DGRAM, 0, 0, SO_REUSEPORT, 0);
    int shared = bound(SOCK_DGRAM, 0, name(udp, 0).sin_port, SO_REUSEPORT, 0);
    struct ip_mreq request = {{inet_addr("239.255.71.9")}, self};
    CHECK(!setsockopt(udp, IPPROTO_IP, IP_ADD_MEMBERSHIP, &request, sizeof request));
    CHECK(setsockopt(udp, IPPROTO_IP, IP_ADD_MEMBERSHIP, &request, sizeof request) == -1 && errno == EADDRINUSE);
    CHECK(!setsockopt(udp, IPPROTO_IP, IP_DROP_MEMBERSHIP, &request, sizeof request));
    close(shared);
    close(udp);
    puts("local network: wildcard, adapter, dual-stack, UDP packet info, membership and reuse verified");
    return 0;
}
