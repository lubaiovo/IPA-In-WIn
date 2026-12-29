#include <sys/socket.h>
#include <sys/event.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/select.h>
#include <time.h>
#include <errno.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#define CHECK(x) do { if(!(x)) { printf("line %d errno %d\n",__LINE__,errno); return 1; } } while(0)
// Sleeps until the other end is closed: 1 when it is.
static void* closed(void* fd) {
    const int s=(int)(intptr_t)fd; fd_set set; FD_ZERO(&set); FD_SET(s,&set);
    struct timeval limit={10,0};
    return (void*)(intptr_t)select(s+1,&set,NULL,NULL,&limit);
}
// The last reference to a descriptor is in a message that nobody receives. The thread that waits for its end is asleep
// by then, and no other call follows.
static int discarded(void) {
    int way[2], passed[2]; char control[CMSG_SPACE(sizeof(int))]={0}, byte='x';
    CHECK(!socketpair(AF_UNIX,SOCK_STREAM,0,way) && !socketpair(AF_UNIX,SOCK_STREAM,0,passed));
    struct iovec io={&byte,1}; struct msghdr msg={0};
    msg.msg_iov=&io; msg.msg_iovlen=1; msg.msg_control=control; msg.msg_controllen=sizeof control;
    struct cmsghdr* c=CMSG_FIRSTHDR(&msg); c->cmsg_len=CMSG_LEN(sizeof(int)); c->cmsg_level=SOL_SOCKET; c->cmsg_type=SCM_RIGHTS;
    memcpy(CMSG_DATA(c),&passed[1],sizeof(int));
    CHECK(sendmsg(way[0],&msg,0)==1 && !close(passed[1]) && !close(way[0]));
    pthread_t waiter; void* ready=NULL; struct timespec begin,end;
    CHECK(!pthread_create(&waiter,NULL,closed,(void*)(intptr_t)passed[0]));
    const struct timespec asleep={0,300000000}; nanosleep(&asleep,NULL);
    clock_gettime(CLOCK_MONOTONIC,&begin);
    CHECK(!close(way[1]));
    CHECK(!pthread_join(waiter,&ready)); clock_gettime(CLOCK_MONOTONIC,&end);
    CHECK((intptr_t)ready==1 && end.tv_sec-begin.tv_sec<5);
    CHECK(read(passed[0],&byte,1)==0 && !close(passed[0]));
    return 0;
}
int main(void) {
    int pair[2], transferred[2];
    CHECK(socketpair(AF_UNIX,SOCK_STREAM,0,pair)==0);
    CHECK(socketpair(AF_UNIX,SOCK_STREAM,0,transferred)==0);
    struct stat sender, receiver, alias;
    int duplicate = dup(pair[0]);
    CHECK(duplicate >= 0 && !fstat(pair[0], &sender) && !fstat(duplicate, &alias) && !close(duplicate));
    CHECK(!fstat(pair[1], &receiver) && sender.st_ino != receiver.st_ino && sender.st_ino == alias.st_ino);
    CHECK(sender.st_mode == (S_IFSOCK | 0666) && sender.st_dev == (dev_t)-1 && !sender.st_size);
    CHECK(sender.st_uid == geteuid() && sender.st_gid == getegid() && sender.st_blksize == 8192);
    char control[CMSG_SPACE(sizeof(int))]={0}, byte='x';
    struct iovec io={&byte,1}; struct msghdr msg={0};
    msg.msg_iov=&io; msg.msg_iovlen=1; msg.msg_control=control; msg.msg_controllen=sizeof control;
    struct cmsghdr* c=CMSG_FIRSTHDR(&msg); c->cmsg_len=CMSG_LEN(sizeof(int)); c->cmsg_level=SOL_SOCKET; c->cmsg_type=SCM_RIGHTS;
    memcpy(CMSG_DATA(c),&transferred[1],sizeof(int));
    CHECK(sendmsg(pair[0],&msg,0)==1 && close(transferred[1])==0);
    CHECK(!fstat(pair[1], &receiver) && receiver.st_size == 1);
    memset(control,0,sizeof control); byte=0;
    CHECK(recvmsg(pair[1],&msg,MSG_PEEK)==1 && byte=='x' && msg.msg_flags==0);
    int peekfd; memcpy(&peekfd,CMSG_DATA(CMSG_FIRSTHDR(&msg)),sizeof(int)); CHECK(close(peekfd)==0);
    msg.msg_controllen=sizeof control;
    CHECK(recvmsg(pair[1],&msg,0)==1 && byte=='x' && msg.msg_flags==0);
    int received; memcpy(&received,CMSG_DATA(CMSG_FIRSTHDR(&msg)),sizeof(int));
    CHECK(write(received,"held",4)==4); char data[16384];
    CHECK(read(transferred[0],data,4)==4 && !memcmp(data,"held",4));
    CHECK(close(received)==0 && read(transferred[0],data,4)==0 && close(transferred[0])==0);
    CHECK(fcntl(pair[0],F_SETFL,O_NONBLOCK)==0);
    memset(data,'q',sizeof data);
    ssize_t sent=write(pair[0],data,sizeof data); CHECK(sent>0 && sent<sizeof data);
    CHECK(write(pair[0],data,1)==-1 && errno==EAGAIN);
    int q=kqueue(); struct kevent event,out; struct timespec zero={0};
    EV_SET(&event,pair[0],EVFILT_WRITE,EV_ADD|EV_CLEAR,0,0,0);
    CHECK(kevent(q,&event,1,&out,1,&zero)==0);
    CHECK(read(pair[1],data,sent)==sent);
    CHECK(kevent(q,NULL,0,&out,1,&zero)==1 && out.data>=sent);
    CHECK(kevent(q,NULL,0,&out,1,&zero)==0);
    CHECK(shutdown(pair[0],SHUT_WR)==0 && read(pair[1],data,1)==0);
    CHECK(!fstat(pair[0], &sender) && sender.st_mode == (S_IFSOCK | 0444));
    CHECK(!fstat(pair[1], &receiver) && receiver.st_mode == (S_IFSOCK | 0222));
    CHECK(write(pair[1],"a",1)==1 && read(pair[0],data,1)==1 && data[0]=='a');
    CHECK(close(pair[0])==0 && close(pair[1])==0 && close(q)==0);
    if (discarded()) return 1;
    puts("local stream SCM_RIGHTS, peek, retained lifetime, backpressure, kevent, half-close and a discarded descriptor verified");
    return 0;
}
