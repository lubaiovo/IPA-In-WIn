// xnu-10002.81.5 kern_mman.c msync_nocancel, vm_map.c vm_map_msync.
// File-backed shared pages, with a nonzero mmap offset and a second alias.
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static const char path[] = "/var/tmp/msync-range";
static const char moved[] = "/var/tmp/msync-moved";
static const char other[] = "/var/tmp/msync-other";
static int create(const char *name, size_t length) {
    int fd = open(name,O_CREAT|O_EXCL|O_RDWR,0600);
    if (fd<0 || ftruncate(fd,length)) return -1;
    return fd;
}

int main(int argc, char **argv) {
    const size_t p = getpagesize();
    const int bench = argc==2 && !strcmp(argv[1],"bench");
    if (argc==2 && (!strcmp(argv[1],"read") || !strcmp(argv[1],"partial") || !strcmp(argv[1],"sides"))) {
        int fd=open(moved,O_RDONLY), b=open(other,O_RDONLY);
        unsigned char v[4];
        if (fd<0 || b<0 || access(path,F_OK)!=-1 || errno!=ENOENT) return 21;
        for (unsigned i=0;i<4;++i) if (pread(fd,&v[i],1,i*p)!=1) return 22;
        unsigned char w;
        if (pread(b,&w,1,0)!=1) return 23;
        if (strcmp(argv[1],"read")) {
            // This checks our targeted writeback policy before shutdown.
            // POSIX does not guarantee that other pages stay unwritten.
            int sides = !strcmp(argv[1],"sides");
            if (memcmp(v,sides ? "\0A\0C" : "\0\0B\0",4) || w) return 24;
            puts(sides ? "msync restart A C" : "msync restart B only");
            return 0;
        }
        if (memcmp(v,"\0ABC",4) || w!='Z') return 25;
        puts("msync restart ABC Z");
        return 0;
    }
    if (argc==2 && !strcmp(argv[1],"errors")) {
        void *a=mmap(NULL,3*p,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANON,-1,0);
        if (a==MAP_FAILED || munmap((char*)a+p,p)) return 31;
        if (msync(a,0,MS_SYNC)!=-1 || errno!=EINVAL) return 32;
        if (msync((char*)a+1,p,MS_SYNC)!=-1 || errno!=EINVAL) return 33;
        if (msync(a,p,MS_SYNC|MS_ASYNC)!=-1 || errno!=EINVAL) return 34;
        if (msync((void*)(uintptr_t)(0-p),p,MS_SYNC)!=-1 || errno!=EINVAL) return 35;
        if (msync(a,3*p,MS_SYNC)!=-1 || errno!=ENOMEM) return 36;
        if (msync(a,1,0) || msync(a,p,MS_ASYNC)) return 37;
        puts("msync invalid=4 hole=ENOMEM anonymous=2");
        return 0;
    }
    int fd=create(path,4*p), second=create(other,5*p);
    if (fd<0 || second<0) return 1;
    unsigned char *a=mmap(NULL,3*p,PROT_READ|PROT_WRITE,MAP_SHARED,fd,p);
    unsigned char *alias=mmap(NULL,p,PROT_READ,MAP_SHARED,fd,2*p);
    unsigned char *b=mmap(NULL,5*p,PROT_READ|PROT_WRITE,MAP_SHARED,second,0);
    unsigned char *copy=mmap(NULL,p,PROT_READ|PROT_WRITE,MAP_PRIVATE,fd,2*p);
    if (a==MAP_FAILED || alias==MAP_FAILED || b==MAP_FAILED || copy==MAP_FAILED) return 2;
    if (rename(path,moved) || close(fd) || close(second)) return 3;
    if (bench) {
        for (int i=0;i<24;++i) {
            char name[64];
            snprintf(name,sizeof name,"/var/tmp/msync-cold-%d",i);
            int f=create(name,16*p);
            if (f<0) return 11;
            unsigned char *q=mmap(NULL,16*p,PROT_READ|PROT_WRITE,MAP_SHARED,f,0);
            if (q==MAP_FAILED || close(f)) return 12;
            memset(q,37+i,16*p);
        }
    }
    a[0]='A'; a[p]='B'; a[2*p]='C'; b[0]='Z'; copy[0]='P';
    if (argc==2 && !strcmp(argv[1],"exit")) {
        puts("msync exit with live mappings");
        return 0;
    }
    if (mprotect(a+p,p,PROT_READ) || alias[0]!='B' || msync(copy,p,MS_SYNC)) return 4;
    if (argc==2 && !strcmp(argv[1],"hole")) {
        if (munmap(a+p,p) || msync(a,3*p,MS_SYNC)!=-1 || errno!=ENOMEM) return 14;
        puts("msync live check");
        fflush(stdout);
        sleep(30);
        return 15;
    }
    if (msync(a+p,1,argc==2 && !strcmp(argv[1],"default") ? 0 : MS_SYNC)) return 5;
    if (bench) {
        const uint64_t start=clock_gettime_nsec_np(CLOCK_MONOTONIC);
        for (int i=0;i<24;++i) {
            a[0]=i;
            if (msync(a,1,MS_SYNC)) return 13;
        }
        printf("msync 24 elapsed_us=%llu\n",(unsigned long long)((clock_gettime_nsec_np(CLOCK_MONOTONIC)-start)/1000));
        a[0]='A';
    } else if (argc==2 && (!strcmp(argv[1],"hold") || !strcmp(argv[1],"default"))) {
        puts("msync live check");
        fflush(stdout);
        sleep(30);
        return 16;
    }
    if (msync(alias,p,MS_SYNC|MS_INVALIDATE) || alias[0]!='B' || copy[0]!='P') return 6;
    if (msync(a,1,MS_ASYNC) || msync(a+2*p,p,0) || msync(b,1,MS_SYNC)) return 7;
    if (munmap(a,3*p) || munmap(b,5*p) || munmap(alias,p) || munmap(copy,p)) return 8;
    puts("msync range alias private async rename close verified");
    return 0;
}
