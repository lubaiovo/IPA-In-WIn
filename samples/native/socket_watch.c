// XNU 10002.81.5 uipc_socket.c filt_soread_common/filt_sowrite_common,
// kern_event.c knote_fdclose. A dup keeps the transport but not a knote
// registered on the replaced descriptor.
#include <arpa/inet.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "socket watch line=%d errno=%d %s\n", __LINE__, errno, #x); return 1; } } while (0)
static const struct timespec now = {0}, limit = {3, 0};
static int add(int q, int fd, int filter, int low) {
    struct kevent ev;
    EV_SET(&ev, fd, filter, EV_ADD|EV_ONESHOT, low ? NOTE_LOWAT : 0, low, NULL);
    return kevent(q,&ev,1,NULL,0,NULL);
}
static int mixed(int q, int type) {
    const int udp=socket(AF_INET,SOCK_DGRAM,0), sender=socket(AF_INET,SOCK_DGRAM,0);
    int local[2];
    CHECK(udp>=0 && sender>=0 && !socketpair(AF_LOCAL,type,0,local));
    struct sockaddr_in addr = {.sin_len=16,.sin_family=AF_INET,.sin_addr.s_addr=htonl(INADDR_LOOPBACK)};
    socklen_t len=sizeof addr;
    CHECK(!bind(udp,(struct sockaddr*)&addr,len));
    CHECK(!getsockname(udp,(struct sockaddr*)&addr,&len));
    struct kevent ev;
    int slot=dup(udp);
    char bytes[8];
    CHECK(slot>=0);
    for (int i=0; i<64; ++i) {
        CHECK(!add(q,slot,EVFILT_READ,0));
        CHECK(dup2(local[0],slot)==slot);
        CHECK(sendto(sender,"",0,0,(struct sockaddr*)&addr,len)==0);
        CHECK(!recv(udp,bytes,1,MSG_PEEK));
        CHECK(write(local[1],"ab",2)==2);
        CHECK(!kevent(q,NULL,0,&ev,1,&now));
        CHECK(!add(q,slot,EVFILT_READ,2));
        CHECK(kevent(q,NULL,0,&ev,1,&limit)==1 && ev.ident==slot && ev.data==2 &&
              ev.filter==EVFILT_READ && !(ev.flags&EV_EOF));
        CHECK(read(local[0],bytes,2)==2 && !memcmp(bytes,"ab",2));
        CHECK(!add(q,slot,EVFILT_WRITE,0));
        CHECK(kevent(q,NULL,0,&ev,1,&now)==1 && ev.ident==slot && ev.filter==EVFILT_WRITE && ev.data>0);
        CHECK(!add(q,slot,EVFILT_READ,0));
        CHECK(dup2(udp,slot)==slot && write(local[1],"a",1)==1);
        CHECK(!kevent(q,NULL,0,&ev,1,&now));
        CHECK(!add(q,slot,EVFILT_READ,0));
        CHECK(kevent(q,NULL,0,&ev,1,&limit)==1 && ev.ident==slot && ev.data==0 &&
              ev.filter==EVFILT_READ && !(ev.flags&EV_EOF));
        CHECK(!recv(slot,bytes,1,0) && read(local[0],bytes,1)==1 && bytes[0]=='a');
    }
    CHECK(!add(q,slot,EVFILT_READ,4));
    CHECK(sendto(sender,"data",4,0,(struct sockaddr*)&addr,len)==4);
    CHECK(kevent(q,NULL,0,&ev,1,&limit)==1 && ev.ident==slot && ev.data==4);
    CHECK(recv(udp,bytes,sizeof bytes,0)==4 && !memcmp(bytes,"data",4));
    CHECK(!close(udp) && !close(slot) && !close(sender) && !close(local[0]) && !close(local[1]));
    return 0;
}
static int idle(int q, int udp) {
    int fd[64][2];
    for (int i=0; i<64; ++i) {
        if (udp) {
            fd[i][0]=socket(AF_INET,SOCK_DGRAM,0);
            CHECK(fd[i][0]>=0);
        } else CHECK(!socketpair(AF_LOCAL,SOCK_STREAM,0,fd[i]));
        CHECK(!add(q,fd[i][0],EVFILT_READ,0));
    }
    struct kevent ev;
    const uint64_t start=clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    for (int i=0; i<1000; ++i) CHECK(!kevent(q,NULL,0,&ev,1,&now));
    const uint64_t elapsed=clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW)-start;
    for (int i=0; i<64; ++i) {
        CHECK(!close(fd[i][0]));
        if (!udp) CHECK(!close(fd[i][1]));
    }
    printf("%s idle=64 scans=1000 elapsed_ns=%llu\n",udp?"UDP":"local",(unsigned long long)elapsed);
    return 0;
}
int main(void) {
    int q=kqueue();
    CHECK(q>=0 && !mixed(q,SOCK_STREAM) && !mixed(q,SOCK_DGRAM));
    CHECK(!idle(q,0) && !idle(q,1) && !close(q));
    puts("local stream and datagram, UDP zero, low water and 256 replacements verified");
    return 0;
}
