// xnu-10002.81.5 vm_user.c mach_make_memory_entry_internal, MAP_MEM_VM_COPY:
// vm_map_copyin_internal of the page-rounded range, kept as an is_copy named
// entry. The entry is a logical copy made at the call: the source's later
// writes do not show in it, those who map it without `copy` share the copy's
// objects, and a mapping with `copy` is private. libdispatch makes such
// entries for the large dispatch_data payloads that libxpc sends.
#include <mach/mach.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
extern kern_return_t mach_make_memory_entry_64(mach_port_t, memory_object_size_t *, memory_object_offset_t,
                                               vm_prot_t, mach_port_t *, mach_port_t);
extern kern_return_t mach_vm_allocate(mach_port_t, mach_vm_address_t *, mach_vm_size_t, int);
extern kern_return_t mach_vm_deallocate(mach_port_t, mach_vm_address_t, mach_vm_size_t);
extern kern_return_t mach_vm_protect(mach_port_t, mach_vm_address_t, mach_vm_size_t, boolean_t, vm_prot_t);
extern kern_return_t mach_vm_map(mach_port_t, mach_vm_address_t *, mach_vm_size_t, mach_vm_offset_t,
                                 int, mach_port_t, memory_object_offset_t, boolean_t,
                                 vm_prot_t, vm_prot_t, vm_inherit_t);
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"memory copy line %d: %s\n",__LINE__,#x); return 1; } } while (0)
enum { Copy = 0x200000, UseData = 0x100000, IsMask = 0x40, ReturnData = 0x100000 };
#define RW (VM_PROT_READ | VM_PROT_WRITE)

int main(void) {
    mach_port_t task = mach_task_self(), entry = MACH_PORT_NULL;
    const mach_vm_size_t page = vm_page_size;
    mach_vm_address_t source = 0, first = 0, second = 0, private_copy = 0;
    CHECK(mach_vm_allocate(task, &source, 3 * page, VM_FLAGS_ANYWHERE) == KERN_SUCCESS);
    unsigned char *bytes = (unsigned char *)source;
    for (unsigned i = 0; i < 3 * page; i++) bytes[i] = (unsigned char)(i * 7 + i / page);

    // The entry holds the bytes of the call's moment.
    memory_object_size_t size = 3 * page;
    CHECK(mach_make_memory_entry_64(task, &size, source, Copy | RW, &entry, MACH_PORT_NULL) == KERN_SUCCESS);
    CHECK(size == 3 * page && entry != MACH_PORT_NULL);
    const unsigned char before = bytes[page + 5];
    bytes[page + 5] ^= 0x5a;
    CHECK(mach_vm_map(task, &first, 3 * page, 0, VM_FLAGS_ANYWHERE, entry, 0, FALSE, RW, RW,
                      VM_INHERIT_NONE) == KERN_SUCCESS);
    CHECK(((unsigned char *)first)[page + 5] == before);
    CHECK(((unsigned char *)first)[0] == bytes[0] && ((unsigned char *)first)[3 * page - 1] == bytes[3 * page - 1]);

    // Two mappings without `copy` are of the same objects; the source is not one of them.
    CHECK(mach_vm_map(task, &second, 3 * page, 0, VM_FLAGS_ANYWHERE, entry, 0, FALSE, RW, RW,
                      VM_INHERIT_NONE) == KERN_SUCCESS);
    CHECK(second != first);
    ((unsigned char *)first)[2 * page + 9] = 0xc3;
    CHECK(((unsigned char *)second)[2 * page + 9] == 0xc3);
    CHECK(bytes[2 * page + 9] == (unsigned char)((2 * page + 9) * 7 + 2));

    // A mapping with `copy` is its own from then on, in both directions.
    CHECK(mach_vm_map(task, &private_copy, 3 * page, 0, VM_FLAGS_ANYWHERE, entry, 0, TRUE, RW, RW,
                      VM_INHERIT_NONE) == KERN_SUCCESS);
    CHECK(((unsigned char *)private_copy)[2 * page + 9] == 0xc3 && ((unsigned char *)private_copy)[page + 5] == before);
    ((unsigned char *)private_copy)[17] = 0x11;
    ((unsigned char *)first)[18] = 0x22;
    CHECK(((unsigned char *)second)[17] == bytes[17] && ((unsigned char *)second)[18] == 0x22);
    CHECK(((unsigned char *)private_copy)[18] == bytes[18]);

    // The mappings outlive the port and the source.
    CHECK(mach_port_deallocate(task, entry) == KERN_SUCCESS);
    const unsigned char kept = ((unsigned char *)second)[page];
    CHECK(mach_vm_deallocate(task, source, 3 * page) == KERN_SUCCESS);
    CHECK(((unsigned char *)second)[page] == kept && ((unsigned char *)private_copy)[page] == kept);
    CHECK(mach_vm_deallocate(task, first, 3 * page) == KERN_SUCCESS);
    CHECK(mach_vm_deallocate(task, second, 3 * page) == KERN_SUCCESS);
    CHECK(mach_vm_deallocate(task, private_copy, 3 * page) == KERN_SUCCESS);

    // The size returned is the rounded range, less the offset within the
    // page when MAP_MEM_USE_DATA_ADDR asks for the data's own address.
    source = 0;
    CHECK(mach_vm_allocate(task, &source, 3 * page, VM_FLAGS_ANYWHERE) == KERN_SUCCESS);
    bytes = (unsigned char *)source;
    memset(bytes, 0x37, 3 * page);
    bytes[13] = 0x99;
    size = 100;
    CHECK(mach_make_memory_entry_64(task, &size, source + 13, Copy | VM_PROT_READ, &entry, 0) == KERN_SUCCESS);
    CHECK(size == page);
    // The entry's protection is what was asked for, so a writable mapping of it is refused.
    first = 0;
    CHECK(mach_vm_map(task, &first, page, 0, VM_FLAGS_ANYWHERE, entry, 0, FALSE, RW, RW,
                      VM_INHERIT_NONE) == KERN_INVALID_RIGHT);
    CHECK(mach_port_deallocate(task, entry) == KERN_SUCCESS);
    size = 100;
    CHECK(mach_make_memory_entry_64(task, &size, source + 13, Copy | UseData | VM_PROT_READ, &entry, 0) == KERN_SUCCESS);
    CHECK(size == page - 13);
    first = 0;
    CHECK(mach_vm_map(task, &first, size, 0, VM_FLAGS_ANYWHERE | ReturnData, entry, 0, FALSE, VM_PROT_READ,
                      VM_PROT_READ, VM_INHERIT_NONE) == KERN_SUCCESS);
    CHECK(first % page == 13 && *(unsigned char *)first == 0x99);
    CHECK(mach_vm_deallocate(task, first - 13, page) == KERN_SUCCESS);
    CHECK(mach_port_deallocate(task, entry) == KERN_SUCCESS);

    // The requested protection is not compared with the source's: a
    // read-only source gives a writable entry, whose writes stay in the copy.
    CHECK(mach_vm_protect(task, source, page, FALSE, VM_PROT_READ) == KERN_SUCCESS);
    size = page;
    CHECK(mach_make_memory_entry_64(task, &size, source, Copy | RW, &entry, 0) == KERN_SUCCESS);
    first = 0;
    CHECK(mach_vm_map(task, &first, page, 0, VM_FLAGS_ANYWHERE, entry, 0, FALSE, RW, RW,
                      VM_INHERIT_NONE) == KERN_SUCCESS);
    *(unsigned char *)first = 0x42;
    CHECK(bytes[0] == 0x37);
    CHECK(mach_vm_deallocate(task, first, page) == KERN_SUCCESS);
    CHECK(mach_port_deallocate(task, entry) == KERN_SUCCESS);

    // vm_map_copyin_internal: an entry that cannot be read is a protection
    // failure, VM_PROT_IS_MASK or not; an empty range is an invalid argument.
    CHECK(mach_vm_protect(task, source + page, page, FALSE, VM_PROT_NONE) == KERN_SUCCESS);
    size = 3 * page;
    CHECK(mach_make_memory_entry_64(task, &size, source, Copy | VM_PROT_READ, &entry, 0) == KERN_PROTECTION_FAILURE);
    size = 3 * page;
    CHECK(mach_make_memory_entry_64(task, &size, source, Copy | IsMask | RW, &entry, 0) == KERN_PROTECTION_FAILURE);
    size = 0;
    CHECK(mach_make_memory_entry_64(task, &size, source, Copy | VM_PROT_READ, &entry, 0) == KERN_INVALID_ARGUMENT);
    // A hole in the range is an invalid address.
    CHECK(mach_vm_deallocate(task, source + 2 * page, page) == KERN_SUCCESS);
    size = page;
    CHECK(mach_make_memory_entry_64(task, &size, source + 2 * page, Copy | VM_PROT_READ, &entry, 0) ==
          KERN_INVALID_ADDRESS);
    CHECK(mach_vm_deallocate(task, source, 2 * page) == KERN_SUCCESS);
    puts("memory copy: snapshot, shared and private mappings, sizes, protections and errors verified");
    return 0;
}
