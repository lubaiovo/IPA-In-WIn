// Raw timeval inputs for the 21D61 APFS timestamp conversion boundary.
// Expected outputs are fixed from the compiled filesystem's integer algorithm.
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

struct Case { int64_t sec; int32_t usec; int64_t want_sec, want_nsec; };
static const struct Case cases[] = {
    {123, 999999, 123, 999999000},
    {123, 1000000, 124, 0},
    {123, 1000001, 124, 1000},
    {123, INT32_MAX, 2270, 483647000},
    {123, -1, 122, 999999000},
    {0, -1, 0, -1000},
    {-123, 1, -122, -999999000},
    {-123, -1000000, -124, 0},
    {-123, INT32_MIN, -2270, -483648000},
    {INT64_MAX, INT32_MIN, 9223372036LL, 854775807},
    {INT64_MIN, INT32_MAX, -9223372036LL, -854775808},
    {9223372036LL, 854775, 9223372036LL, 854775000},
    {9223372036LL, 854776, 9223372036LL, 854775807},
    {-9223372036LL, -854775, -9223372036LL, -854775000},
    {-9223372036LL, -854776, -9223372036LL, -854775808},
    // APFS saturates at the overflowing intermediate multiply, even though
    // adding the negative remainder in wider arithmetic could bring it back.
    {9223372037LL, -145225, 9223372036LL, 854775807},
    {-9223372037LL, 145225, -9223372036LL, -854775808},
    {1797240000, 1000000, 1797240001, 0},
};
static int verify(const char *path, int fd, const struct Case *a, const struct Case *m) {
    struct stat st;
    struct attrlist attrs = {.bitmapcount=ATTR_BIT_MAP_COUNT, .commonattr=ATTR_CMN_MODTIME|ATTR_CMN_ACCTIME};
    struct __attribute__((packed,aligned(4))) {
        uint32_t length;
        struct timespec modification, access;
    } record;
    if (fstat(fd,&st)) return 0;
    if (st.st_atimespec.tv_sec!=a->want_sec || st.st_atimespec.tv_nsec!=a->want_nsec ||
        st.st_mtimespec.tv_sec!=m->want_sec || st.st_mtimespec.tv_nsec!=m->want_nsec) return 0;
    if (stat(path,&st) || getattrlist(path,&attrs,&record,sizeof record,0)) return 0;
    return record.length==sizeof record &&
        st.st_atimespec.tv_sec==a->want_sec && st.st_atimespec.tv_nsec==a->want_nsec &&
        st.st_mtimespec.tv_sec==m->want_sec && st.st_mtimespec.tv_nsec==m->want_nsec &&
        record.access.tv_sec==a->want_sec && record.access.tv_nsec==a->want_nsec &&
        record.modification.tv_sec==m->want_sec && record.modification.tv_nsec==m->want_nsec;
}
int main(int argc,char **argv) {
    const char *path="/private/var/tmp/timeval-boundary";
    int read_only=argc>1 && !strcmp(argv[1],"read");
    int fd=open(path,read_only?O_RDWR:O_CREAT|O_EXCL|O_RDWR,0600);
    if(fd<0)return 2;
    size_t n=sizeof cases/sizeof cases[0];
    if(read_only) {
        if(!verify(path,fd,&cases[n-1],&cases[0]) || close(fd) || unlink(path)) return 3;
        puts("timeval boundary persisted");
        return 0;
    }
    for(size_t i=0;i<n;++i) {
        const struct Case *a=&cases[i],*m=&cases[n-i-1];
        struct timeval tv[2]={{a->sec,a->usec},{m->sec,m->usec}};
        for(int by_fd=0;by_fd<2;++by_fd) {
            int rc=by_fd?futimes(fd,tv):utimes(path,tv);
            if(rc || !verify(path,fd,a,m)) {
                printf("case=%zu fd=%d rc=%d errno=%d\n",i,by_fd,rc,errno);return 4;
            }
        }
    }
    if(close(fd))return 5;
    printf("timeval boundary %zu path/fd pairs verified\n",n);
    return 0;
}
