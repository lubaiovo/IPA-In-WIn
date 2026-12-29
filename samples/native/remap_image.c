// xnu-10002.81.5 mach_vm.defs, vm_map.c vm_map_remap_extract and
// vm_map_remap_range_allocate. Use only dedicated pages of this test image.
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

extern kern_return_t mach_vm_remap(mach_port_name_t, mach_vm_address_t *, mach_vm_size_t, mach_vm_offset_t,
                                   int, mach_port_name_t, mach_vm_address_t, boolean_t, vm_prot_t *,
                                   vm_prot_t *, vm_inherit_t);
extern kern_return_t mach_vm_protect(mach_port_name_t, mach_vm_address_t, mach_vm_size_t, boolean_t, vm_prot_t);

enum { page = 16384 };
static const unsigned char pattern[page] __attribute__((aligned(page),used,section("__TEXT,__const"))) =
    {[0]=0xa7,[258]=0x5b,[page-1]=0xc9};
// Exceed the deferred-file threshold. The middle page can be untouched,
// already faulted in, or replaced together with an adjacent private page.
static volatile unsigned char storage[80 * page] __attribute__((aligned(page),used,section("__DATA,__testdata"))) =
    {[page-1]=0x33,[page]=0x47,[2*page]=0xb2,[3*page]=0x55,[80*page-1]=0x65};

int main(int argc, char **argv) {
    if (argc != 2 || vm_page_size != page) return 1;
    const mach_port_t task = mach_task_self();
    const mach_vm_address_t target = (uintptr_t)&storage[page], source = (uintptr_t)pattern;
    if ((target | source) & (page - 1)) return 2;
    int loaded = !strcmp(argv[1], "touched");
    if (loaded) {
        if (storage[page] != 0x47) return 3;
        storage[page] = 0x91;
    }
    if (storage[page-1] != 0x33 || storage[2*page] != 0xb2) return 4;
    vm_prot_t current = 0, maximum = 0;
    mach_vm_address_t address = target;
    if (mach_vm_remap(task, &address, page, 0, VM_FLAGS_FIXED, task, source, TRUE,
                      &current, &maximum, VM_INHERIT_COPY) != KERN_NO_SPACE) return 5;
    if (loaded && storage[page] != 0x91) return 6;
    address = target;
    if (mach_vm_remap(task, &address, page, 0, VM_FLAGS_OVERWRITE, task, source, TRUE,
                      &current, &maximum, VM_INHERIT_COPY)) return 7;
    if (address != target || current != (VM_PROT_READ | VM_PROT_EXECUTE) || maximum != current) return 8;
    for (int i = 0; i < page; ++i)
        if (storage[page+i] != pattern[i]) return 9;
    if (mach_vm_protect(task, target, page, FALSE, VM_PROT_READ | VM_PROT_WRITE) != KERN_PROTECTION_FAILURE)
        return 10;
    if (storage[page-1] != 0x33 || storage[2*page] != 0xb2 || storage[3*page] != 0x55 ||
        storage[80*page-1] != 0x65) return 11;
    storage[page-1] = 0x81;
    storage[2*page] = 0x82;
    if (storage[page-1] != 0x81 || storage[2*page] != 0x82 || pattern[0] != 0xa7) return 12;
    printf("remap image %s 16384 bytes protected 5/5, neighbors writable\n", argv[1]);
    return 0;
}
