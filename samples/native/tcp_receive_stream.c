// Real TCP loopback with a bounded guest receive queue. XNU 10002.81.5:
// sbreserve retains queued data on shrink; soreceive rechecks low water
// after wakeup, and sbwait drops the socket lock while blocked.
#include <arpa/inet.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include "wait_for_block.h"
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"line %d: %s errno=%d\n",__LINE__,#x,errno); return 1; } } while(0)
static int peer[2];
static _Atomic int started, read_done;
static unsigned char short_data[8];
static ssize_t short_result;
static void *read_short(void *ignored) {
    atomic_store(&started,1);
    short_result=recv(peer[1],short_data,sizeof short_data,0);
    atomic_store(&read_done,1);
    return NULL;
}
enum { TOTAL=1024*1024 };
static unsigned char pattern(size_t at) { return (unsigned char)((at*37 + at/251)%251); }
static void *write_stream(void *ignored) {
    unsigned char buf[4093];
    for (size_t at=0;at<TOTAL;) {
        size_t n=TOTAL-at;
        if(n>sizeof buf)n=sizeof buf;
        for(size_t j=0;j<n;++j)buf[j]=pattern(at+j);
        ssize_t wrote=send(peer[0],buf,n,0);
        if(wrote<=0)return (void*)(uintptr_t)1;
        at+=(size_t)wrote;
    }
    return (void*)(uintptr_t)(shutdown(peer[0],SHUT_WR)!=0);
}
static int queued(int at_least) {
    for(int i=0;i<200;++i) {
        int n=0;
        if(ioctl(peer[1],FIONREAD,&n))return 0;
        if(n>=at_least)return n;
        usleep(5000);
    }
    return 0;
}
int main(void) {
    int s=socket(AF_INET,SOCK_STREAM,0);
    struct sockaddr_in addr={.sin_len=16,.sin_family=AF_INET,.sin_addr.s_addr=htonl(INADDR_LOOPBACK)};
    socklen_t len=sizeof addr;
    CHECK(s>=0 && !bind(s,(struct sockaddr*)&addr,len) && !listen(s,1));
    CHECK(!getsockname(s,(struct sockaddr*)&addr,&len));
    peer[0]=socket(AF_INET,SOCK_STREAM,0);
    CHECK(peer[0]>=0 && !connect(peer[0],(struct sockaddr*)&addr,len));
    peer[1]=accept(s,NULL,NULL);
    CHECK(peer[1]>=0 && !close(s));
    struct timeval timeout={3,0};
    CHECK(!setsockopt(peer[1],SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof timeout));
    int low=8,cap=8192;
    CHECK(!setsockopt(peer[1],SOL_SOCKET,SO_RCVBUF,&cap,sizeof cap));
    CHECK(!setsockopt(peer[1],SOL_SOCKET,SO_RCVLOWAT,&low,sizeof low));
    CHECK(send(peer[0],"ab",2,0)==2 && queued(2)==2);
    pthread_t reader;
    CHECK(!pthread_create(&reader,NULL,read_short,NULL));
    while(!atomic_load(&started))usleep(1000);
    CHECK(wait_for_block(reader));
    CHECK(!atomic_load(&read_done));
    low=2;
    CHECK(!setsockopt(peer[1],SOL_SOCKET,SO_RCVLOWAT,&low,sizeof low));
    CHECK(!pthread_join(reader,NULL));
    CHECK(short_result==2 && !memcmp(short_data,"ab",2));

    low=1;
    CHECK(!setsockopt(peer[1],SOL_SOCKET,SO_RCVLOWAT,&low,sizeof low));
    pthread_t writer;
    CHECK(!pthread_create(&writer,NULL,write_stream,NULL));
    int before=queued(cap);
    CHECK(before==cap);
    cap=1024;
    CHECK(!setsockopt(peer[1],SOL_SOCKET,SO_RCVBUF,&cap,sizeof cap));
    int after=0;
    CHECK(!ioctl(peer[1],FIONREAD,&after) && after==before);
    unsigned char got[997];
    size_t offset=0;
    for(;;) {
        ssize_t n=recv(peer[1],got,sizeof got,0);
        CHECK(n>=0);
        if(!n)break;
        CHECK(offset+(size_t)n<=TOTAL);
        for(size_t j=0;j<(size_t)n;++j)CHECK(got[j]==pattern(offset+j));
        offset+=(size_t)n;
    }
    void *result;
    CHECK(!pthread_join(writer,&result) && !result && offset==TOTAL);
    CHECK(!close(peer[0]) && !close(peer[1]));
    puts("TCP receive queue preserved 1048576 ordered bytes, shrink and low-water wake verified");
    return 0;
}
