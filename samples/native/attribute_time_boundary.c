// 21D61 APFS signed nanosecond storage and staged overflow boundaries.
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/stat.h>
#include <unistd.h>
struct Case { int64_t s,n,ws,wn; };
static const struct Case cases[] = {
    {123,1000000000,124,0}, {0,-1000,0,-1000},
    {-1,500000000,0,-500000000},
    {9223372037LL,-145224194,9223372036LL,854775807},
    {-9223372037LL,145224193,-9223372036LL,-854775808},
    {INT64_MAX,1000000000,9223372036LL,854775807},
    {INT64_MIN,-1000000000,-9223372036LL,-854775808},
    {0,INT64_MIN,-9223372036LL,-854775808},
    {0,INT64_MAX,9223372036LL,854775807},
    {1,-1500000000,0,-500000000},
    {-1,1500000000,0,500000000}
};
static int same(struct timespec t,const struct Case *c) {
    return t.tv_sec==c->ws && t.tv_nsec==c->wn;
}
static int check(int fd,const struct Case *c) {
    struct stat s;
    struct attrlist a={.bitmapcount=ATTR_BIT_MAP_COUNT,
        .commonattr=ATTR_CMN_CRTIME|ATTR_CMN_MODTIME|ATTR_CMN_ACCTIME};
    struct __attribute__((packed,aligned(4))) {uint32_t len;struct timespec b,m,a;} r;
    return !fstat(fd,&s) && !fgetattrlist(fd,&a,&r,sizeof r,0) && r.len==sizeof r &&
        same(s.st_birthtimespec,c) && same(s.st_atimespec,c) && same(s.st_mtimespec,c) &&
        same(r.b,c) && same(r.a,c) && same(r.m,c);
}
int main(int argc,char **argv) {
    const char *path="/private/var/tmp/attr-time-boundary";
    int read_only=argc>1 && !strcmp(argv[1],"read");
    int fd=open(path,read_only?O_RDWR:O_CREAT|O_EXCL|O_RDWR,0600);
    if(fd<0) return 2;
    const size_t count=sizeof cases/sizeof cases[0];
    if(read_only) {
        if(!check(fd,&cases[count-1]) || close(fd) || unlink(path)) return 3;
        puts("attribute time boundary persisted"); return 0;
    }
    struct attrlist a={.bitmapcount=ATTR_BIT_MAP_COUNT,
        .commonattr=ATTR_CMN_CRTIME|ATTR_CMN_MODTIME|ATTR_CMN_ACCTIME};
    for(size_t i=0;i<count;++i) {
        struct timespec t[3];
        for(size_t k=0;k<3;++k)t[k]=(struct timespec){cases[i].s,cases[i].n};
        for(int by_fd=0;by_fd<2;++by_fd) {
            int rc=by_fd?fsetattrlist(fd,&a,t,sizeof t,0):setattrlist(path,&a,t,sizeof t,0);
            if(rc || !check(fd,&cases[i])) {printf("attr case=%zu fd=%d rc=%d\n",i,by_fd,rc);return 4;}
        }
    }
    // Setting mtime alone can lower implicit birth; supplying birth keeps it.
    struct timespec earlier={0,1000};
    a.commonattr=ATTR_CMN_MODTIME;
    struct stat s;
    if(fsetattrlist(fd,&a,&earlier,sizeof earlier,0) || fstat(fd,&s) ||
       s.st_birthtimespec.tv_sec || s.st_birthtimespec.tv_nsec!=1000) return 5;
    a.commonattr=ATTR_CMN_CRTIME|ATTR_CMN_MODTIME|ATTR_CMN_ACCTIME;
    struct timespec last[3];
    for(size_t k=0;k<3;++k)last[k]=(struct timespec){cases[count-1].s,cases[count-1].n};
    if(fsetattrlist(fd,&a,last,sizeof last,0) || !check(fd,&cases[count-1]) || close(fd))return 6;
    printf("attribute time boundary %zu path/fd triples and birth bound verified\n",count);
    return 0;
}
