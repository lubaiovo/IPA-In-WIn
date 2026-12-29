// All guest endpoints bind explicitly to lo0, including on the old runner.
// IPA_TEST_LOOPBACK_FLOWS routes the client's sendto through outgoing().
// Timing uses host peers to keep the runner worker population constant.
// For correctness the guest echo peers use connected, addressless send.
#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "udp flows line %d: %s (errno %d)\n", __LINE__, #x, errno); \
    exit(1); } } while (0)
#define SA(a) ((struct sockaddr *)&(a))
enum { limit = 256 };
struct endpoint {
    int fd;
    struct sockaddr_in addr;
};
static struct endpoint client, peers[limit + 3];
static uint16_t sources[limit + 3];

static struct endpoint open_udp(void) {
    struct endpoint e = {socket(AF_INET, SOCK_DGRAM, 0), {sizeof e.addr, AF_INET}};
    CHECK(e.fd >= 0);
    e.addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(!bind(e.fd, SA(e.addr), sizeof e.addr));
    socklen_t n = sizeof e.addr;
    CHECK(!getsockname(e.fd, SA(e.addr), &n) && e.addr.sin_port);
    CHECK(e.addr.sin_addr.s_addr == htonl(INADDR_LOOPBACK));
    struct timeval t = {2, 0};
    CHECK(!setsockopt(e.fd, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof t));
    return e;
}
static void prime(int i) {
    struct endpoint *p = &peers[i];
    CHECK(sendto(client.fd, "p", 1, 0, SA(p->addr), sizeof p->addr) == 1);
    struct sockaddr_in a;
    socklen_t n = sizeof a;
    char c;
    CHECK(recvfrom(p->fd, &c, 1, 0, SA(a), &n) == 1 && c == 'p');
    CHECK(n == sizeof a && a.sin_addr.s_addr == htonl(INADDR_LOOPBACK));
    CHECK(a.sin_port && a.sin_port != client.addr.sin_port);
    if (i < limit)
        for (int j = 0; j < i; ++j) CHECK(sources[j] != a.sin_port);
    sources[i] = a.sin_port;
    CHECK(!connect(p->fd, SA(a), sizeof a));
}
static void start(int n) {
    client = open_udp();
    for (int i = 0; i < n; i++) {
        peers[i] = open_udp();
        prime(i);
    }
}
static void stop(int n) {
    for (int i = 0; i < n; i++) close(peers[i].fd);
    close(client.fd);
}
struct payload { unsigned peer, sequence; uint16_t port; char padding[54]; };
static void exchange(int first, int count, unsigned seq) {
    struct payload msg = {0, seq, client.addr.sin_port, {0}};
    for (int i = first; i < first + count; ++i) {
        msg.peer = i;
        CHECK(sendto(client.fd, &msg, sizeof msg, 0, SA(peers[i].addr), sizeof peers[i].addr) == sizeof msg);
    }
    unsigned char seen[limit] = {0};
    for (int i = 0; i < count; ++i) {
        struct sockaddr_in from;
        socklen_t n = sizeof from;
        CHECK(recvfrom(client.fd, &msg, sizeof msg, 0, SA(from), &n) == sizeof msg);
        CHECK(msg.sequence == seq && msg.peer >= first && msg.peer < first + count && !seen[msg.peer]++);
        CHECK(from.sin_port == peers[msg.peer].addr.sin_port && from.sin_addr.s_addr == htonl(INADDR_LOOPBACK));
    }
}
static void measure(int n, int batch, unsigned packets) {
    const unsigned rounds = packets / batch;
    exchange(0, n, 0); // establish every flow before timing
    const uint64_t t = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    for (unsigned i = 0; i < rounds; ++i) exchange((i * batch) % n, batch, i);
    const uint64_t dt = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t;
    printf("udp peers=%d batch=%d us/packet=%.4f\n",
           n, batch, (double)dt / (2000.0 * rounds * batch));
}
static void check_head(int kq, int length) {
    struct pollfd p = {client.fd, POLLIN, 0};
    CHECK(poll(&p, 1, 2000) == 1 && (p.revents & POLLIN));
    int n = -1;
    CHECK(!ioctl(client.fd, FIONREAD, &n) && n == length);
    socklen_t size = sizeof n;
    CHECK(!getsockopt(client.fd, SOL_SOCKET, SO_NREAD, &n, &size) && n == length);
    struct kevent ev;
    struct timespec t = {2, 0};
    CHECK(kevent(kq, NULL, 0, &ev, 1, &t) == 1 && ev.filter == EVFILT_READ && ev.data == length);
}
static void check_order(void) {
    start(2);
    char buf[16];
    struct sockaddr_in from;
    socklen_t size = sizeof from;
    CHECK(send(peers[0].fd, "first", 5, 0) == 5);
    // No prior poll or FIONREAD. The next arrival cannot preempt this
    // record, even if a fresh snapshot would pick a different source.
    CHECK(recvfrom(client.fd, buf, 1, MSG_PEEK, SA(from), &size) == 1 && buf[0] == 'f');
    CHECK(from.sin_port == peers[0].addr.sin_port);
    CHECK(send(peers[1].fd, "second", 6, 0) == 6);
    int kq = kqueue();
    struct kevent add;
    EV_SET(&add, client.fd, EVFILT_READ, EV_ADD, 0, 0, NULL);
    CHECK(kq >= 0 && !kevent(kq, &add, 1, NULL, 0, NULL));
    check_head(kq, 5);
    CHECK(recvfrom(client.fd, buf, sizeof buf, 0, SA(from), &size) == 5 && !memcmp(buf, "first", 5));
    CHECK(from.sin_port == peers[0].addr.sin_port);
    check_head(kq, 6);
    CHECK(recv(client.fd, buf, sizeof buf, 0) == 6 && !memcmp(buf, "second", 6));
    CHECK(send(peers[0].fd, "", 0, 0) == 0);
    CHECK(send(peers[0].fd, "a", 1, 0) == 1);
    check_head(kq, 0);
    CHECK(recv(client.fd, buf, sizeof buf, MSG_PEEK) == 0);
    CHECK(recv(client.fd, buf, sizeof buf, 0) == 0);
    check_head(kq, 1);
    CHECK(recv(client.fd, buf, sizeof buf, 0) == 1 && buf[0] == 'a');
    // With both sources backlogged, neither may monopolize two rounds.
    for (int i = 0; i < 16; ++i) {
        CHECK(send(peers[0].fd, "a", 1, 0) == 1);
        CHECK(send(peers[1].fd, "bb", 2, 0) == 2);
    }
    for (int i = 0; i < 16; ++i) {
        int mask = 0;
        for (int j = 0; j < 2; ++j) {
            int length;
            CHECK(!ioctl(client.fd, FIONREAD, &length) && (length == 1 || length == 2));
            check_head(kq, length);
            CHECK(recv(client.fd, buf, sizeof buf, 0) == length && buf[0] == (length == 1 ? 'a' : 'b'));
            mask |= length;
        }
        CHECK(mask == 3);
    }
    CHECK(recv(client.fd, buf, sizeof buf, MSG_DONTWAIT) == -1 && errno == EAGAIN);
    close(kq);
    stop(2);
}
static void check_capacity(void) {
    start(limit);
    // Exercise the grouped path after clearing the initial registration
    // events. Repeated peeks and short reads must leave other groups ready.
    char bytes[8];
    CHECK(recv(client.fd, bytes, sizeof bytes, MSG_DONTWAIT) == -1 && errno == EAGAIN);
    for (int i = 0; i < 8; ++i) {
        CHECK(send(peers[0].fd, "aa", 2, 0) == 2);
        CHECK(send(peers[limit-1].fd, "bbb", 3, 0) == 3);
    }
    usleep(10000);
    for (int i = 0; i < 8; ++i) {
        int total = 0;
        for (int j = 0; j < 2; ++j) {
            int size = 0;
            CHECK(!ioctl(client.fd, FIONREAD, &size) && (size == 2 || size == 3));
            CHECK(recv(client.fd, bytes, 1, MSG_PEEK) == 1 && bytes[0] == (size == 2 ? 'a' : 'b'));
            CHECK(recv(client.fd, bytes, 1, 0) == 1 && bytes[0] == (size == 2 ? 'a' : 'b'));
            total += size;
        }
        CHECK(total == 5);
    }
    peers[limit] = open_udp();
    for (int i = 0; i < limit; ++i) CHECK(send(peers[i].fd, &i, i ? sizeof i : 0, 0) == (i ? sizeof i : 0));
    // udp_usrreq.c udp_input: one receive buffer for all peers. Unread
    // records (also the empty one) never keep a PCB from sending, and none
    // is lost for a new peer. Let lo0 finish delivering the last sends.
    usleep(10000);
    prime(limit);
    int head = 0, second = -1, third = -1;
    ssize_t first = recv(client.fd, &head, sizeof head, MSG_PEEK);
    CHECK(first == (head ? sizeof head : 0));
    peers[limit + 1] = open_udp();
    prime(limit + 1); // after a peek: the head stays
    unsigned char seen[limit] = {0};
    for (int i = 0; i < limit; ++i) {
        int id = 0;
        struct sockaddr_in from;
        socklen_t size = sizeof from;
        ssize_t n = recvfrom(client.fd, &id, sizeof id, 0, SA(from), &size);
        CHECK(n == (id ? sizeof id : 0) && id >= 0 && id < limit && !seen[id]++);
        CHECK(from.sin_port == peers[id].addr.sin_port && from.sin_addr.s_addr == htonl(INADDR_LOOPBACK));
        if (!i) CHECK(id == head);
        // Peers 1 and 2 were the oldest, so their flows have gone.
        if (id == 1 || id == 2) continue;
        if (second < 0) second = id;
        else if (third < 0) third = id;
    }
    char c;
    for (int i = limit; i < limit + 2; ++i) {
        CHECK(send(peers[i].fd, "x", 1, 0) == 1);
        CHECK(recv(client.fd, &c, 1, 0) == 1 && c == 'x');
    }
    // Refresh the flow that was read first by sending on it. The next one
    // should now release its lo0 source port.
    CHECK(sendto(client.fd, "t", 1, 0, SA(peers[second].addr), sizeof peers[second].addr) == 1);
    CHECK(recv(peers[second].fd, &c, 1, 0) == 1 && c == 't');
    struct endpoint more = open_udp();
    CHECK(sendto(client.fd, "n", 1, 0, SA(more.addr), sizeof more.addr) == 1);
    CHECK(recv(more.fd, &c, 1, 0) == 1 && c == 'n');
    struct sockaddr_in released = client.addr;
    released.sin_port = sources[third];
    int probe = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(probe >= 0 && !bind(probe, SA(released), sizeof released));
    close(probe);
    close(more.fd);
    stop(limit + 2);
}
static void check_edges(int count) {
    start(count);
    int kq = kqueue();
    struct kevent ev;
    EV_SET(&ev, client.fd, EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, NULL);
    CHECK(kq >= 0 && !kevent(kq, &ev, 1, NULL, 0, NULL));
    // A new record on another transport and a zero-byte record on
    // the same one both wake the reader without changing its head.
    const int sizes[] = {2, 3, 0, 1};
    for (int i = 0; i < 4; ++i) {
        struct timespec wait = {1, 0}, quiet = {0, 50000000};
        CHECK(send(peers[i == 1 ? count - 1 : 0].fd, "abc", sizes[i], 0) == sizes[i]);
        CHECK(kevent(kq, NULL, 0, &ev, 1, &wait) == 1 && ev.data == 2);
        CHECK(!kevent(kq, NULL, 0, &ev, 1, &quiet));
        char buf[4];
        CHECK(recv(client.fd, buf, sizeof buf, MSG_PEEK | MSG_DONTWAIT) == 2 && !memcmp(buf, "ab", 2));
    }
    for (int i = 0; i < 4; ++i) {
        char buf[4];
        CHECK(recv(client.fd, buf, sizeof buf, MSG_DONTWAIT) == sizes[i]);
    }
    close(kq);
    stop(count);
}
static void check_active(void) {
    start(limit);
    peers[limit] = open_udp();
    struct sockaddr_in *current = &peers[0].addr, *extra = &peers[limit].addr;
    CHECK(!connect(client.fd, SA(*current), sizeof *current));
    CHECK(sendto(client.fd, "x", 1, 0, SA(*extra), sizeof *extra) == -1 && errno == EISCONN);
    // Datagrams of the other peers wait in their flows. A connected PCB takes
    // none of them, and they do not keep it from connecting elsewhere.
    for (int i = 1; i < limit; ++i) CHECK(send(peers[i].fd, "n", 1, 0) == 1);
    usleep(10000);
    char c;
    CHECK(recv(client.fd, &c, 1, MSG_DONTWAIT) == -1 && errno == EAGAIN);
    CHECK(!connect(client.fd, SA(*extra), sizeof *extra));
    CHECK(recv(client.fd, &c, 1, MSG_DONTWAIT) == -1 && errno == EAGAIN);
    CHECK(send(client.fd, "a", 1, 0) == 1);
    struct sockaddr_in from;
    socklen_t size = sizeof from;
    CHECK(recvfrom(peers[limit].fd, &c, 1, 0, SA(from), &size) == 1 && c == 'a');
    CHECK(!connect(peers[limit].fd, SA(from), sizeof from) && send(peers[limit].fd, "b", 1, 0) == 1);
    CHECK(recv(client.fd, &c, 1, 0) == 1 && c == 'b');
    stop(limit + 1);
}
int main(int argc, char **argv) {
    if (argc == 2 && (!strcmp(argv[1], "check") || !strcmp(argv[1], "active"))) {
        struct rlimit files;
        CHECK(!getrlimit(RLIMIT_NOFILE, &files));
        if (files.rlim_cur < limit + 16) {
            files.rlim_cur = limit + 16;
            CHECK(!setrlimit(RLIMIT_NOFILE, &files));
        }
        check_active();
        puts("UDP active flow and reconnect verified");
        if (!strcmp(argv[1], "active")) return 0;
        check_edges(12);
        check_edges(64);
        check_order();
        check_capacity();
        puts("UDP flow head, fairness and capacity verified");
        return 0;
    }
    CHECK(argc == 3);
    unsigned packets = (unsigned)atoi(argv[1]);
    CHECK(packets && packets % limit == 0);
    char *port = strtok(argv[2], ",");
    for (int i = 0; i < limit; ++i) {
        CHECK(port && atoi(port) > 0 && atoi(port) <= 65535);
        peers[i].addr = (struct sockaddr_in){sizeof peers[i].addr, AF_INET, htons(atoi(port)), {htonl(INADDR_LOOPBACK)}};
        port = strtok(NULL, ",");
    }
    for (int n = 1; n <= limit; n *= 16) {
        client = open_udp();
        measure(n, 1, packets);
        if (n > 1) measure(n, n, packets);
        close(client.fd);
    }
    return 0;
}
