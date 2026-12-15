// XNU 10002.81.5 uipc_socket.c so_should_wait / soreceive and
// uipc_socket2.c soreadable. All data crosses real IPv4 loopback sockets.
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"line %d: %s errno=%d\n",__LINE__,#x,errno); return 1; } } while(0)
static int queued(int fd, int target) {
    for (unsigned i=0; i<200; ++i) {
        int n=-1;
        if (ioctl(fd,FIONREAD,&n)) return 0;
        if (n==target) return 1;
        usleep(5000);
    }
    return 0;
}
static int ready(int fd, int expected) {
    struct pollfd p={fd,POLLIN,0};
    return poll(&p,1,20)==expected;
}
int main(void) {
    int listener=socket(AF_INET,SOCK_STREAM,0);
    CHECK(listener>=0);
    struct sockaddr_in addr={.sin_len=16,.sin_family=AF_INET,.sin_addr.s_addr=htonl(INADDR_LOOPBACK)};
    socklen_t len=sizeof addr;
    CHECK(!bind(listener,(struct sockaddr*)&addr,len) && !listen(listener,1));
    CHECK(!getsockname(listener,(struct sockaddr*)&addr,&len));
    int sender=socket(AF_INET,SOCK_STREAM,0);
    CHECK(sender>=0 && !connect(sender,(struct sockaddr*)&addr,len));
    int receiver=accept(listener,NULL,NULL);
    CHECK(receiver>=0 && !close(listener));
    char data[16]={0};
    CHECK(recv(receiver,data,0,0)==0); // no state change on a zero-length read
    const int low=4;
    CHECK(!setsockopt(receiver,SOL_SOCKET,SO_RCVLOWAT,&low,sizeof low));
    int q=kqueue();
    struct kevent ev;
    EV_SET(&ev,receiver,EVFILT_READ,EV_ADD,NOTE_LOWAT,1,NULL);
    CHECK(q>=0 && !kevent(q,&ev,1,NULL,0,NULL));
    const struct timespec now={0};
    CHECK(send(sender,"ab",2,0)==2 && queued(receiver,2) && ready(receiver,0));
    CHECK(!kevent(q,NULL,0,&ev,1,&now)); // NOTE_LOWAT cannot lower the socket low water
    CHECK(!fcntl(receiver,F_SETFL,O_NONBLOCK));
    errno=0;
    CHECK(recv(receiver,data,8,0)==-1 && errno==EAGAIN && queued(receiver,2));
    struct sockaddr_in remote={0};
    len=sizeof remote;
    CHECK(recvfrom(receiver,data,1,0,(struct sockaddr*)&remote,&len)==1 && data[0]=='a');
    CHECK(len==sizeof remote && remote.sin_family==AF_INET && remote.sin_port);
    CHECK(recv(receiver,data,8,MSG_DONTWAIT)==1 && data[0]=='b');
    CHECK(send(sender,"cdef",4,0)==4 && queued(receiver,4) && ready(receiver,1));
    CHECK(kevent(q,NULL,0,&ev,1,&now)==1 && ev.data==4);
    CHECK(recv(receiver,data,8,MSG_PEEK)==4 && !memcmp(data,"cdef",4) && queued(receiver,4));
    CHECK(recv(receiver,data,2,0)==2 && !memcmp(data,"cd",2) && queued(receiver,2));
    CHECK(!fcntl(receiver,F_SETFL,0));
    struct timeval timeout={0,30000};
    CHECK(!setsockopt(receiver,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof timeout));
    errno=0;
    CHECK(recv(receiver,data,8,0)==-1 && errno==EAGAIN && queued(receiver,2));
    CHECK(recv(receiver,data,8,MSG_DONTWAIT)==2 && !memcmp(data,"ef",2));
    CHECK(send(sender,"gh",2,0)==2 && queued(receiver,2));
    CHECK(!shutdown(sender,SHUT_WR));
    struct pollfd p={receiver,POLLIN,0};
    CHECK(poll(&p,1,2000)==1);
    CHECK(recv(receiver,data,8,0)==2 && !memcmp(data,"gh",2));
    CHECK(!recv(receiver,data,8,0));
    CHECK(!close(sender) && !close(receiver) && !close(q));
    puts("TCP receive low water, poll, kevent, short reads, peek, timeout and EOF verified");
    return 0;
}
