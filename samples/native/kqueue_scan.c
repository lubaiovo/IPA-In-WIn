// XNU 10002.81.5 kern_event.c kevent_scan / knote_activate and
// ipc_mqueue.c ipc_mqueue_post. An unrelated Mach queue cannot make
// socket notes readable. A newly attached port or child can wake a scan.
#include <arpa/inet.h>
#include <errno.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include "wait_for_block.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr,"kqueue scan line=%d errno=%d %s\n",__LINE__,errno,#x); return 1; } } while (0)
static atomic_int entered, done;
static struct kevent result;
static int queue, count, error;
static pthread_t scanner;
static mach_port_t inbox;

static void *scan(void *arg) {
    int q = queue;
    atomic_store(&entered,1);
    // Only a wake may end this scan. A timer's final readiness check
    // could conceal a missed wake. The runner bounds the whole test.
    count = kevent(q,NULL,0,&result,1,NULL);
    error = errno;
    atomic_store(&done,1);
    return NULL;
}
static int begin(int q) {
    queue = q;
    atomic_store(&entered,0);
    atomic_store(&done,0);
    CHECK(!pthread_create(&scanner,NULL,scan,NULL));
    while (!atomic_load(&entered)) usleep(100);
    CHECK(wait_for_block(scanner));
    CHECK(!atomic_load(&done));
    return 0;
}
static int finish(void) {
    CHECK(!pthread_join(scanner,NULL));
    return 0;
}
static int change(int q, unsigned ident, int filter, unsigned flags) {
    struct kevent ev;
    EV_SET(&ev,ident,filter,flags,0,0,NULL);
    return kevent(q,&ev,1,NULL,0,NULL);
}
static int message(int id, int send, int receive) {
    struct { mach_msg_header_t h; char trailer[128]; } m = {
        .h = { .msgh_bits=MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,0), .msgh_size=sizeof m.h,
               .msgh_remote_port=inbox, .msgh_id=id }};
    unsigned options = (send ? MACH_SEND_MSG|MACH_SEND_TIMEOUT : 0) |
                       (receive ? MACH_RCV_MSG|MACH_RCV_TIMEOUT : 0);
    CHECK(!mach_msg(&m.h,options,send?sizeof m.h:0,sizeof m,inbox,1000,0));
    CHECK(!receive || m.h.msgh_id==id);
    return 0;
}
// uipc_socket.c filt_soread_common and filt_sowrite_common. A read scan
// must not consume a later write notification. Exercise EOF with unread
// data and the distinct readiness of a zero-byte datagram as well.
static int idle_reads(int q, int *readers, int *writers, int n, int rounds) {
    struct timespec now={0}, wait={3,0};
    struct kevent ev;
    uint64_t start=clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    for (int i=0; i<rounds; ++i) CHECK(!kevent(q,NULL,0,&ev,1,&now));
    uint64_t end=clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    for (int i=0;i<n;++i) {
        CHECK(!change(q,readers[i],EVFILT_WRITE,EV_ADD|EV_ONESHOT));
        CHECK(kevent(q,NULL,0,&ev,1,&wait)==1 && ev.ident==readers[i] &&
              ev.filter==EVFILT_WRITE && ev.data>0 && !(ev.flags&EV_EOF));
        CHECK(send(readers[i],"R",1,0)==1);
        char c;
        CHECK(recv(writers[i],&c,1,0)==1 && c=='R');
    }
    CHECK(send(writers[0],"Z",1,0)==1 && !shutdown(writers[0],SHUT_WR));
    int eof=0;
    for (int i=0; i<3 && !eof; ++i) {
        CHECK(kevent(q,NULL,0,&ev,1,&wait)==1 && ev.ident==readers[0] &&
              ev.filter==EVFILT_READ && ev.data==1);
        eof=ev.flags&EV_EOF;
    }
    char byte;
    CHECK(eof && recv(readers[0],&byte,1,0)==1 && byte=='Z' && !recv(readers[0],&byte,1,0));
    CHECK(!change(q,readers[0],EVFILT_READ,EV_DELETE));
    for (int i=0; i<n; ++i) CHECK(!close(readers[i]) && !close(writers[i]));
    printf("idle read scans=%d sockets=%d write reply, EOF with data verified elapsed_us=%llu\n",
           rounds,n,(unsigned long long)((end-start)/1000));
    return 0;
}
static int datagrams(int q) {
    struct kevent ev;
    struct timespec wait={3,0};
    char byte;
    int udp=socket(AF_INET,SOCK_DGRAM,0), sender=socket(AF_INET,SOCK_DGRAM,0);
    struct sockaddr_in addr={.sin_len=16,.sin_family=AF_INET,.sin_addr.s_addr=htonl(INADDR_LOOPBACK)};
    socklen_t len=sizeof(addr);
    CHECK(udp>=0 && sender>=0 && !bind(udp,(struct sockaddr*)&addr,len));
    CHECK(!getsockname(udp,(struct sockaddr*)&addr,&len));
    CHECK(!change(q,udp,EVFILT_READ,EV_ADD|EV_ONESHOT));
    CHECK(sendto(sender,"",0,0,(struct sockaddr*)&addr,len)==0);
    int received=kevent(q,NULL,0,&ev,1,&wait);
    if (received!=1 || ev.ident!=udp || ev.filter!=EVFILT_READ || ev.data || (ev.flags&EV_EOF))
        fprintf(stderr,"udp=%d result=%d ident=%llu filter=%d data=%lld flags=%x\n",
                udp,received,(unsigned long long)ev.ident,ev.filter,(long long)ev.data,ev.flags);
    CHECK(received==1 && ev.ident==udp && ev.filter==EVFILT_READ &&
          ev.data==0 && !(ev.flags&EV_EOF));
    CHECK(!recv(udp,&byte,1,MSG_PEEK));
    int available=-1;
    len=sizeof(available);
    CHECK(!getsockopt(udp,SOL_SOCKET,SO_NREAD,&available,&len) && !available && len==4);
    CHECK(!recv(udp,&byte,1,0));
    CHECK(!change(q,udp,EVFILT_READ,EV_ADD|EV_ONESHOT));
    len=sizeof(addr);
    CHECK(sendto(sender,"K",1,0,(struct sockaddr*)&addr,len)==1);
    CHECK(kevent(q,NULL,0,&ev,1,&wait)==1 && ev.ident==udp && ev.data==1 && !(ev.flags&EV_EOF));
    CHECK(sendto(sender,"more",4,0,(struct sockaddr*)&addr,len)==4);
    len=sizeof(available);
    for (int i=0;i<3;++i)
        CHECK(!getsockopt(udp,SOL_SOCKET,SO_NREAD,&available,&len) && available==1 && len==4);
    CHECK(recv(udp,&byte,1,0)==1 && byte=='K');
    CHECK(!change(q,udp,EVFILT_READ,EV_ADD|EV_ONESHOT));
    CHECK(kevent(q,NULL,0,&ev,1,&wait)==1 && ev.ident==udp && ev.data==4);
    CHECK(!getsockopt(udp,SOL_SOCKET,SO_NREAD,&available,&len) && available==4);
    char more[4];
    CHECK(recv(udp,more,sizeof(more),0)==4 && !memcmp(more,"more",4));
    CHECK(!getsockopt(udp,SOL_SOCKET,SO_NREAD,&available,&len) && available==0);
    CHECK(!close(sender) && !close(udp));
    puts("empty UDP, one byte, queued records, peek and SO_NREAD verified");
    return 0;
}
// XNU 10002.81.5 uipc_socket2.c sowakeup/soevent and sys_pipe.c
// pipe_kqfilter. Network traffic must not consume pipe events. The same
// scanner must observe a late socket attachment, including via a parent.
static int network_posts(int q, int outer, int reader, int writer, int n, int rounds) {
    int p[64][2];
    for (int i=0; i<n; ++i) {
        CHECK(!pipe(p[i]));
        CHECK(!change(q,p[i][0],EVFILT_READ,EV_ADD));
    }
    CHECK(!begin(q));
    char byte;
    uint64_t start=clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    for (int i=0; i<rounds; ++i) {
        CHECK(send(writer,"P",1,0)==1);
        // Space out arrivals: a tight send/receive loop can drain the socket
        // before the host event service ever observes a readable transport.
        usleep(200);
        CHECK(recv(reader,&byte,1,0)==1 && byte=='P');
    }
    uint64_t end=clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    CHECK(!atomic_load(&done) && write(p[n-1][1],"A",1)==1);
    CHECK(!finish() && count==1 && result.ident==p[n-1][0] &&
          result.filter==EVFILT_READ && result.data==1);
    CHECK(read(p[n-1][0],&byte,1)==1 && byte=='A');
    CHECK(!change(outer,q,EVFILT_READ,EV_ADD) && !begin(outer));
    CHECK(!change(q,reader,EVFILT_READ,EV_ADD));
    usleep(5000);
    CHECK(!atomic_load(&done) && send(writer,"B",1,0)==1);
    CHECK(!finish() && count==1 && result.ident==q && result.filter==EVFILT_READ && result.data==1);
    CHECK(recv(reader,&byte,1,0)==1 && byte=='B');
    CHECK(!begin(q) && !shutdown(writer,SHUT_WR));
    CHECK(!finish() && count==1 && result.ident==reader &&
          result.filter==EVFILT_READ && (result.flags&EV_EOF) && !result.data);
    CHECK(!close(outer) && !close(q));
    for (int i=0; i<n; ++i) CHECK(!close(p[i][0]) && !close(p[i][1]));
    printf("blocked pipes=%d network=%d read=A nested=B EOF verified elapsed_us=%llu\n",
           n,rounds,(unsigned long long)((end-start)/1000));
    return 0;
}
int main(int argc, char **argv) {
    int n = argc>1 ? atoi(argv[1]) : 24, rounds = argc>2 ? atoi(argv[2]) : 3000;
    CHECK(n>=1 && n<=64 && rounds>0 && rounds<=100000);
    int q = kqueue(), outer = kqueue(), listener = socket(AF_INET,SOCK_STREAM,0);
    int readers[64], writers[64];
    struct sockaddr_in addr = {.sin_len=16,.sin_family=AF_INET,.sin_addr.s_addr=htonl(INADDR_LOOPBACK)};
    socklen_t len = sizeof addr;
    mach_port_t task = mach_task_self(), set;
    CHECK(!mach_port_allocate(task,MACH_PORT_RIGHT_RECEIVE,&inbox));
    CHECK(!mach_port_insert_right(task,inbox,inbox,MACH_MSG_TYPE_MAKE_SEND));
    CHECK(!mach_port_allocate(task,MACH_PORT_RIGHT_PORT_SET,&set));
    CHECK(!mach_port_insert_member(task,inbox,set));
    CHECK(q>=0 && outer>=0 && listener>=0);
    CHECK(!bind(listener,(struct sockaddr *)&addr,len) && !listen(listener,4));
    CHECK(!getsockname(listener,(struct sockaddr *)&addr,&len));
    const int network = argc>3 && !strcmp(argv[3],"network");
    for (int i=0; i<(network ? 1 : n); ++i) {
        writers[i] = socket(AF_INET,SOCK_STREAM,0);
        CHECK(writers[i]>=0 && !connect(writers[i],(struct sockaddr *)&addr,len));
        CHECK((readers[i]=accept(listener,NULL,NULL))>=0);
        if (!network) CHECK(!change(q,readers[i],EVFILT_READ,EV_ADD|EV_CLEAR));
    }
    CHECK(!close(listener));
    if (network) {
        CHECK(!network_posts(q,outer,readers[0],writers[0],n,rounds));
        CHECK(!close(readers[0]) && !close(writers[0]));
        CHECK(!mach_port_destroy(task,set) && !mach_port_destroy(task,inbox));
        return 0;
    }
    if (argc>3 && (!strcmp(argv[3],"idle") || !strcmp(argv[3],"tcp"))) {
        CHECK(!close(outer) && !mach_port_destroy(task,set) && !mach_port_destroy(task,inbox));
        CHECK(!idle_reads(q,readers,writers,n,rounds));
        if (!strcmp(argv[3],"idle")) CHECK(!datagrams(q));
        CHECK(!close(q));
        return 0;
    }
    CHECK(!begin(q));
    uint64_t a = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    for (int i=0; i<rounds; ++i) CHECK(!message(9300+i,1,1));
    uint64_t b = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    CHECK(!atomic_load(&done));
    CHECK(send(writers[n-1],"Z",1,0)==1);
    CHECK(!finish() && count==1 && result.ident==readers[n-1] &&
          result.filter==EVFILT_READ && result.data==1);
    char byte;
    CHECK(recv(readers[n-1],&byte,1,0)==1 && byte=='Z');
    CHECK(!begin(q) && !change(q,set,EVFILT_MACHPORT,EV_ADD));
    usleep(5000);
    CHECK(!atomic_load(&done) && !message(9111,1,0));
    CHECK(!finish() && count==1 && result.ident==set &&
          result.filter==EVFILT_MACHPORT && result.data==inbox);
    CHECK(!message(9111,0,1) && !change(q,set,EVFILT_MACHPORT,EV_DELETE));
    CHECK(!change(outer,q,EVFILT_READ,EV_ADD) && !begin(outer));
    CHECK(!change(q,inbox,EVFILT_MACHPORT,EV_ADD));
    usleep(5000);
    CHECK(!atomic_load(&done) && !message(9112,1,0));
    CHECK(!finish() && count==1 && result.ident==q &&
          result.filter==EVFILT_READ && result.data==1);
    CHECK(!message(9112,0,1));
    struct timespec timeout = {0,2000000};
    CHECK(!kevent(outer,NULL,0,&result,1,&timeout));
    CHECK(!begin(outer) && !close(outer));
    CHECK(!finish() && count==-1 && error==EBADF);
    CHECK(!close(q));
    for (int i=0; i<n; ++i) CHECK(!close(readers[i]) && !close(writers[i]));
    CHECK(!mach_port_destroy(task,set) && !mach_port_destroy(task,inbox));
    printf("blocked sockets=%d mach=%d read=Z set=9111 nested=9112 timeout close elapsed_us=%llu\n",
           n,rounds,(unsigned long long)((b-a)/1000));
    return 0;
}
