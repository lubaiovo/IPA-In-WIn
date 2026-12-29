// Darwin fcntl.h FMASK/FCNTLFLAGS and vfs_vnops.c vn_write (21D61).
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>
#include <unistd.h>

#define CHECK(test) do { if (!(test)) { fprintf(stderr, "sync failure line %d errno %d\n",__LINE__,errno); return 1; } } while (0)
int main(int argc, char **argv) {
    char path[1024], buf[16] = {0};
    CHECK(getenv("HOME") && snprintf(path,sizeof path,"%s/Documents/synchronous.bin",getenv("HOME")) < sizeof path);
    if (argc == 2 && !strcmp(argv[1],"read")) {
        int fd = open(path,O_RDONLY|O_DSYNC);
        CHECK(fd >= 0 && fcntl(fd,F_GETFL) == (O_RDONLY|O_DSYNC));
        CHECK(read(fd,buf,sizeof buf)==6 && !memcmp(buf,"aXcdef",6));
        CHECK(write(fd,"!",1)==-1 && errno==EBADF);
        CHECK(close(fd)==0);
        puts("PASS sync restart");
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1],"vector")) {
        int file=open(path,O_CREAT|O_WRONLY,0600);
        CHECK(file>=0 && fcntl(file,F_SETFL,O_DSYNC)==0);
        struct iovec vec[]={{"aX",2},{"cdef",4}};
        CHECK(writev(file,vec,2)==6);
        puts("PASS sync before close");
        fflush(stdout);
        sleep(30);
        return 2;
    }
    int fd = open(path,O_CREAT|O_WRONLY|O_APPEND|O_SYNC,0700);
    CHECK(fd >= 0 && fcntl(fd,F_GETFL)==(O_WRONLY|O_APPEND|O_SYNC));
    CHECK(write(fd,"abc",3)==3);
    CHECK(lseek(fd,0,SEEK_SET)==0);
    CHECK(pwrite(fd,"X",1,1)==1 && lseek(fd,0,SEEK_CUR)==0);
    int alias=dup(fd);
    CHECK(alias>=0 && fcntl(alias,F_SETFL,O_DSYNC|O_APPEND)==0);
    CHECK(fcntl(fd,F_GETFL)==(O_WRONLY|O_DSYNC|O_APPEND));
    struct iovec vec[]={{"d",1},{"ef",2}};
    CHECK(writev(alias,vec,2)==3 && lseek(fd,0,SEEK_CUR)==6);
    CHECK(fcntl(fd,F_SETFL,O_SYNC|O_DSYNC)==0);
    CHECK(fcntl(alias,F_GETFL)==(O_WRONLY|O_SYNC|O_DSYNC));
    CHECK(pwrite(fd,"?",1,-1)==-1 && errno==EINVAL);
    CHECK(fcntl(alias,F_SETFL,0)==0 && fcntl(fd,F_GETFL)==O_WRONLY);
    // The host can stop this process before close or orderly shutdown.
    puts("PASS sync before close");
    fflush(stdout);
    if (argc == 2 && !strcmp(argv[1],"hold")) sleep(30);
    CHECK(close(alias)==0 && close(fd)==0);
    return 0;
}
