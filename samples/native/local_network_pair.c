// Two processes of one device, online and without --local-network. The runner
// keeps every endpoint on the Windows loopback interfaces, yet both processes
// see the ports of the device under the addresses the other one bound.
// The App runs with the argument serve, the --client-app has none. PAIR_PORT and
// the three ports after it are used. A program of the host may have them on lo0.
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
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "local network pair line %d: %s (errno %d)\n", __LINE__, #expr, errno); \
    exit(1); } } while (0)
#define SA(x) ((struct sockaddr *)&(x))

static struct in_addr self;
static uint16_t base; // host order
enum { any_port, adapter_port, dual_port, datagram_port };

static struct sockaddr_in v4(uint32_t ip, int port) {
    struct sockaddr_in a = {sizeof a, AF_INET, htons(base + port), {ip}};
    return a;
}
static int bound(int type, uint32_t ip, int port) {
    int fd = socket(AF_INET, type, 0);
    struct sockaddr_in a = v4(ip, port);
    CHECK(fd >= 0);
    if (bind(fd, SA(a), sizeof a)) {
        int e = errno;
        close(fd);
        errno = e;
        return -1;
    }
    return fd;
}
static void readable(int fd) {
    struct pollfd p = {fd, POLLIN, 0};
    CHECK(poll(&p, 1, 5000) == 1 && (p.revents & POLLIN));
}
static void serve(void) {
    int any = bound(SOCK_STREAM, INADDR_ANY, any_port), dgram = bound(SOCK_DGRAM, INADDR_ANY, datagram_port);
    int adapter = bound(SOCK_STREAM, self.s_addr, adapter_port);
    int dual = socket(AF_INET6, SOCK_STREAM, 0);
    struct sockaddr_in6 a = {sizeof a, AF_INET6, htons(base + dual_port)};
    CHECK(any >= 0 && dgram >= 0 && adapter >= 0 && dual >= 0 && !bind(dual, SA(a), sizeof a));
    int kq = kqueue(), fds[] = {any, adapter, dual, dgram};
    for (int i = 0; i < 4; ++i) {
        CHECK(fds[i] == dgram || !listen(fds[i], 8));
        struct kevent add;
        EV_SET(&add, fds[i], EVFILT_READ, EV_ADD, 0, 0, NULL);
        CHECK(!kevent(kq, &add, 1, NULL, 0, NULL));
    }
    for (;;) {
        struct kevent ev;
        CHECK(kevent(kq, NULL, 0, &ev, 1, NULL) == 1);
        const int fd = (int)ev.ident;
        struct sockaddr_storage peer[2]; // the peer, the local address
        socklen_t n = sizeof peer[0], m = sizeof peer[1];
        memset(peer, 0, sizeof peer);
        char c;
        if (fd == dgram) { // answer with the source
            CHECK(recvfrom(fd, &c, 1, 0, SA(peer[0]), &n) == 1);
            CHECK(sendto(fd, peer, sizeof peer[0], 0, SA(peer[0]), n) == sizeof peer[0]);
            continue;
        }
        int child = accept(fd, SA(peer[0]), &n);
        CHECK(child >= 0 && !getsockname(child, SA(peer[1]), &m));
        const ssize_t got = read(child, &c, 1);
        CHECK(got >= 0);
        if (!got) { // the first probe of the client
            close(child);
            continue;
        }
        if (c == 'c') close(adapter);
        if (c == 'q') {
            // kern_exit.c proc_exit: let fdt_invalidate release the
            // listeners, the datagram socket and the accepted stream.
            _exit(0);
        }
        CHECK(write(child, peer, sizeof peer) == sizeof peer);
        close(child);
    }
}
static int reach(uint32_t ip, int port, int mapped) { // a connected socket, or -1
    int fd = socket(mapped ? AF_INET6 : AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = v4(ip, port);
    struct sockaddr_in6 b = {sizeof b, AF_INET6, a.sin_port};
    b.sin6_addr.s6_addr[10] = b.sin6_addr.s6_addr[11] = 255;
    memcpy(&b.sin6_addr.s6_addr[12], &ip, 4);
    if (!connect(fd, mapped ? SA(b) : SA(a), mapped ? sizeof b : sizeof a)) return fd;
    CHECK(errno == ECONNREFUSED);
    close(fd);
    return -1;
}
static void stream(uint32_t ip, int port, int mapped, char what) {
    int fd = reach(ip, port, mapped);
    CHECK(fd >= 0);
    struct sockaddr_storage names[2] = {{0}}, seen[2];
    socklen_t n = sizeof names[0], m = sizeof names[1];
    CHECK(!getsockname(fd, SA(names[0]), &n) && !getpeername(fd, SA(names[1]), &m));
    CHECK(write(fd, &what, 1) == 1);
    CHECK(recv(fd, seen, sizeof seen, MSG_WAITALL) == sizeof seen);
    const int family = port == dual_port ? AF_INET6 : AF_INET;
    for (int i = 0; i < 2; ++i) {
        CHECK(names[i].ss_family == (mapped ? AF_INET6 : AF_INET) && seen[i].ss_family == family);
        const struct sockaddr_in6 *x = (void *)&names[i], *y = (void *)&seen[i];
        CHECK(x->sin6_port == y->sin6_port);
        CHECK(!memcmp(mapped ? (void *)&x->sin6_addr.s6_addr[12] : (void *)&((struct sockaddr_in *)x)->sin_addr, &ip, 4));
        CHECK(!memcmp(family == AF_INET6 ? (void *)&y->sin6_addr.s6_addr[12] : (void *)&((struct sockaddr_in *)y)->sin_addr, &ip, 4));
    }
    close(fd);
}
static void datagram(uint32_t ip, int connected) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in to = v4(ip, datagram_port), from, name;
    if (connected) CHECK(!connect(fd, SA(to), sizeof to) && send(fd, "x", 1, 0) == 1);
    else CHECK(sendto(fd, "x", 1, 0, SA(to), sizeof to) == 1);
    readable(fd); // the other process wakes this one
    struct sockaddr_storage seen;
    socklen_t n = sizeof from, m = sizeof name;
    CHECK(recvfrom(fd, &seen, sizeof seen, 0, SA(from), &n) == sizeof seen);
    CHECK(from.sin_addr.s_addr == ip && from.sin_port == to.sin_port && !getsockname(fd, SA(name), &m));
    const struct sockaddr_in *source = (void *)&seen;
    CHECK(source->sin_addr.s_addr == ip && source->sin_port == name.sin_port);
    close(fd);
}
static void client(void) {
    const uint32_t lo = htonl(INADDR_LOOPBACK);
    int fd = -1;
    for (int i = 0; i < 200 && fd < 0; ++i) {
        // The dual listener is the last one that starts.
        if ((fd = reach(self.s_addr, dual_port, 0)) < 0) usleep(50000);
    }
    CHECK(fd >= 0);
    close(fd);
    const uint32_t addresses[] = {self.s_addr, lo};
    for (int i = 0; i < 2; ++i) {
        stream(addresses[i], any_port, 0, 'x');
        stream(addresses[i], dual_port, 0, 'x');
        stream(addresses[i], dual_port, 1, 'x');
        datagram(addresses[i], 0);
        datagram(addresses[i], 1);
    }
    stream(self.s_addr, adapter_port, 0, 'x');
    CHECK(reach(lo, adapter_port, 0) < 0);
    // in_pcbbind: the ports belong to the device, not to the process.
    CHECK(bound(SOCK_STREAM, INADDR_ANY, any_port) < 0 && errno == EADDRINUSE);
    CHECK(bound(SOCK_STREAM, self.s_addr, adapter_port) < 0 && errno == EADDRINUSE);
    CHECK(bound(SOCK_DGRAM, INADDR_ANY, datagram_port) < 0 && errno == EADDRINUSE);
    puts("streams, datagrams and conflicts between two processes verified");
    fflush(stdout);
    // A close releases them for the other process.
    stream(self.s_addr, any_port, 0, 'c');
    CHECK(reach(self.s_addr, adapter_port, 0) < 0);
    CHECK((fd = bound(SOCK_STREAM, self.s_addr, adapter_port)) >= 0);
    close(fd);
    CHECK((fd = reach(self.s_addr, any_port, 0)) >= 0 && write(fd, "q", 1) == 1);
    char c;
    CHECK(read(fd, &c, 1) <= 0);
    close(fd);
    for (int i = 0; i < 40 && (fd = bound(SOCK_STREAM, INADDR_ANY, any_port)) < 0; ++i) usleep(50000);
    CHECK(fd >= 0);
    int u = bound(SOCK_DGRAM, INADDR_ANY, datagram_port);
    CHECK(u >= 0);
    close(u);
    close(fd);
    puts("ports released by close and process exit");
}
int main(int argc, char **argv) {
    const char *port = getenv("PAIR_PORT");
    CHECK(port && (base = (uint16_t)atoi(port)));
    const int server = argc > 1 && !strcmp(argv[1], "serve");
    struct ifaddrs *list;
    CHECK(!getifaddrs(&list));
    for (struct ifaddrs *i = list; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !(i->ifa_flags & IFF_UP) || i->ifa_flags & IFF_LOOPBACK) continue;
        self = ((struct sockaddr_in *)i->ifa_addr)->sin_addr;
        if (!strcmp(i->ifa_name, "en0")) break;
    }
    freeifaddrs(list);
    if (!self.s_addr) {
        if (!server) puts("SKIP no non-loopback IPv4 address");
        else for (;;) pause();
        return 0;
    }
    if (server) serve();
    client();
    return 0;
}
