// xnu-10002.81.5 sys/fcntl.h, kern_descrip.c fcntl_nocancel and ubc_subr.c.
#include <errno.h>
#include <fcntl.h>
#include <mach-o/loader.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { printf("addsigs line %d errno %d\n", __LINE__, errno); return 1; } } while (0)
#define ERROR(x,e) CHECK((x) == -1 && errno == (e))
struct args { off_t base; const void *blob; size_t size; };
enum { add = 59, get_end = 97 };

static int invalid(int fd) {
    // osfmk/kern/cs_blobs.h: ad hoc SHA256 CD, one 4K slot. No CMS or Team ID.
    unsigned char b[20+144] = {};
    unsigned char *cd = b+20;
    #define PUT(p,v) do { uint32_t w = __builtin_bswap32(v); memcpy(p,&w,4); } while (0)
    PUT(b,0xfade0cc0); PUT(b+4,sizeof b); PUT(b+8,1); PUT(b+16,20);
    PUT(cd,0xfade0c02); PUT(cd+4,144); PUT(cd+8,0x20400); PUT(cd+12,2);
    PUT(cd+16,112); PUT(cd+20,88); PUT(cd+28,1); PUT(cd+32,4096);
    cd[36]=32; cd[37]=2; cd[39]=12; strcpy((char*)cd+88,"test");
    struct args a = {0,b,sizeof b};
    int pipes[2]; CHECK(!pipe(pipes));
    ERROR(fcntl(pipes[0],add,NULL),EBADF);
    CHECK(!close(pipes[0]) && !close(pipes[1]));
    ERROR(fcntl(fd,add,NULL),EFAULT);
    a.blob=NULL; a.size=40*1024*1024+1;
    ERROR(fcntl(fd,add,&a),E2BIG);
    --a.size; ERROR(fcntl(fd,add,&a),EFAULT);
    a.blob=b; a.size=sizeof b-1; ERROR(fcntl(fd,add,&a),EBADEXEC);
    ++a.size; PUT(b+16,sizeof b-4); ERROR(fcntl(fd,add,&a),EBADEXEC);
    PUT(b+16,20); cd[39]=13; ERROR(fcntl(fd,add,&a),EBADEXEC);
    cd[39]=12; PUT(cd+28,2); ERROR(fcntl(fd,add,&a),EBADEXEC);
    PUT(cd+28,1); PUT(cd+20,144); ERROR(fcntl(fd,add,&a),EBADEXEC);
    PUT(cd+20,88); ERROR(fcntl(fd,add,&a),EPERM);
    a.base=-1; ERROR(fcntl(fd,add,&a),EPERM); // policy precedes coverage
    a.base=0; a.blob=cd; a.size=144; ERROR(fcntl(fd,add,&a),EPERM);
    a.size=4; ERROR(fcntl(fd,add,&a),EBADEXEC); // no negative or positive cache entry
    puts("addsigs: copyin limit malformed and unlisted ad hoc EPERM");
    return 0;
}

static int lifetime(int fd, const char *path) {
    // Use the device's own trusted signature, never a test trust root. Read
    // just LC_CODE_SIGNATURE and its data; the target contains unrelated bytes.
    int src=open("/usr/lib/dyld",O_RDONLY); CHECK(src>=0);
    struct mach_header_64 h;
    CHECK(read(src,&h,sizeof h)==sizeof h && h.magic==MH_MAGIC_64);
    off_t pos=sizeof h;
    struct linkedit_data_command lc={};
    for (unsigned i=0; i<h.ncmds; ++i) {
        CHECK(pread(src,&lc,sizeof lc,pos)==sizeof lc);
        if (lc.cmd==LC_CODE_SIGNATURE) break;
        pos+=lc.cmdsize;
    }
    CHECK(lc.cmd==LC_CODE_SIGNATURE && lc.datasize);
    void *blob=malloc(lc.datasize);
    CHECK(blob && pread(src,blob,lc.datasize,lc.dataoff)==lc.datasize && !close(src));
    struct args a={-1,blob,lc.datasize};
    ERROR(fcntl(fd,add,&a),EINVAL);
    a.base=INT64_MAX; ERROR(fcntl(fd,add,&a),EINVAL);
    CHECK(!ftruncate(fd,0x4000+lc.dataoff) && pwrite(fd,"not dyld",8,0x4000)==8);
    a.base=0x4000; // CPU_TYPE_ANY: not a Mach-O slice
    CHECK(!fcntl(fd,add,&a) && a.base==0x4000 && a.blob==blob && a.size==lc.datasize);
    struct args probe={0,NULL,SIZE_MAX};
    ERROR(fcntl(fd,add,&probe),E2BIG);
    a.base=0; ERROR(fcntl(fd,add,&a),EALREADY);
    probe.base=0x4000; CHECK(!fcntl(fd,add,&probe) && probe.base==0x4000);
    ++probe.base; CHECK(!fcntl(fd,get_end,&probe));
    off_t end=(lc.dataoff+4095)&~4095u;
    CHECK(probe.base==end);
    probe.base=0x4000+end; ERROR(fcntl(fd,add,&probe),E2BIG);
    a.base=probe.base; CHECK(!fcntl(fd,add,&a)); // even past EOF
    // AMFI mpo_vnode_notify_open invalidates on a *new* FWRITE open,
    // not a write via a descriptor that predates registration.
    CHECK(pwrite(fd,"y",1,0x4000)==1);
    CHECK(!close(fd));
    fd=open(path,O_WRONLY); CHECK(fd>=0);
    CHECK(!fcntl(fd,add,&probe));
    int second=open(path,O_RDONLY); CHECK(second>=0);
    probe.base=0x4000; CHECK(!fcntl(second,add,&probe));
    CHECK(pwrite(fd,"x",1,0x4000)==1 && !close(fd));
    CHECK(!fcntl(second,add,&probe) && !close(second));
    fd=open(path,O_RDONLY); CHECK(fd>=0);
    ERROR(fcntl(fd,add,&probe),E2BIG);
    probe.base+=end; ERROR(fcntl(fd,add,&probe),E2BIG);
    // Even without a write, reopening for FWRITE invalidates at inactive.
    CHECK(!fcntl(fd,add,&a)); free(blob);
    CHECK(!close(fd)); fd=open(path,O_WRONLY); CHECK(fd>=0 && !close(fd));
    fd=open(path,O_RDONLY); CHECK(fd>=0);
    ERROR(fcntl(fd,add,&probe),E2BIG);
    CHECK(!close(fd));
    puts("addsigs: trusted mismatched file offsets overlap duplicate reopen write inactive");
    return 0;
}

int main(int argc, char **argv) {
    char path[]="/var/tmp/addsigs-XXXXXX";
    int fd=mkstemp(path); CHECK(fd>=0 && argc==2);
    if (!strcmp(argv[1],"invalid")) { CHECK(!invalid(fd)); CHECK(!close(fd)); }
    else CHECK(!lifetime(fd,path));
    CHECK(!unlink(path));
    return 0;
}
