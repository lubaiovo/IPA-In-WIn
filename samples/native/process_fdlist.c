// xnu-10002.81.5 bsd/sys/proc_info.h PROC_PIDLISTFDS, proc_fdinfo.
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/event.h>
#include <sys/socket.h>
#include <unistd.h>

extern int proc_pidinfo(int, int, uint64_t, void *, int);
struct entry { int32_t fd; uint32_t type; };
#define CHECK(x) do { if (!(x)) { printf("fdlist line %d errno %d\n",__LINE__,errno); return 1; } } while (0)
int main(void) {
    int pid=getpid(), p[2];
    CHECK(proc_pidinfo(pid,1,0,NULL,0)==(25+20)*8);
    int dir=open("/var/tmp",O_RDONLY), q=kqueue(), sock=socket(AF_INET,SOCK_DGRAM,0);
    CHECK(dir>=0 && q>=0 && sock>=0 && !pipe(p));
    int alias=dup(q); CHECK(alias>=0 && !close(q));
    struct entry a[32];
    int n=proc_pidinfo(pid,1,0,a,sizeof a);
    CHECK(n>=5*8 && n%8==0);
    int seen=0;
    for (int i=0;i<n/8;++i) {
        CHECK(!i || a[i-1].fd<a[i].fd);
        CHECK(a[i].fd!=q);
        if (a[i].fd==dir) { CHECK(a[i].type==1); ++seen; }
        if (a[i].fd==sock) { CHECK(a[i].type==2); ++seen; }
        if (a[i].fd==alias) { CHECK(a[i].type==5); ++seen; }
        if (a[i].fd==p[0] || a[i].fd==p[1]) { CHECK(a[i].type==6); ++seen; }
    }
    CHECK(seen==5);
    struct entry small[2]={{},{-1,0}};
    CHECK(proc_pidinfo(pid,1,0,small,15)==8 && small[0].fd==a[0].fd && small[0].type==a[0].type && small[1].fd==-1);
    CHECK(!proc_pidinfo(pid+1,1,0,a,7) && errno==ENOMEM);
    CHECK(!proc_pidinfo(pid+1,1,0,a,8) && errno==ESRCH);
    CHECK(!proc_pidinfo(pid,1,0,(void*)1,8) && errno==EFAULT);
    CHECK(!close(dir) && !close(sock) && !close(alias) && !close(p[0]) && !close(p[1]));
    puts("fdlist: capacity+20 sorted hole alias vnode socket queue pipe short faults");
    return 0;
}
