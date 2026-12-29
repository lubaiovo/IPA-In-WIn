// Large mappings of a file that cannot change, here one of the bundle. mmap reads nothing: a page comes from the file
// when it is first touched (xnu-10002.81.5 kern_mman.c mmap -> vm_map_enter_mem_object, the vnode pager at the fault).
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach-o/dyld.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
extern kern_return_t mach_make_memory_entry_64(mach_port_t, memory_object_size_t *, memory_object_offset_t, vm_prot_t,
                                               mach_port_t *, mach_port_t);
extern kern_return_t mach_vm_map(mach_port_t, mach_vm_address_t *, mach_vm_size_t, mach_vm_offset_t, int, mach_port_t,
                                 memory_object_offset_t, boolean_t, vm_prot_t, vm_prot_t, vm_inherit_t);
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "large file map line %d: %s (errno %d)\n", __LINE__, #x, errno); return 1; } } while (0)

// The byte of the file at an offset (tests/verify_native_probes.py writes the same).
static unsigned char want(uint64_t i) { return (unsigned char)((i >> 14) * 31 + (i >> 7) * 5 + i * 7); }
static int same(const volatile unsigned char *p, uint64_t from, uint64_t count) {
    for (uint64_t i = 0; i < count; ++i)
        if (p[i] != want(from + i)) return 0;
    return 1;
}
static double us(uint64_t ticks) {
    mach_timebase_info_data_t base;
    mach_timebase_info(&base);
    return (double)ticks * base.numer / base.denom / 1000;
}
static struct { const unsigned char *at; uint64_t size; } whole;
static void *read_whole(void *arg) { return (void *)(intptr_t)same(whole.at + (uintptr_t)arg, (uintptr_t)arg, whole.size - (uintptr_t)arg); }

int main(void) {
    char path[1024];
    uint32_t length = sizeof path;
    CHECK(!_NSGetExecutablePath(path, &length));
    strcpy(strrchr(path, '/') + 1, "blob.bin");
    const int fd = open(path, O_RDONLY);
    struct stat st;
    CHECK(fd >= 0 && !fstat(fd, &st));
    const size_t page = getpagesize(), size = (size_t)st.st_size, pages = (size + page - 1) / page;
    CHECK(size > (4u << 20) && size % page);

    // Shared and read-only.
    uint64_t t = mach_absolute_time();
    unsigned char *s = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);
    const double shared_us = us(mach_absolute_time() - t);
    CHECK(s != MAP_FAILED);
    CHECK(same(s + 37 * page + 11, 37 * page + 11, 3 * page) && same(s, 0, 64) && same(s + size - 100, size - 100, 100));
    for (size_t i = size; i < pages * page; ++i) CHECK(!s[i]); // the rest of the last page
    // kern_mman.c mmap: a shared mapping of a descriptor without FWRITE has no VM_PROT_WRITE in its maximum.
    CHECK(mprotect(s + 41 * page, page, PROT_READ | PROT_WRITE) == -1 && errno == EACCES);
    CHECK(!mprotect(s + 40 * page, page, PROT_NONE) && !mprotect(s + 40 * page, page, PROT_READ) && same(s + 40 * page, 40 * page, page));

    // Private and writable: what is written stays in the mapping.
    t = mach_absolute_time();
    unsigned char *w = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    const double private_us = us(mach_absolute_time() - t);
    CHECK(w != MAP_FAILED && same(w + 100 * page - 5, 100 * page - 5, 10));
    w[100 * page] ^= 0xff;
    w[5 * page + 3] = 1; // the first touch of this page is the write
    unsigned char c = 0;
    CHECK(pread(fd, &c, 1, 100 * page) == 1 && c == want(100 * page) && s[100 * page] == c);
    CHECK(w[100 * page] == (unsigned char)~c && same(w + 100 * page + 1, 100 * page + 1, page - 1));
    CHECK(w[5 * page + 3] == 1 && same(w + 5 * page + 4, 5 * page + 4, page - 4) && same(w + 5 * page, 5 * page, 3));
    CHECK(s[5 * page + 3] == want(5 * page + 3));

    // From an offset to the end.
    unsigned char *o = mmap(NULL, size - 3 * page, PROT_READ, MAP_PRIVATE, fd, 3 * page);
    CHECK(o != MAP_FAILED && same(o, 3 * page, 2 * page) && same(o + size - 3 * page - 10, size - 10, 10));

    // The middle goes, pages are wired, a part is named and mapped once more.
    CHECK(!munmap(s + 10 * page, 20 * page) && same(s + 9 * page, 9 * page, page) && same(s + 30 * page, 30 * page, page));
    CHECK(!mlock(s + 50 * page, 4 * page) && same(s + 50 * page, 50 * page, 4 * page) && !munlock(s + 50 * page, 4 * page));
    mach_port_t entry = MACH_PORT_NULL;
    memory_object_size_t named = 2 * page;
    CHECK(!mach_make_memory_entry_64(mach_task_self(), &named, (uintptr_t)o + 5 * page, VM_PROT_READ, &entry, MACH_PORT_NULL));
    mach_vm_address_t again = 0;
    CHECK(named == 2 * page && !mach_vm_map(mach_task_self(), &again, named, 0, VM_FLAGS_ANYWHERE, entry, 0, FALSE, VM_PROT_READ,
                                           VM_PROT_READ, VM_INHERIT_NONE));
    CHECK(same((unsigned char *)(uintptr_t)again, 8 * page, 2 * page) && same(o + 5 * page, 8 * page, 2 * page));

    // Four threads read a mapping that nothing has touched.
    whole.at = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    whole.size = size;
    CHECK(whole.at != MAP_FAILED);
    pthread_t threads[4];
    for (int i = 0; i < 4; ++i) CHECK(!pthread_create(&threads[i], NULL, read_whole, (void *)(uintptr_t)(i * 3 * page + i)));
    for (int i = 0; i < 4; ++i) {
        void *ok = NULL;
        CHECK(!pthread_join(threads[i], &ok) && ok);
    }
    CHECK(!munmap(s, 10 * page) && !munmap(w, size) && !munmap(o, size - 3 * page) && !close(fd));
    fprintf(stderr, "[large file map] %zu KiB: shared %.0f us, private %.0f us\n", size >> 10, shared_us, private_us);
    puts("large file maps OK");
    return 0;
}
