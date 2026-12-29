// XNU 10002.81.5 sys_pipe.c pipe_kqfilter, filt_pipelowwat, pipeclose
// and kern_event.c knote_fdclose. Only the matching fileproc owns its note.
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/event.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "pipe watch line=%d errno=%d %s\n", __LINE__, errno, #x); return 1; } } while (0)
static const struct timespec now = {0};
static int watch(int q, int fd, int filter, unsigned flags, int64_t low, long tag) {
    struct kevent ev;
    EV_SET(&ev, fd, filter, flags, low ? NOTE_LOWAT : 0, low, (void *)tag);
    return kevent(q, &ev, 1, NULL, 0, NULL);
}

static int aliases(void) {
    int a[2], b[2], q=kqueue();
    CHECK(q >= 0 && !pipe(a) && !pipe(b));
    int slot=dup(a[0]);
    CHECK(slot >= 0);
    struct kevent ev;
    for (int i=0; i<128; ++i) {
        int *first = (i&1) ? b : a;
        int *second = (i&1) ? a : b;
        CHECK(!watch(q,slot,EVFILT_READ,EV_ADD,1,11));
        CHECK(write(first[1],"a",1)==1);
        CHECK(dup2(second[0],slot)==slot);
        CHECK(write(second[1],"b",1)==1);
        CHECK(!kevent(q,NULL,0,&ev,1,&now));
        CHECK(!watch(q,slot,EVFILT_READ,EV_ADD|EV_CLEAR,1,12));
        CHECK(kevent(q,NULL,0,&ev,1,&now)==1 && ev.ident==slot && ev.data==1 &&
              !(ev.flags&EV_EOF) && ev.udata==(void*)12);
        CHECK(!kevent(q,NULL,0,&ev,1,&now));
        char c;
        CHECK(read(first[0],&c,1)==1 && c=='a');
        CHECK(read(second[0],&c,1)==1 && c=='b');
        CHECK(!watch(q,slot,EVFILT_READ,EV_DELETE,0,0));
    }
    CHECK(!close(slot) && !close(a[0]) && !close(a[1]) && !close(b[0]) && !close(b[1]) && !close(q));
    return 0;
}

static int growth(void) {
    int p[2], q=kqueue(), wq=kqueue();
    struct kevent ev;
    static char bytes[65536], copy[65536];
    for (int i=0; i<sizeof bytes; ++i) bytes[i]=(char)(i%251);
    CHECK(q>=0 && wq>=0 && !pipe(p));
    int alias=dup(p[1]);
    CHECK(alias>=0 && !watch(q,p[0],EVFILT_READ,EV_ADD,8192,41));
    CHECK(!watch(wq,alias,EVFILT_WRITE,EV_ADD,4096,42));
    CHECK(write(p[1],bytes,4096)==4096 && !kevent(q,NULL,0,&ev,1,&now));
    CHECK(write(alias,bytes+4096,61440)==61440);
    CHECK(kevent(q,NULL,0,&ev,1,&now)==1 && ev.data==65536 && !(ev.flags&EV_EOF));
    CHECK(!kevent(wq,NULL,0,&ev,1,&now));
    CHECK(read(p[0],copy,4095)==4095 && !kevent(wq,NULL,0,&ev,1,&now));
    CHECK(read(p[0],copy+4095,1)==1);
    CHECK(kevent(wq,NULL,0,&ev,1,&now)==1 && ev.ident==alias && ev.data==4096);
    CHECK(!close(p[1]));
    CHECK(kevent(q,NULL,0,&ev,1,&now)==1 && ev.data==61440 && !(ev.flags&EV_EOF));
    CHECK(read(p[0],copy+4096,61439)==61439 && !kevent(q,NULL,0,&ev,1,&now));
    CHECK(!close(alias) && !kevent(wq,NULL,0,&ev,1,&now));
    CHECK(kevent(q,NULL,0,&ev,1,&now)==1 && ev.data==1 && (ev.flags&EV_EOF));
    CHECK(read(p[0],copy+65535,1)==1 && !memcmp(bytes,copy,sizeof bytes));
    CHECK(kevent(q,NULL,0,&ev,1,&now)==1 && !ev.data && (ev.flags&EV_EOF));
    CHECK(!close(p[0]) && !close(q) && !close(wq));
    return 0;
}

int main(void) {
    CHECK(!aliases() && !growth());
    int p[64][2], q=kqueue();
    CHECK(q>=0);
    for (int i=0; i<64; ++i) CHECK(!pipe(p[i]) && !watch(q,p[i][0],EVFILT_READ,EV_ADD,0,0));
    struct kevent ev;
    uint64_t start=clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    for (int i=0; i<1000; ++i) CHECK(!kevent(q,NULL,0,&ev,1,&now));
    uint64_t elapsed=clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW)-start;
    CHECK(!close(q));
    for (int i=0; i<64; ++i) CHECK(!close(p[i][0]) && !close(p[i][1]));
    printf("pipe watch dup2=128 growth=65536 low water, EOF and 64 idle pipes verified scans=1000 elapsed_ns=%llu\n",
           (unsigned long long)elapsed);
    return 0;
}
