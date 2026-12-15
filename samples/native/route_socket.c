// XNU net/rtsock.c rts_attach, raw_cb.c raw_attach and raw_usrreq.c.
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { printf("route line %d errno %d\n",__LINE__,errno); return 1; } } while (0)
static int option(int fd,int name) {
    int v=0; socklen_t len=sizeof v;
    return getsockopt(fd,SOL_SOCKET,name,&v,&len) || len!=sizeof v ? -1 : v;
}
int main(void) {
    int fd=socket(PF_ROUTE,SOCK_RAW,0); CHECK(fd>=0);
    CHECK(option(fd,SO_TYPE)==SOCK_RAW && option(fd,SO_USELOOPBACK)==SO_USELOOPBACK);
    CHECK(option(fd,SO_SNDBUF)==8192 && option(fd,SO_RCVBUF)==8192);
    struct sockaddr sa={}; socklen_t n=sizeof sa;
    CHECK(!getpeername(fd,&sa,&n) && n==2 && sa.sa_len==2 && sa.sa_family==AF_ROUTE);
    CHECK(getsockname(fd,&sa,&n)==-1 && errno==EINVAL);
    struct pollfd p={fd,POLLIN|POLLOUT,0};
    CHECK(poll(&p,1,0)==1 && (p.revents&(POLLIN|POLLOUT))==POLLOUT);
    CHECK(recv(fd,&sa,sizeof sa,MSG_DONTWAIT)==-1 && errno==EAGAIN);
    int alias=dup(fd), zero=0; CHECK(alias>=0 && !close(fd));
    CHECK(!setsockopt(alias,SOL_SOCKET,SO_USELOOPBACK,&zero,sizeof zero));
    CHECK(option(alias,SO_USELOOPBACK)==0 && !close(alias));
    puts("routing socket: peer, loopback, buffers, readiness and close");
    return 0;
}
