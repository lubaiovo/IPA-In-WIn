// xnu-10002.81.5 proc_info.c pid_socketinfo, socket_info.c fill_socketinfo
// (SOCKINFO_UN) and uipc_usrreq.c unp_attach / unp_connect2 / uipc_send /
// unp_disconnect: stream and datagram socketpairs, queued data, shutdown,
// a closed peer and an unconnected socket. With "network", the connection
// to mDNSResponder and the address getpeername reports for it.
// Offsets: sys/proc_info.h on arm64 (proc_fd_socketinfo_layout.c pins 792).
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

extern int proc_pidfdinfo(int pid, int fd, int flavor, void *buffer, int size);

static unsigned char info[792];
#define U16(o) (*(uint16_t *)(info + (o)))
#define U32(o) (*(uint32_t *)(info + (o)))
#define I32(o) (*(int32_t *)(info + (o)))
#define U64(o) (*(uint64_t *)(info + (o)))
enum {
    SO_SOCKET = 160, SO_PCB = 168, SO_TYPE_AT = 176, SO_PROTOCOL_AT = 180, SO_FAMILY = 184,
    SO_STATE = 192, SO_ERROR_AT = 202, RCV = 208, SND = 232,
    SB_CC = 0, SB_HIWAT = 4, SB_MBCNT = 8, SB_MBMAX = 12, SB_LOWAT = 16, SB_FLAGS = 20,
    KIND = 256, CONN_SO = 264, CONN_PCB = 272, ADDR = 280, CADDR = 535,
};

static int failures;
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

// unp_attach soreserve, SB_UNIX (0x100), SB_RECV on so_rcv.
static void reserved(int type, uint32_t send, uint32_t receive) {
    EXPECT(I32(KIND) == 3 && I32(SO_TYPE_AT) == type && I32(SO_PROTOCOL_AT) == 0 && I32(SO_FAMILY) == AF_UNIX);
    EXPECT(U32(SND + SB_HIWAT) == send && U32(RCV + SB_HIWAT) == receive);
    EXPECT(U32(SND + SB_MBMAX) == send * 8 && U32(RCV + SB_MBMAX) == receive * 8);
    EXPECT(U32(SND + SB_LOWAT) == (type == SOCK_STREAM ? 2048 : 1) && U32(RCV + SB_LOWAT) == 1);
    EXPECT(U16(SND + SB_FLAGS) == 0x100 && U16(RCV + SB_FLAGS) == 0x104);
    EXPECT(zero(ADDR, 255)); // no unp_addr: bind is not used
}

static int pairs(void) {
    int s[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, s) == 0);
    EXPECT(query(s[1]));
    const uint64_t so1 = U64(SO_SOCKET), pcb1 = U64(SO_PCB);
    EXPECT(query(s[0]));
    reserved(SOCK_STREAM, 8192, 8192);
    EXPECT(U16(SO_STATE) == 0x2 && U64(CONN_SO) == so1 && U64(CONN_PCB) == pcb1 && so1 != U64(SO_SOCKET));
    EXPECT(zero(CADDR, 255));
    EXPECT(U32(SND + SB_CC) == 0 && U32(RCV + SB_CC) == 0 && U32(RCV + SB_MBCNT) == 0);

    // uipc_send: the bytes wait in the peer's so_rcv; this so_snd shrinks.
    char bytes[100] = {1};
    CHECK(write(s[0], bytes, sizeof bytes) == (ssize_t)sizeof bytes);
    EXPECT(query(s[1]) && U32(RCV + SB_CC) == 100 && U32(RCV + SB_MBCNT) == 2560);
    EXPECT(query(s[0]) && U32(SND + SB_CC) == 0 && U32(SND + SB_HIWAT) == 8092 && U32(SND + SB_MBMAX) == 65536 - 2560);
    CHECK(read(s[1], bytes, sizeof bytes) == (ssize_t)sizeof bytes);
    EXPECT(query(s[0]) && U32(SND + SB_HIWAT) == 8192 && U32(SND + SB_MBMAX) == 65536);
    EXPECT(query(s[1]) && U32(RCV + SB_CC) == 0);

    // SO_SNDBUF: sbreserve with SB_USRSIZE.
    const int size = 4000;
    CHECK(setsockopt(s[1], SOL_SOCKET, SO_SNDBUF, &size, sizeof size) == 0);
    EXPECT(query(s[1]) && U32(SND + SB_HIWAT) == 4000 && U16(SND + SB_FLAGS) == 0x300);

    // uipc_shutdown: socantsendmore here, socantrcvmore at the peer.
    CHECK(shutdown(s[0], SHUT_WR) == 0);
    EXPECT(query(s[0]) && U16(SO_STATE) == 0x12);
    EXPECT(query(s[1]) && U16(SO_STATE) == 0x22);
    // unp_detach -> unp_disconnect: the peer is disconnected and unlinked.
    CHECK(close(s[0]) == 0);
    EXPECT(query(s[1]) && U16(SO_STATE) == 0x2030 && !U64(CONN_SO) && !U64(CONN_PCB));
    struct sockaddr_un peer;
    socklen_t length = sizeof peer;
    errno = 0;
    EXPECT(getpeername(s[1], (struct sockaddr *)&peer, &length) == -1 && errno == ENOTCONN);
    close(s[1]);

    CHECK(socketpair(AF_UNIX, SOCK_DGRAM, 0, s) == 0);
    EXPECT(query(s[0]));
    reserved(SOCK_DGRAM, 2048, 4096);
    EXPECT(U16(SO_STATE) == 0x2 && U64(CONN_SO) && U64(CONN_PCB));
    // sbappendaddr: data plus the sun_noname address in the peer's so_rcv.
    CHECK(send(s[0], bytes, 10, 0) == 10);
    EXPECT(query(s[1]) && U32(RCV + SB_CC) == 10 + 16 && U32(RCV + SB_MBCNT) == 512 + 2560);
    EXPECT(query(s[0]) && U32(SND + SB_HIWAT) == 2048 && U32(SND + SB_CC) == 0);
    // unp_drop: ECONNRESET and SS_ISCONNECTED cleared, nothing else.
    CHECK(close(s[0]) == 0);
    EXPECT(query(s[1]) && U16(SO_STATE) == 0 && U16(SO_ERROR_AT) == ECONNRESET && !U64(CONN_SO));
    close(s[1]);

    const int lone = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(lone >= 0);
    EXPECT(query(lone));
    reserved(SOCK_STREAM, 8192, 8192);
    EXPECT(U16(SO_STATE) == 0 && !U64(CONN_SO) && !U64(CONN_PCB) && U64(SO_SOCKET) && U64(SO_PCB));
    close(lone);
    return 0;
}

static int responder(void) {
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    struct sockaddr_un address = { .sun_family = AF_UNIX };
    strcpy(address.sun_path, "/var/run/mDNSResponder");
    CHECK(connect(fd, (struct sockaddr *)&address, sizeof address) == 0);
    EXPECT(query(fd));
    reserved(SOCK_STREAM, 8192, 8192);
    EXPECT(U16(SO_STATE) == 0x2 && U64(CONN_SO) && U64(CONN_PCB) && U64(CONN_SO) != U64(SO_SOCKET));
    // The accepted socket copies the listener's unp_addr: a whole sockaddr_un.
    EXPECT(info[CADDR] == 106 && info[CADDR + 1] == AF_UNIX && !strcmp((char *)info + CADDR + 2, address.sun_path));
    unsigned char name[128];
    socklen_t length = sizeof name;
    CHECK(getpeername(fd, (struct sockaddr *)name, &length) == 0);
    EXPECT(length == 106 && name[0] == 106 && !strcmp((char *)name + 2, address.sun_path));
    close(fd);
    return 0;
}

int main(int argc, char **argv) {
    if (pairs() || failures) return 1;
    if (argc == 2 && !strcmp(argv[1], "network")) {
        if (responder() || failures) return 1;
        puts("local socketinfo verified with mDNSResponder");
        return 0;
    }
    puts("local socketinfo verified");
    return 0;
}
