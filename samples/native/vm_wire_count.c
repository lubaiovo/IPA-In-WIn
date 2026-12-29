// xnu-10002.81.5 kern_mib.c HW_USERMEM, kern/host.c vm_stats,
// vm_map.c vm_map_wire / vm_map_unwire. Count physical pages, not aliases.
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

extern kern_return_t mach_vm_remap(mach_port_t, mach_vm_address_t *, mach_vm_size_t, mach_vm_offset_t,
    int, mach_port_t, mach_vm_address_t, boolean_t, vm_prot_t *, vm_prot_t *, vm_inherit_t);
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "wire count line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static uint32_t mem(void) {
    int mib[] = {CTL_HW, HW_USERMEM};
    uint32_t v;
    size_t n = sizeof(v);
    CHECK(!sysctl(mib, 2, &v, &n, NULL, 0) && n == 4);
    return v;
}
static void compare(uint32_t expected, mach_msg_type_number_t revision) {
    uint32_t named;
    uint64_t physical;
    size_t n = sizeof(physical);
    CHECK(!sysctlbyname("hw.memsize", &physical, &n, NULL, 0) && n == 8);
    n = sizeof(named);
    CHECK(!sysctlbyname("hw.usermem", &named, &n, NULL, 0) && n == 4);
    // host.c rate_limit_host_statistics: a third query of one revision
    // within a second can legitimately return the second snapshot. Use a
    // different revision for each comparison. All have wire_count at +12.
    vm_statistics64_data_t stats = {0};
    mach_msg_type_number_t count = revision;
    mach_port_t host = mach_host_self();
    if (revision == HOST_VM_INFO_COUNT)
        CHECK(!host_statistics(host, HOST_VM_INFO, (host_info_t)&stats, &count));
    else CHECK(!host_statistics64(host, HOST_VM_INFO64, (host_info64_t)&stats, &count));
    CHECK(count == revision);
    CHECK(!mach_port_deallocate(mach_task_self(), host));
    uint32_t full = (uint32_t)(physical - (uint64_t)getpagesize() * stats.wire_count);
    if (named != full || full != expected)
        fprintf(stderr, "named=%u full=%u wires=%u expected=%u\n", named, full, stats.wire_count, expected);
    CHECK(named == full && full == expected);
}
int main(void) {
    const uint32_t p = getpagesize(), size = 64U << 20;
    const int rw = PROT_READ | PROT_WRITE;
    unsigned char *data = mmap(NULL, size, rw, MAP_PRIVATE | MAP_ANON, -1, 0);
    CHECK(data != MAP_FAILED);
    for (unsigned i=0; i<size; i+=p) data[i] = (unsigned char)(i/p);
    mach_vm_address_t dest = 0;
    vm_prot_t cur, max;
    mach_port_t task = mach_task_self();
    CHECK(!mach_vm_remap(task, &dest, 2*p, 0, VM_FLAGS_ANYWHERE, task,
                         (uintptr_t)data, FALSE, &cur, &max, VM_INHERIT_SHARE));
    unsigned char *alias = (unsigned char *)dest;
    alias[1] = 98;
    CHECK(data[1] == 98);
    char name[] = "/var/tmp/wire-count-XXXXXX";
    int fd = mkstemp(name);
    CHECK(fd >= 0 && !ftruncate(fd, 3*p));
    unsigned char *a = mmap(NULL, 2*p, rw, MAP_SHARED, fd, p);
    unsigned char *b = mmap(NULL, p, rw, MAP_SHARED, fd, 2*p);
    CHECK(a != MAP_FAILED && b != MAP_FAILED);
    a[p] = 42;
    CHECK(*b == 42);
    uint32_t base = mem();
    CHECK(!mlock(data+1, p) && !mlock(data, 1) && !mlock(alias, 2*p));
    CHECK(mem() == base-2*p);
    CHECK(!mlock(a, 2*p) && !mlock(b, p));
    compare(base-4*p, HOST_VM_INFO64_COUNT);
    CHECK(!munlock(data, 2*p) && !munmap(alias, 2*p));
    CHECK(mem() == base-3*p);
    CHECK(!munlock(data, p) && !munmap(a, 2*p));
    compare(base-p, 24);
    uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    for (int i=0; i<64; ++i) CHECK(mem() == base-p);
    uint64_t end = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    CHECK(!munmap(b, p) && !close(fd) && !unlink(name));
    CHECK(!munmap(data, size));
    compare(base, HOST_VM_INFO_COUNT);
    printf("wire aliases 4,3,1,0 depth and removal verified queries=64 elapsed_us=%llu\n",
           (unsigned long long)((end-start)/1000));
    return 0;
}
