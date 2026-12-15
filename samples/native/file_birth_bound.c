// 21D61 APFS only bounds implicit birth when at least one time is active.
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/attr.h>
#include <sys/stat.h>
#include <unistd.h>
int main(void) {
    const char *path="/private/var/tmp/atime-birth-bound";
    int fd=open(path,O_CREAT|O_EXCL|O_RDWR,0600);
    struct stat initial, after;
    if(fd<0 || fstat(fd,&initial)) return 2;
    struct attrlist one={.bitmapcount=ATTR_BIT_MAP_COUNT,.commonattr=ATTR_CMN_CRTIME};
    struct timespec future={8000000000LL,0}, access={0,0};
    if(fsetattrlist(fd,&one,&future,sizeof future,0)) return 3;
    one.commonattr=ATTR_CMN_ACCESSMASK;
    uint32_t mode=0640;
    if(fsetattrlist(fd,&one,&mode,sizeof mode,0) || fstat(fd,&after) ||
       after.st_birthtimespec.tv_sec!=future.tv_sec || after.st_birthtimespec.tv_nsec!=0) return 4;
    one.commonattr=ATTR_CMN_ACCTIME;
    if(fsetattrlist(fd,&one,&access,sizeof access,0) || fstat(fd,&after)) return 5;
    printf("birth=%lld,%ld expected=%lld,%ld\n",
       (long long)after.st_birthtimespec.tv_sec,after.st_birthtimespec.tv_nsec,
       (long long)initial.st_mtimespec.tv_sec,initial.st_mtimespec.tv_nsec);
    if(after.st_birthtimespec.tv_sec!=initial.st_mtimespec.tv_sec ||
       after.st_birthtimespec.tv_nsec!=initial.st_mtimespec.tv_nsec) return 6;
    if(close(fd) || unlink(path)) return 7;
    puts("atime-only bounds default mtime; non-time attribute preserves explicit birth");
    return 0;
}
