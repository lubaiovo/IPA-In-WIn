// Idle connected TCP sockets in a kqfile. Verify unrelated EVFILT_USER
// changes, descriptor touch, immediate scans, nested readiness and EOF.
#include <arpa/inet.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { printf("failed line=%d errno=%d\n",__LINE__,errno); return 1; } } while (0)
static unsigned long long now(void) { return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW); }

int main(int argc, char **argv) {
    int n = argc>1 ? atoi(argv[1]) : 24, rounds = argc>2 ? atoi(argv[2]) : 500;
    CHECK(n>=0 && n<=64 && rounds>0 && rounds<=100000);
    int q = kqueue(), outer = kqueue(), listener = socket(AF_INET, SOCK_STREAM, 0);
    int readers[64], writers[64];
    struct sockaddr_in addr = {.sin_len=16, .sin_family=AF_INET, .sin_addr.s_addr=htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof addr;
    struct timespec poll = {0}, limit = {3,0};
    struct kevent change, out;
    CHECK(q>=0 && outer>=0 && listener>=0);
    CHECK(!bind(listener, (struct sockaddr *)&addr, len) && !listen(listener, 4));
    CHECK(!getsockname(listener, (struct sockaddr *)&addr, &len));
    for (int i=0; i<n; ++i) {
        writers[i] = socket(AF_INET, SOCK_STREAM, 0);
        CHECK(writers[i]>=0 && !connect(writers[i], (struct sockaddr *)&addr, len));
        CHECK((readers[i] = accept(listener, NULL, NULL))>=0);
        EV_SET(&change, readers[i], EVFILT_READ, EV_ADD|EV_CLEAR, NOTE_LOWAT, 2, NULL);
        CHECK(kevent(q, &change, 1, NULL, 0, NULL)==0);
    }
    CHECK(!close(listener));
    EV_SET(&change, 77, EVFILT_USER, EV_ADD|EV_CLEAR, 0, 0, NULL);
    CHECK(kevent(q, &change, 1, NULL, 0, NULL)==0);
    EV_SET(&change, 77, EVFILT_USER, 0, NOTE_TRIGGER, 0, NULL);
    unsigned long long a = now();
    for (int i=0; i<rounds; ++i) CHECK(kevent(q, &change, 1, NULL, 0, NULL)==0);
    unsigned long long b = now();
    CHECK(kevent(q, NULL, 0, &out, 1, &poll)==1 && out.filter==EVFILT_USER && out.ident==77);
    CHECK(kevent(q, NULL, 0, &out, 1, &poll)==0);
    unsigned long long c = now();
    for (int i=0; i<rounds; ++i) {
        if (n) EV_SET(&change, readers[i%n], EVFILT_READ, EV_ENABLE, NOTE_LOWAT, 2, NULL);
        CHECK(kevent(q, &change, 1, NULL, 0, NULL)==0);
    }
    unsigned long long d = now();
    if (!n) CHECK(kevent(q, NULL, 0, &out, 1, &poll)==1 && out.filter==EVFILT_USER);
    unsigned long long e = now();
    for (int i=0; i<rounds; ++i) CHECK(kevent(q, NULL, 0, &out, 1, &poll)==0);
    unsigned long long f = now();
    EV_SET(&change, q, EVFILT_READ, EV_ADD, 0, 0, NULL);
    CHECK(kevent(outer, &change, 1, NULL, 0, NULL)==0);
    for (int i=0; i<n; ++i) {
        CHECK(send(writers[i], "A", 1, 0)==1);
        char bytes[2];
        CHECK(recv(readers[i], bytes, 1, MSG_PEEK)==1 && bytes[0]=='A');
        CHECK(kevent(outer, NULL, 0, &out, 1, &poll)==0);
        CHECK(send(writers[i], "B", 1, 0)==1);
        CHECK(kevent(outer, NULL, 0, &out, 1, &limit)==1 && out.ident==q && out.data==1);
        CHECK(kevent(q, NULL, 0, &out, 1, &poll)==1 && out.filter==EVFILT_READ &&
              out.ident==readers[i] && out.data==2 && !(out.flags & EV_EOF));
        CHECK(kevent(q, NULL, 0, &out, 1, &poll)==0);
        CHECK(recv(readers[i], bytes, 2, 0)==2 && bytes[0]=='A' && bytes[1]=='B');
        CHECK(!shutdown(writers[i], SHUT_WR));
        CHECK(kevent(q, NULL, 0, &out, 1, &limit)==1 && out.ident==readers[i] &&
              out.data==0 && (out.flags & EV_EOF));
        CHECK(!close(readers[i]) && !close(writers[i]));
    }
    CHECK(kevent(outer, NULL, 0, &out, 1, &poll)==0 && !close(outer) && !close(q));
    printf("rounds=%d sockets=%d user_us=%llu touch_us=%llu scan_us=%llu verified\n",
           rounds, n, (b-a)/1000, (d-c)/1000, (f-e)/1000);
    return 0;
}
