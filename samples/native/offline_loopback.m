// A device without a network still has lo0 (xnu-10002.81.5 bsd_init.c
// loopattach): an app's own server on 127.0.0.1, ::1 or the unspecified
// address is reachable from the app, and nothing else is
// (in_pcb.c in_pcbbind/in_pcbladdr, in6_pcb.c in6_pcbladdr).
// Arguments "hold" and a port: listen there on every address and take two
// connections, for a look from outside.
// Argument "ipv4": the host itself refuses connections to ::1 (a VPN that blocks IPv6).
#import <Foundation/Foundation.h>
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { printf("offline loopback line %d errno %d\n", __LINE__, errno); return 1; } } while (0)
typedef struct sockaddr SA;
static struct sockaddr_in v4(uint32_t host, int port) {
    return (struct sockaddr_in){.sin_len = 16, .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(host)};
}
static struct sockaddr_in6 v6(const char *text, int port) {
    struct sockaddr_in6 a = {.sin6_len = 28, .sin6_family = AF_INET6, .sin6_port = htons(port)};
    inet_pton(AF_INET6, text, &a.sin6_addr);
    return a;
}
// One connection: a message each way. Returns the errno of connect.
static int talk(int listener, int family, const SA *to, socklen_t size, struct sockaddr_in6 *peer) {
    int c = socket(family, SOCK_STREAM, 0);
    if (connect(c, to, size)) { int e = errno; close(c); return e; }
    socklen_t n = sizeof *peer;
    int s = accept(listener, (SA *)peer, &n);
    char text[8] = "";
    int ok = s >= 0 && write(c, "ping", 5) == 5 && read(s, text, 8) == 5 && !strcmp(text, "ping") &&
             write(s, "pong", 5) == 5 && read(c, text, 8) == 5 && !strcmp(text, "pong");
    close(c); close(s);
    return ok ? 0 : -1;
}
static int refused(int family, int type, const void *to, socklen_t size) {
    int s = socket(family, type, 0), e = connect(s, to, size) ? errno : 0;
    close(s);
    return e;
}

int main(int argc, char **argv) { @autoreleasepool {
    struct sockaddr_in6 peer;
    socklen_t size = 16;
    int on = 1, off = 0;
    // The unspecified address: named as such, reached through 127.0.0.1.
    int any = socket(AF_INET, SOCK_STREAM, 0);
    const int hold = argc > 2 && !strcmp(argv[1], "hold");
    struct sockaddr_in a = v4(INADDR_ANY, hold ? atoi(argv[2]) : 0);
    CHECK(!setsockopt(any, SOL_SOCKET, SO_REUSEADDR, &on, 4) && !setsockopt(any, SOL_SOCKET, SO_REUSEPORT, &on, 4));
    CHECK(!bind(any, (SA *)&a, 16) && !getsockname(any, (SA *)&a, &size) && size == 16);
    CHECK(a.sin_addr.s_addr == INADDR_ANY && a.sin_port && !listen(any, 8));
    size = 4; int reuse = 0;
    CHECK(!getsockopt(any, SOL_SOCKET, SO_REUSEADDR, &reuse, &size) && reuse == SO_REUSEADDR);
    const int port = ntohs(a.sin_port);
    const int ipv6 = argc < 2;
    if (hold) {
        int first = accept(any, NULL, NULL), second = accept(any, NULL, NULL);
        printf("held: %d connections\n", (first >= 0) + (second >= 0));
        return 0;
    }
    struct sockaddr_in local = v4(INADDR_LOOPBACK, port);
    CHECK(!talk(any, AF_INET, (SA *)&local, 16, &peer));
    CHECK(((struct sockaddr_in *)&peer)->sin_addr.s_addr == htonl(INADDR_LOOPBACK));
    // An IPv6-only server on the same port, then a dual-stack one that takes both families.
    int six = socket(AF_INET6, SOCK_STREAM, 0);
    struct sockaddr_in6 b = v6("::", port), one = v6("::1", port);
    CHECK(!setsockopt(six, IPPROTO_IPV6, IPV6_V6ONLY, &on, 4) && !bind(six, (SA *)&b, 28) && !listen(six, 8));
    if (ipv6) CHECK(!talk(six, AF_INET6, (SA *)&one, 28, &peer) && IN6_IS_ADDR_LOOPBACK(&peer.sin6_addr));
    int dual = socket(AF_INET6, SOCK_STREAM, 0);
    b = v6("::", 0); size = 28;
    CHECK(!setsockopt(dual, IPPROTO_IPV6, IPV6_V6ONLY, &off, 4) && !bind(dual, (SA *)&b, 28) && !listen(dual, 8));
    CHECK(!getsockname(dual, (SA *)&b, &size) && IN6_IS_ADDR_UNSPECIFIED(&b.sin6_addr) && b.sin6_port);
    one.sin6_port = local.sin_port = b.sin6_port;
    if (ipv6) CHECK(!talk(dual, AF_INET6, (SA *)&one, 28, &peer) && IN6_IS_ADDR_LOOPBACK(&peer.sin6_addr));
    CHECK(!talk(dual, AF_INET, (SA *)&local, 16, &peer) && peer.sin6_family == AF_INET6 && IN6_IS_ADDR_V4MAPPED(&peer.sin6_addr));
    struct pollfd idle = {dual, POLLIN};
    CHECK(poll(&idle, 1, 0) == 0);
    int late = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(bind(late, (SA *)&local, 16) == -1 && errno == EADDRINUSE);
    close(late); close(dual);
    CHECK(refused(AF_INET, SOCK_STREAM, &local, 16) == ECONNREFUSED);
    // tcp_drop leaves the socket disconnected: end of file, EPIPE, and no second connect.
    int gone = socket(AF_INET, SOCK_STREAM, 0); char byte;
    CHECK(!setsockopt(gone, SOL_SOCKET, SO_NOSIGPIPE, &on, 4) && connect(gone, (SA *)&local, 16) == -1 && errno == ECONNREFUSED);
    CHECK(read(gone, &byte, 1) == 0 && write(gone, &byte, 1) == -1 && errno == EPIPE);
    CHECK(connect(gone, (SA *)&local, 16) == -1 && errno == EINVAL && !close(gone));
    // Datagrams, from an unbound socket.
    int in = socket(AF_INET, SOCK_DGRAM, 0), out = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in u = v4(INADDR_ANY, 0), from;
    size = 16; char text[8];
    CHECK(!bind(in, (SA *)&u, 16) && !getsockname(in, (SA *)&u, &size) && u.sin_addr.s_addr == INADDR_ANY);
    u.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(sendto(out, "data", 5, 0, (SA *)&u, 16) == 5 && recvfrom(in, text, 8, 0, (SA *)&from, &size) == 5);
    CHECK(from.sin_addr.s_addr == htonl(INADDR_LOOPBACK) && !strcmp(text, "data"));
    // Everything else has no route and no local address (TEST-NET-1, a documentation prefix).
    struct sockaddr_in far4 = v4(0xc0000201, 443), all = v4(0xffffffff, 443);
    struct sockaddr_in6 far6 = v6("2001:db8::1", 443), mapped = v6("::ffff:192.0.2.1", 443);
    CHECK(refused(AF_INET, SOCK_STREAM, &far4, 16) == ENETUNREACH && refused(AF_INET, SOCK_DGRAM, &far4, 16) == ENETUNREACH);
    CHECK(refused(AF_INET6, SOCK_STREAM, &far6, 28) == EHOSTUNREACH && refused(AF_INET6, SOCK_DGRAM, &far6, 28) == EHOSTUNREACH);
    CHECK(refused(AF_INET6, SOCK_STREAM, &mapped, 28) == ENETUNREACH && refused(AF_INET, SOCK_STREAM, &all, 16) == EAFNOSUPPORT);
    CHECK(sendto(out, "data", 5, 0, (SA *)&far4, 16) == -1 && errno == ENETUNREACH);
    int s = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(bind(s, (SA *)&far4, 16) == -1 && errno == EADDRNOTAVAIL);
    printf("sockets: loopback only%s\n", ipv6 ? "" : ", IPv4");
    // The URL loading system finds its path to lo0 through NECP.
    dispatch_async(dispatch_get_global_queue(0, 0), ^{
        for (int c; (c = accept(any, NULL, NULL)) >= 0; close(c)) {
            char request[4096];
            const char *reply = "HTTP/1.1 200 OK\r\nContent-Length: 5\r\nConnection: close\r\n\r\nhello";
            if (read(c, request, sizeof request) > 0) write(c, reply, strlen(reply));
        }
    });
    for (NSString *url in @[[NSString stringWithFormat:@"http://127.0.0.1:%d/a", port], [NSString stringWithFormat:@"http://localhost:%d/b", port],
                            @"http://192.0.2.1/c", @"https://example.invalid/d"]) {
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        __block NSString *line = nil;
        [[NSURLSession.sharedSession dataTaskWithURL:[NSURL URLWithString:url] completionHandler:^(NSData *d, NSURLResponse *r, NSError *e) {
            line = e ? [NSString stringWithFormat:@"error %ld", (long)e.code] : [[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding];
            dispatch_semaphore_signal(done);
        }] resume];
        const long late = dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC));
        printf("url %s: %s\n", [NSURL URLWithString:url].lastPathComponent.UTF8String, late ? "timeout" : line.UTF8String);
    }
    return 0;
} }
