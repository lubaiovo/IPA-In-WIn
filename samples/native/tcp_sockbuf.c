// XNU 10002.81.5 tcp_usrreq.c tcp_attach, uipc_socket2.c soreserve,
// sbreserve / sonewconn and uipc_socket.c sosetoptlock / sogetoptlock.
// Independent of proc_pidfdinfo. Restrict transport tests to IPv4 loopback.
#include <arpa/inet.h>
#include <errno.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr,"line %d: %s errno=%d\n",__LINE__,#x,errno); return 1; } } while(0)
static int failures;
static void expect(int actual, int expected, const char *field) {
    printf("%s=%d expected=%d\n", field, actual, expected);
    fflush(stdout);
    if (actual != expected) ++failures;
}
static int get(int fd, int option) {
    int value = -1;
    socklen_t size = sizeof value;
    if (getsockopt(fd,SOL_SOCKET,option,&value,&size) || size != sizeof value) return -1;
    return value;
}
static int set(int fd, int option, int value) {
    return setsockopt(fd,SOL_SOCKET,option,&value,sizeof value) ? errno : 0;
}
static void observe(int fd, int send, int receive, int send_low, int receive_low) {
    struct stat status;
    expect(get(fd,SO_SNDBUF),send,"send");
    expect(get(fd,SO_RCVBUF),receive,"receive");
    expect(fstat(fd,&status) ? -1 : status.st_blksize,send,"block");
    expect(get(fd,SO_SNDLOWAT),send_low,"send_low");
    expect(get(fd,SO_RCVLOWAT),receive_low,"receive_low");
}
int main(int argc, char **argv) {
    if (argc != 2) return 2;
    const int family = !strcmp(argv[1],"ipv6") ? AF_INET6 : AF_INET;
    int fd = socket(family,SOCK_STREAM,0);
    CHECK(fd>=0);
    if (!strcmp(argv[1],"limits")) {
        int maxbuf=0;
        size_t n=sizeof maxbuf;
        CHECK(sysctlbyname("kern.ipc.maxsockbuf",&maxbuf,&n,NULL,0)==0 && n==sizeof maxbuf);
        // SB_MAX_ADJUST, MCLBYTES=2048, SB_MSIZE_ADJ=256.
        int limit=(int)((int64_t)maxbuf*2048/(2048+256));
        printf("maxsockbuf=%d adjusted=%d\n",maxbuf,limit);
        CHECK(!set(fd,SO_RCVBUF,8192));
        expect(set(fd,SO_RCVBUF,limit+1),ENOBUFS,"over_limit_errno");
        expect(get(fd,SO_RCVBUF),8192,"after_rejection");
        expect(set(fd,SO_SNDBUF,0),EINVAL,"zero_errno");
        expect(set(fd,SO_SNDBUF,-1),EINVAL,"negative_errno");
    } else if (!strcmp(argv[1],"accept")) {
        int alias=dup(fd);
        CHECK(alias>=0 && !set(alias,SO_SNDBUF,16384) && !set(alias,SO_RCVBUF,32768));
        CHECK(!set(alias,SO_SNDLOWAT,4096) && !set(alias,SO_RCVLOWAT,128));
        CHECK(!close(alias));
        observe(fd,16384,32768,4096,128);
        struct sockaddr_in addr={.sin_len=16,.sin_family=AF_INET,.sin_addr.s_addr=htonl(INADDR_LOOPBACK)};
        socklen_t len=sizeof addr;
        CHECK(!bind(fd,(struct sockaddr*)&addr,len) && !listen(fd,1));
        CHECK(!getsockname(fd,(struct sockaddr*)&addr,&len));
        int client=socket(AF_INET,SOCK_STREAM,IPPROTO_TCP);
        CHECK(client>=0 && !connect(client,(struct sockaddr*)&addr,len));
        int child=accept(fd,NULL,NULL);
        CHECK(child>=0);
        observe(child,16384,32768,2048,1);
        CHECK(!close(child) && !close(client));
    } else if (!strcmp(argv[1],"resize")) {
        CHECK(!set(fd,SO_SNDBUF,16384) && !set(fd,SO_RCVBUF,32768));
        expect(set(fd,SO_RCVLOWAT,0),EINVAL,"zero_low_errno");
        expect(set(fd,SO_SNDLOWAT,-1),EINVAL,"negative_low_errno");
        CHECK(!set(fd,SO_SNDLOWAT,20000) && !set(fd,SO_RCVLOWAT,40000));
        observe(fd,16384,32768,16384,32768);
        CHECK(!set(fd,SO_SNDBUF,1024) && !set(fd,SO_RCVBUF,4096));
        CHECK(!set(fd,SO_SNDBUF,8192) && !set(fd,SO_RCVBUF,16384));
        observe(fd,8192,16384,1024,4096);
    } else {
        observe(fd,1448*256,1448*384,2048,1);
    }
    CHECK(!close(fd));
    printf("TCP buffer mismatches=%d\n",failures);
    return failures != 0;
}
