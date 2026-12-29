// xnu-10002.81.5 net/route.h, route_private.h, rtsock.c::route_output.
#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <sys/ioctl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/sysctl.h>
#include <unistd.h>
#define CHECK(x) do { if (!(x)) { printf("route get line %d errno %d\n",__LINE__,errno); return 1; } } while (0)
typedef struct {
    uint16_t len; uint8_t version,type; uint16_t index,pad;
    int flags,addrs,pid,seq,error,use,inits,metrics[14];
    uint8_t data[1024];
} Msg;
_Static_assert(__builtin_offsetof(Msg,data)==92,"rt_msghdr");
static Msg request(int af) {
    Msg m={.len=92+(af==2?16:28),.version=5,.type=4,.flags=1,.addrs=1,.pid=-1,.seq=0x12345};
    m.data[0]=m.len-92; m.data[1]=af; return m;
}
static void *notify(void *arg) {
    Msg m=request(2); m.data[0]=1;
    usleep(20000);
    return write(*(int *)arg,&m,m.len)==-1 && errno==EINVAL ? NULL : arg;
}
static int ready(int fd) { struct pollfd p={fd,POLLIN}; return poll(&p,1,0); }
static int rejected(int fd,Msg m,int error,int pid) {
    Msg r={}; CHECK(write(fd,&m,m.len)==-1 && errno==error && ready(fd)==1);
    CHECK(read(fd,&r,sizeof r)==m.len && ready(fd)==0);
    CHECK(r.error==error && r.seq==m.seq && r.pid==pid && r.flags==m.flags); return 0;
}
static int addr(const Msg *m,int i) {
    int at=0;
    for(int j=0;j<i;j++) if(m->addrs&(1<<j)) at+=m->data[at]?((m->data[at]+3)&~3):4;
    return at;
}
static int lookup(int fd,Msg m,const uint8_t *dump,size_t size,int kind) {
    Msg r={}; int n=write(fd,&m,m.len);
    if(!size) { CHECK(n==-1 && errno==ESRCH && ready(fd)); CHECK(read(fd,&r,sizeof r)==m.len);
        CHECK(r.error==ESRCH && r.pid==getpid() && r.seq==m.seq && r.flags==m.flags); return 0; }
    CHECK(n==m.len && ready(fd)==1);
    CHECK((n=read(fd,&r,sizeof r))>=92 && n==r.len && !ready(fd));
    CHECK(r.error==0 && r.pid==getpid() && r.seq==m.seq && r.type==4 && r.version==5 && (r.flags&0x40));
    CHECK((r.addrs&0x33)==0x33 && r.data[addr(&r,4)+1]==18);
    if(kind==0) CHECK((r.flags&2) && (r.addrs&4) && r.data[addr(&r,2)]==0);
    if(kind==1) CHECK(!(r.flags&6) && (r.addrs&4) && r.data[4]==127);
    if(kind==3) CHECK(!(r.flags&6) && (r.addrs&4) && r.index==m.index);
    if(kind==4) CHECK((r.flags&4) && r.data[1]==2 && r.data[4]==127 && r.data[7]==1);
    if(kind==2) CHECK((r.flags&4) && r.data[1]==30 && r.data[23]==1);
    for(size_t at=0;at<size;) {
        const Msg *d=(const Msg *)(dump+at); CHECK(size-at>=92 && d->len>=92 && d->len<=size-at);
        at+=d->len;
        if(d->index!=r.index || d->flags!=(r.flags&~0x40) || (d->addrs|16)!=r.addrs) continue;
        int k=addr(&r,4),a=addr(&r,5);
        if(d->len!=r.len-a+k || memcmp(d->data,r.data,k) || memcmp(d->data+k,r.data+a,r.len-92-a)) continue;
        CHECK(!memcmp(r.metrics,d->metrics,sizeof r.metrics));
        printf("matched NET_RT_DUMP kind=%d index=%d flags=%x mtu=%d\n",kind,r.index,r.flags,r.metrics[1]); return 0;
    }
    CHECK(0);
}
int main(int argc,char **argv) {
    int online=argc>1,fd=socket(PF_ROUTE,SOCK_RAW,0); CHECK(fd>=0);
    Msg m=request(2),r={};
    int mib[]={4,17,0,0,1,0}; size_t size=0; CHECK(!sysctl(mib,6,NULL,&size,NULL,0));
    uint8_t *dump=malloc(size+1); CHECK(dump && !sysctl(mib,6,dump,&size,NULL,0) && size);
    // Without a network lo0 is still attached: 127.0.0.1 and ::1 (in.c in_ifinit, in6.c in6_ifinit), its link-local prefix
    // (nd6_rtr.c) and the multicast prefixes (in6.c in6_update_ifa). No route has a gateway.
    if(!online) {
        size_t n[2]={}, gateways=1; int v6[]={4,17,0,30,1,0},v4[]={4,17,0,2,1,0},flags[]={4,17,0,0,2,2},rows=0;
        CHECK(!sysctl(v6,6,NULL,n,NULL,0) && !sysctl(v4,6,NULL,n+1,NULL,0) && n[0]+n[1]==size && n[1]);
        CHECK(!sysctl(flags,6,NULL,&gateways,NULL,0) && !gateways);
        for(size_t at=0;at<size;++rows) { const Msg *d=(const Msg *)(dump+at); CHECK(d->len>=92 && d->index==1 && (d->flags&1) && !(d->flags&2)); at+=d->len; }
        CHECK(rows==6);
    }
    const size_t outside=online?size:0; // nothing leads there offline
    m.addrs=online?0x91:0x15; m.len=online?128:144; m.data[0]=0; m.data[1]=online?2:0; m.data[17]=online?18:0;
    CHECK(!lookup(fd,m,dump,outside,0));
    if(online) {
        // Pick a non-loopback directly connected IPv4 prefix from NET_RT_DUMP.
        // Ask about an address inside it, not the stored network address.
        int tested=0;
        for(size_t at=0;at<size;) {
            const Msg *d=(const Msg *)(dump+at); CHECK(size-at>=92 && d->len>=92 && d->len<=size-at);
            at+=d->len;
            if(d->data[1]!=2 || d->data[4]==127 || (d->flags&6) || !(d->addrs&4) || !(d->addrs&32)) continue;
            const uint8_t *mask=d->data+addr(d,2);
            if(mask[0]<5 || (mask[0]>=8 && mask[7]>=252)) continue;
            m=request(2); m.addrs=0x11; m.index=d->index; m.flags|=0x1000000;
            memcpy(m.data+4,d->data+4,4); m.data[7]|=1;
            if(!memcmp(m.data+4,d->data+addr(d,5)+4,4)) m.data[7]^=3;
            CHECK(!lookup(fd,m,dump,size,3)); tested=1; break;
        }
        CHECK(tested);
    }
    m=request(2); m.addrs=0x21; m.data[4]=127; m.data[7]=2;
    CHECK(!lookup(fd,m,dump,outside,1));
    m.data[7]=1; CHECK(!lookup(fd,m,dump,size,4));
    m=request(30); m.addrs=0x11; m.data[23]=1;
    CHECK(!lookup(fd,m,dump,size,2));
    m=request(2); m.index=65535; m.flags|=0x1000000; CHECK(!rejected(fd,m,ESRCH,getpid()));
    m=request(2); m.type=1; CHECK(!rejected(fd,m,EPERM,-1));
    m.type=4; m.version=6; CHECK(!rejected(fd,m,EPROTONOSUPPORT,-1));
    m.version=5; m.data[0]=7; CHECK(!rejected(fd,m,EINVAL,getpid()));
    m.data[0]=17; CHECK(!rejected(fd,m,EINVAL,getpid()));
    m.data[0]=16; m.data[1]=30; CHECK(!rejected(fd,m,EINVAL,getpid()));
    CHECK(write(fd,&m,7)==-1 && errno==ENOBUFS && !ready(fd));
    CHECK(write(fd,&m,92)==-1 && errno==EINVAL && read(fd,&r,sizeof r)==92 && !memcmp(&r,&m,92));
    // A short IPv4 destination occupies 12 bytes. AUTHOR is echoed and padded;
    // without either interface bit GET must not include the dump's IFA.
    int ip=socket(PF_ROUTE,SOCK_RAW,AF_INET),ip6=socket(PF_ROUTE,SOCK_RAW,AF_INET6);
    CHECK(ip>=0 && ip6>=0);
    m=request(2); m.data[0]=9; m.addrs=0x41; m.data[12]=3; m.data[13]=2; m.data[14]=99; m.data[15]=77;
    m.seq=77; m.inits=1; m.metrics[1]=42;
    int n=write(fd,&m,m.len); CHECK(online?n==m.len:(n==-1 && errno==ESRCH));
    CHECK(ready(ip)==1 && !ready(ip6) && read(ip,&r,sizeof r)>=92 && r.seq==77 && r.inits==1);
    if(online) CHECK(r.addrs==0x47 && r.data[addr(&r,6)+2]==99 && !r.data[addr(&r,6)+3] && r.metrics[1]!=42);
    CHECK(read(fd,&r,sizeof r)==r.len && !close(ip) && !close(ip6));
    m=request(2); m.data[4]=127; m.data[7]=2; m.addrs=0x15; m.len+=8;
    m.data[16]=5; m.data[20]=255; // compact /8, 3 bytes of padding before IFP
    CHECK(!lookup(fd,m,dump,outside,1));
    free(dump);
    CHECK(recv(fd,&r,0,MSG_DONTWAIT)==0);
    int peer=socket(PF_ROUTE,SOCK_RAW,0),alias=dup(peer),zero=0; CHECK(peer>=0 && alias>=0);
    int kq=kqueue(); struct kevent e; struct timespec now={};
    EV_SET(&e,peer,EVFILT_WRITE,EV_ADD|EV_ONESHOT,0,0,NULL);
    CHECK(kevent(kq,&e,1,&e,1,&now)==1 && e.data==8192);
    EV_SET(&e,peer,EVFILT_READ,EV_ADD,0,0,NULL); CHECK(!kevent(kq,&e,1,NULL,0,NULL));
    CHECK(!setsockopt(fd,SOL_SOCKET,SO_USELOOPBACK,&zero,sizeof zero));
    m=request(2); m.data[0]=1; CHECK(write(fd,&m,m.len)==-1 && errno==EINVAL && !ready(fd));
    CHECK(kevent(kq,NULL,0,&e,1,&now)==1 && e.data==m.len);
    struct sockaddr sa={}; socklen_t sl=sizeof sa;
    CHECK(recvfrom(peer,&r,9,MSG_PEEK,&sa,&sl)==9 && sl==2 && sa.sa_family==AF_ROUTE);
    struct iovec v[]={{&r,4},{r.data,3}};
    struct msghdr msg={.msg_name=&sa,.msg_namelen=1,.msg_iov=v,.msg_iovlen=2};
    CHECK(recvmsg(peer,&msg,MSG_PEEK)==7 && (msg.msg_flags&MSG_TRUNC) && msg.msg_namelen==2);
    CHECK(r.len==m.len && !memcmp(r.data,(char *)&m+4,3));
    CHECK(recv(alias,&r,11,0)==11 && !ready(peer) && kevent(kq,NULL,0,&e,1,&now)==0);
    CHECK(write(fd,&m,m.len)==-1 && errno==EINVAL && read(peer,&r,2)==2 && !ready(alias));
    CHECK(recv(peer,&r,sizeof r,MSG_DONTWAIT)==-1 && errno==EAGAIN);
    pthread_t sender; void *out=NULL; struct pollfd wait={peer,POLLIN};
    CHECK(!pthread_create(&sender,NULL,notify,&fd));
    CHECK(poll(&wait,1,2000)==1 && (wait.revents&POLLIN));
    CHECK(!pthread_join(sender,&out) && !out);
    CHECK(write(fd,&m,m.len)==-1 && errno==EINVAL);
    int bytes; CHECK(!ioctl(peer,FIONREAD,&bytes) && bytes==2*(m.len+2));
    CHECK(kevent(kq,NULL,0,&e,1,&now)==1 && e.data==2*m.len);
    CHECK(read(peer,&r,1)==1 && ready(peer) && read(alias,&r,sizeof r)==m.len && !ready(peer));
    m.type=0x11; CHECK(send(peer,&m,m.len,0)==m.len && !ready(fd));
    CHECK(read(peer,&r,sizeof r)==m.len && r.type==4 && r.error==EINVAL);
    puts(online?"route get: online dump and delivery":"route get: offline loopback and delivery"); return 0;
}
