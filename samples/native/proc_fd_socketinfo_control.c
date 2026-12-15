// XNU 10002.81.5 bsd/sys/proc_info.h, kern_control.h, net/netsrc.h.
// Byte offsets are independent of the host serializer. No remote traffic.
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

extern int proc_pidfdinfo(int, int, int, void *, int);
struct ctl_info { uint32_t id; char name[96]; };
struct ctl_addr { uint8_t len, family; uint16_t sysaddr; uint32_t id, unit, reserved[5]; };
#define CTLIOCGINFO _IOWR('N',3,struct ctl_info)
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"line %d: %s errno=%d\n",__LINE__,#x,errno); return 1; } } while(0)
static uint8_t raw[800];
static const uint8_t *si = raw+24;
static uint32_t u32(const uint8_t *p) { uint32_t v; memcpy(&v,p,4); return v; }
static uint64_t u64(const uint8_t *p) { uint64_t v; memcpy(&v,p,8); return v; }
static uint16_t u16(const uint8_t *p) { uint16_t v; memcpy(&v,p,2); return v; }
static int zeros(const uint8_t *p, int n) { while (n--) if (*p++) return 0; return 1; }
static int inspect(int fd) {
    memset(raw,0xa5,sizeof raw);
    CHECK(proc_pidfdinfo(getpid(),fd,3,raw,sizeof raw)==792);
    CHECK(u64(raw+792)==UINT64_C(0xa5a5a5a5a5a5a5a5));
    CHECK(!u64(raw+8) && u32(raw+16)==2 && !u32(raw+20));
    CHECK(zeros(si,136) && u64(si+136) && u64(si+144) && u64(si+136)!=u64(si+144));
    CHECK(u32(si+152)==SOCK_DGRAM && u32(si+156)==2 && u32(si+160)==PF_SYSTEM);
    CHECK(zeros(si+170,14) && u32(si+232)==6 && !u32(si+236) && zeros(si+360,408));
    return 0;
}
static int option(int fd, int name) {
    int value = -1; socklen_t n = sizeof value;
    return getsockopt(fd,SOL_SOCKET,name,&value,&n) || n!=4 ? -1 : value;
}
int main(void) {
    int fd=socket(PF_SYSTEM,SOCK_DGRAM,2);
    CHECK(fd>=0 && !inspect(fd));
    const uint64_t so=u64(si+136), pcb=u64(si+144);
    CHECK(u32(raw)==3 && !u32(raw+4) && !u16(si+168));
    CHECK(zeros(si+240,120) && option(fd,SO_RCVBUF)==0 && option(fd,SO_SNDBUF)==0);
    CHECK(u16(si+204)==4 && !u16(si+228));
    CHECK(proc_pidfdinfo(getpid(),fd,3,(void*)(uintptr_t)1,792)==0 && errno==EFAULT);
    struct ctl_info info={0,"com.apple.netsrc"};
    CHECK(!ioctl(fd,CTLIOCGINFO,&info) && info.id);
    struct ctl_addr addr={32,PF_SYSTEM,2,info.id}, peer={0};
    CHECK(!connect(fd,(struct sockaddr*)&addr,sizeof addr));
    socklen_t len=sizeof peer;
    CHECK(!getpeername(fd,(struct sockaddr*)&peer,&len) && len==32 && peer.id==info.id && peer.unit);
    CHECK(!inspect(fd) && u64(si+136)==so && u64(si+144)==pcb && u16(si+168)==2);
    CHECK(u32(si+240)==info.id && u32(si+244)==UINT32_MAX && !u32(si+248));
    CHECK(u32(si+252)==8192 && u32(si+256)==2048 && u32(si+260)==peer.unit);
    CHECK(!memcmp(si+264,info.name,96) && option(fd,SO_RCVBUF)==8192 && option(fd,SO_SNDBUF)==2048);
    CHECK(u32(si+188)==8192 && u32(si+196)==65536 && u32(si+200)==1 && option(fd,SO_RCVLOWAT)==1);
    CHECK(u32(si+212)==2048 && u32(si+220)==16384 && u32(si+224)==2048 && option(fd,SO_SNDLOWAT)==2048);

    int alias=dup(fd);
    CHECK(alias>=0 && !fcntl(fd,F_SETFD,FD_CLOEXEC) && !fcntl(alias,F_SETFL,O_NONBLOCK|O_ASYNC));
    int cap=96,huge=INT32_MAX;
    CHECK(!setsockopt(alias,SOL_SOCKET,SO_RCVBUF,&cap,4));
    CHECK(setsockopt(alias,SOL_SOCKET,SO_RCVBUF,&huge,4)==-1 && errno==ENOBUFS);
    struct timeval timeout={1,234567};
    CHECK(!setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof timeout));
    struct linger linger={1,2};
    CHECK(!setsockopt(fd,SOL_SOCKET,0x1080,&linger,sizeof linger));
    CHECK(!inspect(alias) && u32(raw)==0x47 && u32(raw+4)==1 && u16(si+168)==0x302);
    CHECK(u16(si+164)==0x80 && u16(si+166)==200 && u16(si+206)==123);
    CHECK(u16(si+204)==0x214 && u16(si+228)==0x10 && u32(si+188)==96 && u32(si+196)==768);
    CHECK(!inspect(fd) && u32(raw+4)==3 && u64(si+136)==so && u64(si+144)==pcb);
    CHECK(!close(alias) && !fcntl(fd,F_SETFL,O_NONBLOCK) && !inspect(fd) && u32(raw+4)==2);
    int q=kqueue(); struct kevent ev;
    EV_SET(&ev,fd,EVFILT_READ,EV_ADD,0,0,NULL);
    CHECK(q>=0 && !kevent(q,&ev,1,NULL,0,NULL) && !inspect(fd) && u16(si+204)==0x244);
    unsigned char req[36]={2}, reply[56];
    struct sockaddr_in loop={.sin_len=16,.sin_family=AF_INET,.sin_addr.s_addr=htonl(INADDR_LOOPBACK)};
    memcpy(req+8,&loop,sizeof loop);
    CHECK(send(fd,req,sizeof req,0)==36);
    CHECK(send(fd,req,sizeof req,0)==-1 && errno==ENOBUFS);
    req[0]=1;
    CHECK(send(fd,req,sizeof req,0)==36);
    int pending=0;
    CHECK(!ioctl(fd,FIONREAD,&pending) && pending==96);
    CHECK(recv(fd,reply,sizeof reply,MSG_PEEK)==56 && !inspect(fd));
    CHECK(u32(si+184)==96 && u32(si+192)==1024 && !u32(si+208) && !u32(si+216));
    struct timespec now={0};
    CHECK(kevent(q,NULL,0,&ev,1,&now)==1 && ev.data==96);
    EV_SET(&ev,fd,EVFILT_READ,EV_DELETE,0,0,NULL);
    CHECK(!kevent(q,&ev,1,NULL,0,NULL) && !close(q));
    CHECK(recv(fd,reply,5,0)==5 && !inspect(fd) && u16(si+204)==0x204);
    CHECK(u32(si+184)==40 && u32(si+192)==512);
    CHECK(recv(fd,reply,sizeof reply,0)==40 && !inspect(fd) && !u32(si+184) && !u32(si+192));
    int second=socket(PF_SYSTEM,SOCK_DGRAM,2);
    CHECK(second>=0 && connect(second,(struct sockaddr*)&peer,32)==-1 && errno==EBUSY);
    CHECK(!close(fd) && !connect(second,(struct sockaddr*)&addr,32));
    CHECK(!inspect(second) && u32(si+260)==peer.unit && u64(si+136)!=so && u64(si+144)!=pcb);
    CHECK(!close(second));
    puts("kernel control socketinfo verified: 792 bytes, aliases, units, queue, peek and knotes");
    return 0;
}
