// xnu-10002.81.5 proc_info.c pid_socketinfo, socket_info.c fill_socketinfo,
// fill_common_sockinfo and fill_sockbuf_info: SOCKINFO_IN for UDP sockets.
// Unbound IPv4 and IPv6 sockets, IPV6_V6ONLY and SO_SNDBUF; with "network"
// loopback bind / connect / sendto, a queued datagram and a v4-mapped peer.
// Offsets: sys/proc_info.h on arm64 (proc_fd_socketinfo_layout.c pins 792).
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <unistd.h>

extern int proc_pidfdinfo(int pid, int fd, int flavor, void *buffer, int size);

static unsigned char info[792];
#define U16(o) (*(uint16_t *)(info + (o)))
#define S16(o) (*(int16_t *)(info + (o)))
#define U32(o) (*(uint32_t *)(info + (o)))
#define I32(o) (*(int32_t *)(info + (o)))
#define U64(o) (*(uint64_t *)(info + (o)))
enum {
    SO_SOCKET = 160, SO_PCB = 168, SO_TYPE_AT = 176, SO_PROTOCOL_AT = 180, SO_FAMILY = 184,
    SO_STATE = 192, RCV = 208, SND = 232, SB_CC = 0, SB_HIWAT = 4, SB_MBCNT = 8, SB_MBMAX = 12, SB_LOWAT = 16,
    SB_FLAGS = 20, KIND = 256, FPORT = 264, LPORT = 268, GENCNT = 272, INP_FLAGS = 280, VFLAG = 288, TTL = 289,
    FADDR = 296, LADDR = 312, CKSUM = 336, HOPS = 342, TCP_STATE = 344,
};

static int failures;
static uint32_t sb_max;
#define EXPECT(c) do { if (!(c)) { fprintf(stderr, "line %d: %s\n", __LINE__, #c); ++failures; } } while (0)
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "line %d: %s errno=%d\n", __LINE__, #c, errno); return 1; } } while (0)

static int query(int fd) {
    memset(info, 0xa5, sizeof info);
    return proc_pidfdinfo(getpid(), fd, 3, info, sizeof info) == (int)sizeof info;
}

static int zero(size_t at, size_t bytes) {
    for (size_t i = 0; i < bytes; ++i) if (info[at + i]) return 0;
    return 1;
}

static void unbound(int fd, int family) {
    EXPECT(query(fd));
    EXPECT(I32(KIND) == 1 && I32(SO_TYPE_AT) == SOCK_DGRAM && I32(SO_PROTOCOL_AT) == IPPROTO_UDP &&
           I32(SO_FAMILY) == family);
    EXPECT(U64(SO_SOCKET) && U64(SO_PCB) && U64(SO_SOCKET) != U64(SO_PCB) && U16(SO_STATE) == 0);
    // udp_attach: soreserve(udp_sendspace 9216, udp_recvspace 786896); SB_RECV only.
    EXPECT(U32(SND + SB_HIWAT) == 9216 && U32(RCV + SB_HIWAT) == 786896);
    EXPECT(U32(SND + SB_MBMAX) == 9216 * 8 && U32(RCV + SB_MBMAX) == (786896u * 8 < sb_max ? 786896u * 8 : sb_max));
    EXPECT(U32(SND + SB_LOWAT) == 2048 && U32(RCV + SB_LOWAT) == 1);
    EXPECT(U16(SND + SB_FLAGS) == 0 && U16(RCV + SB_FLAGS) == 4);
    EXPECT(U32(SND + SB_CC) == 0 && U32(RCV + SB_CC) == 0 && U32(SND + SB_MBCNT) == 0 && U32(RCV + SB_MBCNT) == 0);
    // udp6_attach: INP_IPV6, INP_IPV4 while ip6_mapped_addr_on, hops and checksum -1.
    EXPECT(info[VFLAG] == (family == AF_INET6 ? 3 : 1) && info[TTL] == 64 && U32(INP_FLAGS) == 0x800000);
    EXPECT(S16(HOPS) == (family == AF_INET6 ? -1 : 0) && I32(CKSUM) == (family == AF_INET6 ? -1 : 0));
    EXPECT(!I32(FPORT) && !I32(LPORT) && zero(FADDR, 32));
    EXPECT(zero(TCP_STATE, 792 - TCP_STATE)); // no tcp_sockinfo
}

static int network(void) {
    const int server = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(server >= 0);
    struct sockaddr_in address = { .sin_len = sizeof address, .sin_family = AF_INET };
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(bind(server, (struct sockaddr *)&address, sizeof address) == 0);
    socklen_t size = sizeof address;
    CHECK(getsockname(server, (struct sockaddr *)&address, &size) == 0);
    EXPECT(query(server));
    EXPECT(U16(SO_STATE) == 0 && info[VFLAG] == 1 && U32(INP_FLAGS) == 0x800040); // bind to port 0: INP_ANONPORT
    EXPECT(I32(LPORT) == address.sin_port && !memcmp(info + LADDR + 12, &address.sin_addr, 4) && zero(FADDR, 16));

    // udp_connect: in_pcbconnect binds an anonymous port, INP_INADDR_ANY; soisconnected.
    const int client = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(client >= 0 && connect(client, (struct sockaddr *)&address, sizeof address) == 0);
    struct sockaddr_in local;
    size = sizeof local;
    CHECK(getsockname(client, (struct sockaddr *)&local, &size) == 0);
    EXPECT(query(client));
    EXPECT(U16(SO_STATE) == 0x2 && U32(INP_FLAGS) == 0x800840);
    EXPECT(I32(FPORT) == address.sin_port && !memcmp(info + FADDR + 12, &address.sin_addr, 4));
    EXPECT(I32(LPORT) == local.sin_port && !memcmp(info + LADDR + 12, &local.sin_addr, 4));

    // sbappendaddr: the datagram and its sockaddr_in in so_rcv.
    char bytes[100] = {1};
    CHECK(send(client, bytes, sizeof bytes, 0) == (ssize_t)sizeof bytes);
    struct pollfd ready = { server, POLLIN, 0 };
    CHECK(poll(&ready, 1, 5000) == 1);
    EXPECT(query(server));
    EXPECT(U32(RCV + SB_CC) == sizeof bytes + sizeof(struct sockaddr_in) && U32(RCV + SB_MBCNT) == 512 + 2560);
    EXPECT(U32(SND + SB_CC) == 0);
    CHECK(recv(server, bytes, sizeof bytes, 0) == (ssize_t)sizeof bytes);
    EXPECT(query(server) && U32(RCV + SB_CC) == 0 && U32(RCV + SB_MBCNT) == 0);

    // udp_output to an address from an unbound PCB: INP_ANONPORT | INP_INADDR_ANY, not connected.
    const int sender = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(sender >= 0 && sendto(sender, bytes, 1, 0, (struct sockaddr *)&address, sizeof address) == 1);
    EXPECT(query(sender) && U16(SO_STATE) == 0 && U32(INP_FLAGS) == 0x800840 && I32(LPORT) && zero(FADDR, 16));

    // udp6_connect to a v4-mapped peer: in_pcbconnect, IPV4 | V4MAPPEDV6, in4in6 addresses.
    const int mapped = socket(AF_INET6, SOCK_DGRAM, 0);
    CHECK(mapped >= 0);
    struct sockaddr_in6 peer = { .sin6_len = sizeof peer, .sin6_family = AF_INET6, .sin6_port = address.sin_port };
    peer.sin6_addr.s6_addr[10] = peer.sin6_addr.s6_addr[11] = 0xff;
    memcpy(&peer.sin6_addr.s6_addr[12], &address.sin_addr, 4);
    CHECK(connect(mapped, (struct sockaddr *)&peer, sizeof peer) == 0);
    EXPECT(query(mapped));
    EXPECT(U16(SO_STATE) == 0x2 && info[VFLAG] == 5 && U32(INP_FLAGS) == 0x800840);
    EXPECT(I32(FPORT) == address.sin_port && zero(FADDR, 12) && !memcmp(info + FADDR + 12, &address.sin_addr, 4));
    EXPECT(zero(LADDR, 12) && !memcmp(info + LADDR + 12, &address.sin_addr, 4));

    // udp6_bind to a specific IPv6 address: INP_IPV6 alone; IPv6 sets no INADDR_ANY.
    const int six = socket(AF_INET6, SOCK_DGRAM, 0);
    CHECK(six >= 0);
    struct sockaddr_in6 loop6 = { .sin6_len = sizeof loop6, .sin6_family = AF_INET6, .sin6_addr = IN6ADDR_LOOPBACK_INIT };
    if (bind(six, (struct sockaddr *)&loop6, sizeof loop6) == 0) {
        EXPECT(query(six) && info[VFLAG] == 2 && U32(INP_FLAGS) == 0x800040 && info[LADDR + 15] == 1);
    } else {
        EXPECT(errno == EADDRNOTAVAIL); // a host without IPv6 loopback
    }
    close(six); close(mapped); close(sender); close(client); close(server);
    return 0;
}

int main(int argc, char **argv) {
    size_t length = sizeof sb_max;
    CHECK(sysctlbyname("kern.ipc.maxsockbuf", &sb_max, &length, NULL, 0) == 0);
    const int v4 = socket(AF_INET, SOCK_DGRAM, 0), v4b = socket(AF_INET, SOCK_DGRAM, 0);
    const int v6 = socket(AF_INET6, SOCK_DGRAM, 0), tcp = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(v4 >= 0 && v4b >= 0 && v6 >= 0 && tcp >= 0);
    unbound(v4, AF_INET);
    const uint64_t first = U64(GENCNT), id = U64(SO_SOCKET);
    unbound(v4b, AF_INET);
    EXPECT(U64(GENCNT) == first + 1 && U64(SO_SOCKET) != id); // udbinfo ipi_gencnt
    unbound(v6, AF_INET6);
    EXPECT(U64(GENCNT) == first + 2);
    EXPECT(query(tcp) && U64(GENCNT) != first + 3 && I32(KIND) == 2); // tcbinfo counts apart

    // IPV6_V6ONLY before bind: IN6P_IPV6_V6ONLY, INP_IPV4 cleared.
    const int on = 1;
    CHECK(setsockopt(v6, IPPROTO_IPV6, IPV6_V6ONLY, &on, sizeof on) == 0);
    EXPECT(query(v6) && info[VFLAG] == 2 && U32(INP_FLAGS) == 0x808000);
    // SO_SNDBUF: sbreserve and SB_USRSIZE; reading it back gives the reservation.
    const int send_buffer = 20000;
    CHECK(setsockopt(v4, SOL_SOCKET, SO_SNDBUF, &send_buffer, sizeof send_buffer) == 0);
    int value = 0;
    socklen_t size = sizeof value;
    CHECK(getsockopt(v4, SOL_SOCKET, SO_SNDBUF, &value, &size) == 0);
    EXPECT(value == send_buffer);
    EXPECT(query(v4) && U32(SND + SB_HIWAT) == 20000 && U16(SND + SB_FLAGS) == 0x200 && U32(SND + SB_MBMAX) == 160000);
    close(tcp); close(v6); close(v4b); close(v4);
    if (failures) return 1;
    if (argc == 2 && !strcmp(argv[1], "network")) {
        if (network() || failures) return 1;
        puts("UDP socketinfo verified with loopback traffic");
        return 0;
    }
    puts("UDP socketinfo verified");
    return 0;
}
