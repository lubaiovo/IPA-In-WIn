// Many distinct guest entry points: the same read-only code page range of this
// Mach-O, mapped again and again. Each launch uses other addresses, as a large
// App does because its images move, so its stored translations keep growing.
#include <errno.h>
#include <fcntl.h>
#include <mach-o/dyld.h>
#include <mach-o/ldsyms.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

__asm__(".text\n.p2align 14\n.globl _entries\n_entries:\n.rept 32768\nret\n.endr\n");
extern const unsigned char entries[];
enum { per_map = 32768, bytes = per_map * 4, threads = 8, slots = 256 };
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "code capacity line=%d errno=%d %s\n", __LINE__, errno, #x); exit(1); } } while (0)

static unsigned char *space;
static unsigned first, maps;

static void *enter(void *number) {
    uint64_t sum = 0;
    for (unsigned map = first + (unsigned)(uintptr_t)number; map < first + maps; map += threads) {
        const unsigned char *base = space + (size_t)map * bytes;
        for (unsigned i = 0; i < per_map; ++i) // x0 comes back unchanged
            sum += ((uint64_t (*)(uint64_t))(base + i * 4))(i) == i;
    }
    return (void *)(uintptr_t)sum;
}

int main(int argc, char **argv) {
    CHECK(argc == 3);
    first = atoi(argv[1]), maps = atoi(argv[2]);
    CHECK(maps && first + maps <= slots);
    char path[4096];
    uint32_t size = sizeof path;
    CHECK(!_NSGetExecutablePath(path, &size));
    const int fd = open(path, O_RDONLY);
    const off_t at = (uintptr_t)entries - (uintptr_t)&_mh_execute_header;
    CHECK(fd >= 0 && !(at & 16383));
    // One place for all launches: only then do different numbers of maps mean different addresses.
    space = mmap((void *)0x330000000, (size_t)slots * bytes, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    CHECK(space == (void *)0x330000000);
    for (unsigned map = first; map < first + maps; ++map) {
        unsigned char *base = space + (size_t)map * bytes;
        CHECK(mmap(base, bytes, PROT_READ | PROT_EXEC, MAP_PRIVATE | MAP_FIXED, fd, at) == base);
    }
    pthread_t workers[threads];
    for (uintptr_t i = 0; i < threads; ++i) CHECK(!pthread_create(&workers[i], NULL, enter, (void *)i));
    uint64_t sum = 0;
    for (int i = 0; i < threads; ++i) {
        void *value;
        CHECK(!pthread_join(workers[i], &value));
        sum += (uintptr_t)value;
    }
    CHECK(sum == (uint64_t)maps * per_map);
    printf("code capacity entries=%llu verified\n", (unsigned long long)sum);
    return 0;
}
