// Independent, page-aligned code inside this thin arm64 Mach-O. Map its
// original __TEXT bytes at different guest addresses. ADR must always see
// the current PC. No code or data in the file is modified by the test.
#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach-o/ldsyms.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

__asm__(".text\n.p2align 14\n.globl _first_code\n_first_code:\n"
        ".rept 8192\nadr x0, .\nadd x0,x0,#3\nret\nnop\n.endr\n"
        ".p2align 14\n.globl _other_code\n_other_code:\n"
        ".rept 8192\nadr x0, .\nadd x0,x0,#7\nret\nnop\n.endr\n");
extern const unsigned char first_code[], other_code[];
enum { count = 8192, stride = 16, bytes = count * stride };
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"image code line=%d errno=%d %s\n",__LINE__,errno,#x); return 1; } } while (0)

static int verify(unsigned char *base, unsigned delta) {
    uint64_t begin = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    for (unsigned i=0; i<count; ++i) {
        unsigned char *at = base + i * stride;
        uintptr_t (*fn)(void) = (uintptr_t (*)(void))at;
        CHECK(fn() == (uintptr_t)at + delta);
    }
    uint64_t end = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    printf("image code base=%p delta=%u count=%u elapsed_ns=%llu\n",
           base, delta, count, (unsigned long long)(end-begin));
    return 0;
}

int main(int argc, char **argv) {
    CHECK(argc == 4);
    unsigned slot = atoi(argv[1]), mode = atoi(argv[2]), delay = atoi(argv[3]);
    CHECK(slot < 64 && mode < 5 && delay <= 999999);
    char path[4096];
    uint32_t size = sizeof(path);
    CHECK(!_NSGetExecutablePath(path, &size));
    int fd = open(path, O_RDONLY);
    CHECK(fd >= 0);
    const uintptr_t header = (uintptr_t)&_mh_execute_header;
    const off_t first = (uintptr_t)first_code - header, other = (uintptr_t)other_code - header;
    CHECK(!(first & 16383) && other == first + bytes);
    unsigned char *space = mmap(NULL, 64*bytes, PROT_NONE, MAP_PRIVATE|MAP_ANON, -1, 0);
    CHECK(space != MAP_FAILED);
    unsigned char *base = space + slot * bytes;
    int flags = MAP_PRIVATE|MAP_FIXED;
    CHECK(mmap(base,bytes,PROT_READ|PROT_EXEC,flags,fd,first)==base);
    if (delay) CHECK(!usleep(delay));
    if (mode != 2) CHECK(!verify(base,3));
    if (mode == 4) {
        // Revisit the very same guest PCs with another rounding mode. Both
        // location descriptors should be present on the next launch.
        uint64_t old;
        __asm__ volatile("mrs %0, fpcr" : "=r"(old));
        __asm__ volatile("msr fpcr, %0" :: "r"(old ^ (1ull << 22)) : "memory");
        CHECK(!verify(base,3));
        __asm__ volatile("msr fpcr, %0" :: "r"(old) : "memory");
    } else if (mode) {
        CHECK(!mprotect(base,bytes,PROT_READ));
        if (mode == 3) {
            // The harness expects a precise guest execute fault here.
            fflush(stdout);
            uintptr_t (*revoked)(void) = (uintptr_t (*)(void))base;
            printf("unexpected revoked execution %llu\n",(unsigned long long)revoked());
            return 2;
        }
        CHECK(mmap(base,bytes,PROT_READ|PROT_EXEC,flags,fd,other)==base);
        CHECK(!verify(base,7));
    }
    CHECK(!close(fd));
    puts("image code verified");
    return 0;
}
