// xnu-10002.81.5 proc_info.c pid_socketinfo, socket_info.c fill_socketinfo,
// fill_common_sockinfo and fill_sockbuf_info: SOCKINFO_TCP for unconnected
// IPv4 and IPv6 sockets, and with "network" for a listening socket and a
// loopback connection with queued data, knotes and a half-close.
// Offsets: sys/proc_info.h on arm64 (proc_fd_socketinfo_layout.c pins 792).
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <unistd.h>

extern int proc_pidfdinfo(int pid, int fd, int flavor, void *buffer, int size);

static unsigned char info[792];
#define U16(o) (*(uint16_t *)(info + (o)))
#define S16(o) (*(int16_t *)(info + (o)))
#define U32(o) (*(uint32_t *)(info + (o)))
#define I32(o) (*(int32_t *)(info + (o)))
#define U64(o) (*(uint64_t *)(info + (o)))
enum {
    SO_SOCKET = 160, SO_PCB = 168, SO_TYPE_AT = 176, SO_PROTOCOL_AT = 180, SO_FAMILY = 184, SO_OPTIONS = 188,
    SO_STATE = 192, SO_QLEN = 194, SO_QLIMIT = 198, SO_ERROR_AT = 202,
    RCV = 208, SND = 232, SB_CC = 0, SB_HIWAT = 4, SB_MBCNT = 8, SB_MBMAX = 12, SB_LOWAT = 16, SB_FLAGS = 20,
    KIND = 256, FPORT = 264, LPORT = 268, GENCNT = 272, INP_FLAGS = 280, VFLAG = 288, TTL = 289,
    FADDR = 296, LADDR = 312, HOPS = 342, TCP_STATE = 344, TIMERS = 348, MSS = 364, TFLAGS = 368, TCPCB = 376,
};

static int failures;
#define EXPECT(c) do { if (!(c)) { fprintf(stderr, "line %d: %s\n", __LINE__, #c); ++failures; } } while (0)
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "line %d: %s errno=%d\n", __LINE__, #c, errno); return 1; } } while (0)

static int query(int fd) {
    memset(info, 0xa5, sizeof info);
    return proc_pidfdinfo(getpid(), fd, 3, info, sizeof info) == (int)sizeof info;
}

static void unconnected(int fd, int family) {
    EXPECT(query(fd));
    EXPECT(I32(KIND) == 2 && I32(SO_TYPE_AT) == SOCK_STREAM && I32(SO_PROTOCOL_AT) == IPPROTO_TCP &&
           I32(SO_FAMILY) == family);
    EXPECT(U64(SO_SOCKET) && U64(SO_PCB) && U64(TCPCB) && U64(SO_SOCKET) != U64(SO_PCB) && U64(SO_PCB) != U64(TCPCB));
    EXPECT(U16(SO_STATE) == 0 && U16(SO_QLEN) == 0 && U16(SO_QLIMIT) == 0 && U16(SO_ERROR_AT) == 0);
    // tcp_attach: tcp_sendspace / tcp_recvspace, SB_AUTOSIZE, SB_RECV; low waters 2048 / 1.
    EXPECT(U32(SND + SB_HIWAT) == 1448 * 256 && U32(RCV + SB_HIWAT) == 1448 * 384);
    EXPECT(U32(SND + SB_MBMAX) == 1448 * 256 * 8 && U32(RCV + SB_MBMAX) == 1448 * 384 * 8);
    EXPECT(U32(SND + SB_LOWAT) == 2048 && U32(RCV + SB_LOWAT) == 1);
    EXPECT(U16(SND + SB_FLAGS) == 0x400 && U16(RCV + SB_FLAGS) == 0x404);
    EXPECT(U32(SND + SB_CC) == 0 && U32(RCV + SB_CC) == 0 && U32(SND + SB_MBCNT) == 0 && U32(RCV + SB_MBCNT) == 0);
    // tcp_newtcpcb: CLOSED, tcp_mssdflt / tcp_v6mssdflt, TF_REQ_SCALE | TF_REQ_TSTMP, no timers.
    EXPECT(I32(TCP_STATE) == 0 && I32(MSS) == (family == AF_INET6 ? 1024 : 512) && U32(TFLAGS) == 0xa0);
    EXPECT(!I32(TIMERS) && !I32(TIMERS + 4) && !I32(TIMERS + 8) && !I32(TIMERS + 12));
    EXPECT(info[VFLAG] == (family == AF_INET6 ? 2 : 1) && info[TTL] == 64 && U32(INP_FLAGS) == 0x800000);
    EXPECT(S16(HOPS) == (family == AF_INET6 ? -1 : 0) && !I32(FPORT) && !I32(LPORT));
}

static int network(void) {
    const int listener = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(listener >= 0);
    struct sockaddr_in address = { .sin_len = sizeof address, .sin_family = AF_INET };
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(bind(listener, (struct sockaddr *)&address, sizeof address) == 0 && listen(listener, 5) == 0);
    socklen_t size = sizeof address;
    CHECK(getsockname(listener, (struct sockaddr *)&address, &size) == 0);
    EXPECT(query(listener));
    EXPECT(I32(TCP_STATE) == 1 && (U16(SO_OPTIONS) & SO_ACCEPTCONN) && U16(SO_QLIMIT) == 5 && U16(SO_QLEN) == 0);
    EXPECT(I32(LPORT) == address.sin_port && !memcmp(info + LADDR + 12, &address.sin_addr, 4));
    EXPECT(U32(INP_FLAGS) == 0x800040); // bind to port 0: INP_ANONPORT

    const int client = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(client >= 0 && connect(client, (struct sockaddr *)&address, sizeof address) == 0);
    struct pollfd ready = { listener, POLLIN, 0 };
    CHECK(poll(&ready, 1, 5000) == 1);
    EXPECT(query(listener) && U16(SO_QLEN) == 1);
    struct sockaddr_in local;
    size = sizeof local;
    CHECK(getsockname(client, (struct sockaddr *)&local, &size) == 0);
    EXPECT(query(client));
    EXPECT(I32(TCP_STATE) == 4 && U16(SO_STATE) == 0x2 && I32(MSS) > 0);
    EXPECT(I32(FPORT) == address.sin_port && !memcmp(info + FADDR + 12, &address.sin_addr, 4));
    EXPECT(I32(LPORT) == local.sin_port && !memcmp(info + LADDR + 12, &local.sin_addr, 4));
    EXPECT(U32(INP_FLAGS) == 0x800840); // connect without bind: INP_ANONPORT | INP_INADDR_ANY
    EXPECT(I32(TIMERS + 8) == 7200 * 1000 && !I32(TIMERS + 12)); // tcp_keepidle; no 2MSL
    EXPECT((U32(TFLAGS) & 0x440000a0) == 0x440000a0); // TF_TIMER_ONLIST | TF_PMTUD
    const uint64_t first = U64(GENCNT);
    const int server = accept(listener, NULL, NULL);
    CHECK(server >= 0);
    EXPECT(query(server) && I32(TCP_STATE) == 4 && U64(GENCNT) > first && I32(LPORT) == address.sin_port);
    EXPECT(query(listener) && U16(SO_QLEN) == 0);

    // TCP_NODELAY sets TF_NODELAY; SO_SNDBUF sets SB_USRSIZE.
    const int on = 1, space = 65536;
    CHECK(setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on) == 0);
    CHECK(setsockopt(client, SOL_SOCKET, SO_SNDBUF, &space, sizeof space) == 0);
    EXPECT(query(client) && (U32(TFLAGS) & 4) && U16(SND + SB_FLAGS) == 0x200 && U32(SND + SB_HIWAT) == 65536);

    // A knote on either side sets SB_KNOTE until it is deleted.
    const int queue = kqueue();
    CHECK(queue >= 0);
    struct kevent change[2];
    EV_SET(&change[0], client, EVFILT_READ, EV_ADD, 0, 0, NULL);
    EV_SET(&change[1], client, EVFILT_WRITE, EV_ADD, 0, 0, NULL);
    CHECK(kevent(queue, change, 2, NULL, 0, NULL) == 0);
    EXPECT(query(client) && (U16(RCV + SB_FLAGS) & 0x40) && (U16(SND + SB_FLAGS) & 0x40));
    EV_SET(&change[0], client, EVFILT_READ, EV_DELETE, 0, 0, NULL);
    CHECK(kevent(queue, change, 1, NULL, 0, NULL) == 0);
    EXPECT(query(client) && !(U16(RCV + SB_FLAGS) & 0x40) && (U16(SND + SB_FLAGS) & 0x40));
    close(queue);
    EXPECT(query(client) && !(U16(SND + SB_FLAGS) & 0x40));

    // Unread data stays in the receiver's sockbuf: 1000 bytes in one 2 KiB
    // cluster mbuf (_MSIZE 512 + MCLBYTES). The loopback peer acknowledges
    // everything, so the sender's sockbuf drains.
    char bytes[1000];
    memset(bytes, 'x', sizeof bytes);
    CHECK(write(client, bytes, sizeof bytes) == (ssize_t)sizeof bytes);
    ready = (struct pollfd){ server, POLLIN, 0 };
    CHECK(poll(&ready, 1, 5000) == 1);
    EXPECT(query(server) && U32(RCV + SB_CC) == 1000 && U32(RCV + SB_MBCNT) == 2560);
    int drained = 0;
    for (int i = 0; i < 100 && !drained; ++i) {
        drained = query(client) && U32(SND + SB_CC) == 0;
        if (!drained) usleep(10000);
    }
    EXPECT(drained && U32(SND + SB_MBCNT) == 0);

    // shutdown(SHUT_WR): socantsendmore; the reader sees EOF: socantrcvmore.
    CHECK(shutdown(client, SHUT_WR) == 0);
    EXPECT(query(client) && U16(SO_STATE) == (0x2 | 0x10));
    CHECK(read(server, bytes, sizeof bytes) == (ssize_t)sizeof bytes && read(server, bytes, 1) == 0);
    EXPECT(query(server) && (U16(SO_STATE) & 0x20) && U32(RCV + SB_CC) == 0);
    close(server);
    close(client);
    close(listener);
    return 0;
}

int main(int argc, char **argv) {
    const int v4 = socket(AF_INET, SOCK_STREAM, 0), second = socket(AF_INET, SOCK_STREAM, 0);
    const int v6 = socket(AF_INET6, SOCK_STREAM, 0);
    CHECK(v4 >= 0 && second >= 0 && v6 >= 0);
    unconnected(v4, AF_INET);
    const uint64_t generation = U64(GENCNT), pcb = U64(SO_PCB);
    unconnected(second, AF_INET);
    EXPECT(U64(GENCNT) > generation && U64(SO_PCB) != pcb);
    unconnected(v6, AF_INET6);
    if (argc == 2 && !strcmp(argv[1], "network") && network()) return 1;
    if (failures) return 1;
    printf("TCP socketinfo verified%s\n", argc == 2 ? " with a loopback connection" : "");
    return 0;
}
