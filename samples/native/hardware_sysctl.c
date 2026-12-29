// What Apps and their libraries ask of hw and machdep before they choose how to compute, and names that the phone does not
// have: xnu-10002.81.5 bsd/kern/kern_mib.c, bsd/dev/arm64/sysctl.c, kern_newsysctl.c name2oid (ENOENT).
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "line %d: %s errno=%d\n", __LINE__, #c, errno); return 1; } } while (0)

static int read_int(const char* name) {
    int value = -1;
    size_t size = sizeof value;
    return sysctlbyname(name, &value, &size, NULL, 0) == 0 && size == sizeof value ? value : -1;
}

static int refused(const char* name, int error) {
    uint64_t value = 0;
    size_t size = sizeof value;
    errno = 0;
    return sysctlbyname(name, &value, &size, NULL, 0) == -1 && errno == error;
}

int main(void) {
    const int processors = read_int("hw.ncpu");
    CHECK(processors > 0);
    // xnu-10002.81.5 osfmk/arm/cpu_capabilities.h and commpage_populate.
    const uintptr_t comm = 0xfffffc000ULL;
    const uint64_t caps = *(volatile const uint64_t*)(comm + 0x10);
    CHECK(*(volatile const uint32_t*)(comm + 0x20) == (uint32_t)caps);
    CHECK((caps & 0x80) && !!(caps & 0x8000) == (processors == 1));
    CHECK(((caps >> 16) & 255) == (unsigned)processors);
    const uint32_t family = *(volatile const uint32_t*)(comm + 0x80);
    CHECK(family && family == (uint32_t)read_int("hw.cpufamily"));
    CHECK(read_int("machdep.cpu.core_count") == processors && read_int("machdep.cpu.thread_count") == processors);
    CHECK(read_int("machdep.cpu.cores_per_package") == processors && read_int("machdep.cpu.logical_per_package") == processors);
    CHECK(read_int("machdep.virtual_address_size") == 47);
    // The size of each cache, and how many processors share it, from the memory down.
    uint64_t sizes[10], shared[10], memory = 0, l1 = 0, l2 = 0;
    size_t size = sizeof sizes;
    CHECK(sysctlbyname("hw.cachesize", sizes, &size, NULL, 0) == 0 && size == sizeof sizes);
    size = sizeof shared;
    CHECK(sysctlbyname("hw.cacheconfig", shared, &size, NULL, 0) == 0 && size == sizeof shared);
    size = 8;
    CHECK(sysctlbyname("hw.memsize", &memory, &size, NULL, 0) == 0);
    size = 8;
    CHECK(sysctlbyname("hw.l1dcachesize", &l1, &size, NULL, 0) == 0);
    size = 8;
    CHECK(sysctlbyname("hw.l2cachesize", &l2, &size, NULL, 0) == 0);
    CHECK(sizes[0] == memory && sizes[1] == l1 && sizes[2] == l2 && !sizes[3]);
    CHECK(shared[0] == (uint64_t)processors && shared[1] == 1 && shared[2] >= 1 && !shared[3]);
    char name[32] = "";
    size = sizeof name;
    CHECK(sysctlbyname("hw.perflevel0.name", name, &size, NULL, 0) == 0 && size == strlen(name) + 1 && size > 1);
    CHECK(refused("hw.l3cachesize", EINVAL) && refused("hw.perflevel0.l3cachesize", EINVAL)); // no such cache
    CHECK(read_int("kern.exclaves_status") == 0xff && read_int("hw.use_kernelmanagerd") == 0);
    // A Mac's names, an Intel's, a later system's, none's, and a node.
    CHECK(refused("sysctl.proc_translated", ENOENT) && refused("machdep.cpu.features", ENOENT));
    CHECK(refused("hw.optional.avx2_0", ENOENT) && refused("hw.cpufrequency_max", ENOENT));
    CHECK(refused("hw.optional.arm.FEAT_SME", ENOENT) && refused("kern.no_such_name", ENOENT) && refused("hw", ENOENT));
    puts("hardware sysctls verified");
    return 0;
}
