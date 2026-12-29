// XNU 10002.81.5 socket.h, sockio.h, tcp_private.h, mptcp_var.h.
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%d: %s errno=%d\n", __LINE__, #x, errno); return 1; } } while (0)
#define ERR(call,e) CHECK((call) == -1 && errno == (e))
enum { MP = 39, SERVICE = 0x213, ALT = 0x216, INFO = 0x200 };
struct ids { unsigned aid, count; unsigned *values; };
struct info {
    unsigned cid, flags, index; int error;
    void *src; unsigned slen; void *dst; unsigned dlen, type; void *aux; unsigned length;
};
static unsigned word(const unsigned char *p) { unsigned v; memcpy(&v,p,4); return v; }
static uint64_t wide(const unsigned char *p) { uint64_t v; memcpy(&v,p,8); return v; }
static int option(int fd, int name, int v) { return setsockopt(fd, IPPROTO_TCP, name, &v, sizeof v); }
static int get(int fd, int name) {
    int value; socklen_t n = sizeof value;
    return !getsockopt(fd, IPPROTO_TCP, name, &value, &n) && n == 4 ? value : -1;
}
int main(int argc, char **argv) {
    CHECK(argc == 4 || argc == 2);
    int fd = socket(MP, SOCK_STREAM, 0), one = 1;
    CHECK(fd >= 0);
    ERR(socket(MP, SOCK_DGRAM, 0), EPROTONOSUPPORT);
    ERR(socket(MP, SOCK_STREAM, IPPROTO_UDP), EPROTONOSUPPORT);
    ERR(socket(MP, SOCK_DGRAM, IPPROTO_TCP), EPROTOTYPE);
    CHECK(get(fd, SERVICE) == 0);
    ERR(option(fd, SERVICE, -1), EINVAL);
    ERR(option(fd, SERVICE, 5), EINVAL);
    ERR(option(fd, SERVICE, 2), EACCES);
    CHECK(!option(fd, SERVICE, 1) && get(fd, SERVICE) == 1);
    CHECK(!option(fd, SERVICE, 0));
    ERR(setsockopt(fd, SOL_SOCKET, SO_TYPE, &one, 4), ENOPROTOOPT);
    ERR(setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, 5), EINVAL);
    ERR(setsockopt(fd, IPPROTO_TCP, SERVICE, &one, 3), EINVAL);
    ERR(setsockopt(fd, IPPROTO_IP, IP_TTL, &one, 4), EINVAL);
    ERR(option(fd, ALT, 65536), EINVAL);
    CHECK(!option(fd, ALT, 65535) && get(fd, ALT) == 65535 && !option(fd, ALT, 0));
    ERR(setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, 4), ENOPROTOOPT);
    ERR(setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, 2), EINVAL);
    ERR(option(fd, TCP_MAXSEG, 500), ENOPROTOOPT);
    ERR(option(fd, 0x201, -1), EINVAL);
    CHECK(!option(fd, 0x201, 16384) && get(fd, 0x201) == 16384);
    int mask = 0; socklen_t mask_size = 4;
    CHECK(!setsockopt(fd,SOL_SOCKET,0x20000,&one,4));
    CHECK(!getsockopt(fd,SOL_SOCKET,0x20000,&mask,&mask_size) && mask == 0x20000);
    // SO_TRAFFIC_CLASS and SO_RECV_TRAFFIC_CLASS, SO_DEBUG, SO_USELOOPBACK: set, value read back or the error.
    static const int kept[][3] = {{0x1086,200,200}, {0x1086,1,200}, {0x1086,3,800}, {0x1086,10005,600}, {0x1086,0,0},
                                  {0x1087,1,0x4000}, {0x1087,0,0}, {1,5,1}, {1,0,0}, {0x40,1,0x40}, {0x40,0,0}};
    for (unsigned i = 0; i < sizeof kept / sizeof *kept; ++i) {
        mask = -1;
        CHECK(!setsockopt(fd, SOL_SOCKET, kept[i][0], &kept[i][1], 4));
        CHECK(!getsockopt(fd, SOL_SOCKET, kept[i][0], &mask, &mask_size) && mask == kept[i][2]);
    }
    static const int wrong[] = {-1, 4, 150, 1000, 10009};
    for (unsigned i = 0; i < 5; ++i) ERR(setsockopt(fd, SOL_SOCKET, 0x1086, &wrong[i], 4), EINVAL);
    CHECK(!option(fd, TCP_NODELAY, 1) && get(fd, TCP_NODELAY) == 1);
    CHECK(!setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, 4));
    unsigned id = 9;
    struct ids a = {1,0,&id};
    CHECK(!ioctl(fd, 0xc0107396, &a) && !a.aid && !id);
    struct info ci = {0};
    ERR(ioctl(fd, 0xc0407398, &ci), ENXIO);
    struct sockaddr_in addr = {sizeof addr, AF_INET, htons(argc == 4 ? atoi(argv[2]) : 80), {htonl(INADDR_LOOPBACK)}};
    sa_endpoints_t ep = {.sae_dstaddr = (void *)&addr, .sae_dstaddrlen = sizeof addr};
    ERR(bind(fd, (void *)&addr, sizeof addr), EOPNOTSUPP);
    ERR(connect(fd, (void *)&addr, sizeof addr), EOPNOTSUPP);
    sae_connid_t cid = 0;
#define START() connectx(fd, &ep, SAE_ASSOCID_ANY, 0, NULL, 0, NULL, &cid)
    addr.sin_family = AF_LOCAL;
    ERR(START(), EAFNOSUPPORT);
    addr.sin_family = AF_INET; ep.sae_dstaddrlen--;
    ERR(START(), EINVAL);
    ep.sae_dstaddrlen++;
    if (argc == 2) {
        // Only lo0 is attached: no route to TEST-NET-1 (in_pcbladdr).
        addr.sin_port = htons(80);
        addr.sin_addr.s_addr = htonl(0xc0000201);
        ERR(START(), ENETUNREACH);
        CHECK(!cid);
        close(fd);
        puts("multipath: offline ENETUNREACH");
        return 0;
    }
    CHECK(!START() && cid == 1);
    CHECK(!ioctl(fd, 0xc0107396, &a) && a.aid == 1 && id == cid);
    struct ids ids = {3,1,&id};
    ERR(ioctl(fd, 0xc0107397, &ids), EINVAL);
    ids.aid = id; id = 0;
    CHECK(!ioctl(fd, 0xc0107397, &ids) && ids.count == 1 && id == cid);
    unsigned char ti[352], aux[336]; socklen_t size = sizeof ti;
    CHECK(!getsockopt(fd, IPPROTO_TCP, INFO, ti, &size) && size == sizeof ti && ti[0] == 2);
    unsigned seq = word(ti+52), recvseq = word(ti+56);
    CHECK(write(fd,"echo",4) == 4);
    char data[4];
    for (int n = 0; n < 4;) {
        ssize_t bytes = read(fd, data+n, 4-n);
        CHECK(bytes > 0); n += bytes;
    }
    CHECK(!memcmp(data,"echo",4));
    CHECK(!getsockopt(fd, IPPROTO_TCP, INFO, ti, &size) && ti[0] == 2 && !word(ti+12));
    CHECK(word(ti+52) == seq+4 && word(ti+56) == recvseq+4 && wide(ti+76) >= 4 && wide(ti+108) >= 4);
    ci.cid = SAE_CONNID_ALL; ci.length = 1; ci.aux = aux;
    ERR(ioctl(fd, 0xc0407398, &ci), EINVAL);
    ci.length = sizeof aux;
    CHECK(!ioctl(fd, 0xc0407398, &ci) && ci.type == 2 && ci.flags == 0x1402 && !ci.slen && !ci.dlen && !ci.index);
    CHECK(ci.length == sizeof aux && word(aux) == 1 && word(aux+8) == cid && wide(aux+24) >= 4 && wide(aux+32) >= 4);
    struct sockaddr_in local, peer;
    ci = (struct info){.src=&local,.slen=sizeof local,.dst=&peer,.dlen=sizeof peer,.aux=ti,.length=sizeof ti};
    CHECK(!ioctl(fd, 0xc0407398, &ci) && ci.type == 1 && ci.index && (ci.flags & 0x1f02) == 0x1c02);
    CHECK(peer.sin_port == addr.sin_port && local.sin_port && ti[0] == 4);
    ci.cid = ci.index;
    CHECK(!ioctl(fd, 0xc0407398, &ci) && ci.type == 1 && ti[0] == 4);
    ERR(connect(fd, (void *)&addr, sizeof addr), EISCONN);
    ERR(START(), EINVAL);
    CHECK(!cid);
    CHECK(!shutdown(fd, SHUT_WR));
    ERR(send(fd,"a",1,0x80000), EPIPE); // socket.h MSG_NOSIGNAL
    CHECK(read(fd,data,4) == 0);
    ci.cid = word(aux+40) & 0xffff;
    CHECK(!ioctl(fd, 0xc0407398, &ci) && ci.type == 1 && word(ti+60) == ci.cid && wide(ti+76) >= 4 && wide(ti+108) >= 4);
    close(fd);
    fd = socket(MP, SOCK_STREAM, IPPROTO_TCP);
    int q = kqueue(); struct kevent event;
    CHECK(fd >= 0 && q >= 0 && !fcntl(fd,F_SETFL,O_NONBLOCK));
    EV_SET(&event, fd, EVFILT_WRITE, EV_ADD|EV_ONESHOT, 0, 0, NULL);
    CHECK(!kevent(q,&event,1,NULL,0,NULL));
    ERR(START(), EINPROGRESS);
    struct timespec timeout = {5,0};
    CHECK(kevent(q,NULL,0,&event,1,&timeout) == 1 && event.filter == EVFILT_WRITE && event.data > 0 && !(event.flags & EV_EOF));
    // tcp_cache_update_mptcp_version: retry this address with v0.
    ci = (struct info){.cid=SAE_CONNID_ALL};
    CHECK(!ioctl(fd, 0xc0407398, &ci) && ci.flags == 0x402 && ci.length == 336);
    CHECK(cid == 1 && write(fd,"x",1) == 1);
    EV_SET(&event, fd, EVFILT_READ, EV_ADD|EV_ONESHOT, 0, 0, NULL);
    CHECK(kevent(q,&event,1,&event,1,&timeout) == 1 && event.filter == EVFILT_READ && read(fd,data,1) == 1 && *data == 'x');
    close(q); close(fd);
    fd = socket(MP, SOCK_STREAM, 0);
    addr.sin_port = htons(atoi(argv[3]));
    ERR(START(), ECONNREFUSED);
    CHECK(!ioctl(fd, 0xc0107396, &a) && !a.aid);
    close(fd);
    // sosetoptlock discards the SOL_SOCKET pr_ctloutput return value:
    // unregistered UUID stays set and fails when a child is requested.
    fd = socket(MP, SOCK_STREAM, 0);
    unsigned char uuid[16] = {42}, copied[16]; socklen_t uuid_size = 16;
    CHECK(!setsockopt(fd,SOL_SOCKET,0x1111,uuid,16));
    CHECK(!setsockopt(fd,SOL_SOCKET,0x1111,uuid,4));
    CHECK(!getsockopt(fd,SOL_SOCKET,0x1111,copied,&uuid_size) && !memcmp(uuid,copied,16));
    ERR(START(), ENOENT);
    close(fd);
    // event_private.h EVFILT_SOCK; uipc_socket.c filt_sock_common.
    fd = socket(MP, SOCK_STREAM, 0); q = kqueue();
    CHECK(fd >= 0 && q >= 0 && !fcntl(fd,F_SETFL,O_NONBLOCK));
    EV_SET(&event, fd, -13, EV_ADD|EV_ONESHOT, 0x180f, 0, NULL);
    CHECK(!kevent(q,&event,1,NULL,0,NULL));
    ERR(START(), EINPROGRESS);
    CHECK(kevent(q,NULL,0,&event,1,&timeout) == 1 && event.filter == -13 && (event.flags & EV_EOF));
    CHECK(event.data == ECONNREFUSED && (event.fflags & 0x1800) == 0x1000);
    CHECK(!getsockopt(fd,SOL_SOCKET,SO_ERROR,&mask,&mask_size) && mask == ECONNREFUSED);
    CHECK(!getsockopt(fd,SOL_SOCKET,SO_ERROR,&mask,&mask_size) && mask == 0);
    close(q); close(fd);
    puts("multipath: options ids fallback TCP_INFO echo half-close kevent refused");
    return 0;
}
