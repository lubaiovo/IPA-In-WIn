// xnu-10002.81.5: bsd/sys/event_private.h (EVFILT_SOCK, NOTE_*),
// socketvar.h (SOCKEV_*), uipc_socket.c filt_sockev_common/filt_socktouch
// and kern_event.c knote_fdclose. Use loopback and anonymous ports only.
#include <arpa/inet.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

enum {
    socket_filter = -13, read_closed = 2, write_closed = 4, resumed = 0x80,
    connected = 0x800, disconnected = 0x1000,
    state_connected = 1, state_disconnected = 2
};
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "socket status line=%d errno=%d %s\n", __LINE__, errno, #x); return 1; } } while (0)
static const struct timespec now = {0}, limit = {3, 0};
static int watch(int q, int fd, int mask, int tag) {
    struct kevent ev;
    EV_SET(&ev, fd, socket_filter, EV_ADD, mask, 0, (void *)(uintptr_t)tag);
    return kevent(q, &ev, 1, NULL, 0, NULL);
}
static int check(int q, int fd, int mask, int state, int tag) {
    struct kevent ev;
    CHECK(kevent(q, NULL, 0, &ev, 1, &limit) == 1);
    CHECK(ev.filter == socket_filter && ev.ident == fd && ev.udata == (void *)(uintptr_t)tag);
    CHECK(ev.fflags == mask && ev.data == state && !(ev.flags & EV_EOF));
    CHECK(!kevent(q, NULL, 0, &ev, 1, &now));
    return 0;
}
static int lifecycle(int q) {
    int server = socket(AF_INET, SOCK_STREAM, 0), client = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(server >= 0 && client >= 0);
    struct sockaddr_in addr = {.sin_len=sizeof(addr), .sin_family=AF_INET,
                               .sin_addr.s_addr=htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof(addr);
    CHECK(!bind(server, (struct sockaddr *)&addr, len) && !listen(server, 4));
    CHECK(!getsockname(server, (struct sockaddr *)&addr, &len));
    CHECK(!watch(q, client, connected, 10));
    struct kevent ev;
    CHECK(!kevent(q, NULL, 0, &ev, 1, &now));
    CHECK(!connect(client, (struct sockaddr *)&addr, len));
    int peer = accept(server, NULL, NULL), slot = dup(client);
    CHECK(peer >= 0 && slot >= 0 && !close(server));
    CHECK(!check(q, client, connected, state_connected, 10));
    CHECK(!watch(q, client, connected | resumed, 11));
    CHECK(!check(q, client, connected | resumed, state_connected, 11));
    CHECK(!watch(q, client, connected | resumed, 12));
    CHECK(!kevent(q, NULL, 0, &ev, 1, &now));
    for (int i=0; i<128; ++i) {
        CHECK(!watch(q, slot, connected, i+20));
        CHECK(dup2(i & 1 ? client : peer, slot) == slot);
        CHECK(!kevent(q, NULL, 0, &ev, 1, &now));
        CHECK(!watch(q, slot, connected, i+200));
        CHECK(!check(q, slot, connected, state_connected, i+200));
    }
    CHECK(!watch(q, slot, write_closed | read_closed | disconnected, 500));
    CHECK(!shutdown(client, SHUT_WR));
    CHECK(!check(q, slot, write_closed, state_connected, 500));
    CHECK(!shutdown(peer, SHUT_WR));
    CHECK(!check(q, slot, write_closed | read_closed | disconnected, state_disconnected, 500));
    CHECK(!close(slot) && !close(client) && !close(peer));
    CHECK(!kevent(q, NULL, 0, &ev, 1, &now));
    return 0;
}
static int idle(int q) {
    int sockets[64];
    for (int i=0; i<64; ++i) {
        sockets[i] = socket(AF_INET, i & 1 ? SOCK_STREAM : SOCK_DGRAM, 0);
        CHECK(sockets[i] >= 0 && !watch(q, sockets[i], connected|disconnected, i+1));
    }
    struct kevent ev;
    const uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    for (int i=0; i<1000; ++i) CHECK(!kevent(q, NULL, 0, &ev, 1, &now));
    const uint64_t end = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    for (int i=0; i<64; ++i) CHECK(!close(sockets[i]));
    printf("socket status idle=64 scans=1000 elapsed_ns=%llu\n",(unsigned long long)(end-start));
    return 0;
}
int main(void) {
    int q = kqueue();
    CHECK(q >= 0 && !lifecycle(q) && !idle(q) && !close(q));
    puts("socket status connect, retouch, 128 replacements and half-close verified");
    return 0;
}
