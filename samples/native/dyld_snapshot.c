// What crash and hang reporters read of their own process: dyld's snapshot of the loaded images (dyld_process_info.h
// and the newer dyld_introspection.h), which maps dyld's own records with mach_vm_remap_new, and that call by itself.
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach/mach.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <uuid/uuid.h>

extern kern_return_t mach_vm_remap_new(mach_port_t, mach_vm_address_t *, mach_vm_size_t, mach_vm_offset_t, int, mach_port_t,
                                       mach_vm_address_t, boolean_t, vm_prot_t *, vm_prot_t *, vm_inherit_t);
extern kern_return_t mach_vm_region(mach_port_t, mach_vm_address_t *, mach_vm_size_t *, vm_region_flavor_t, vm_region_info_t,
                                    mach_msg_type_number_t *, mach_port_t *);
extern kern_return_t mach_vm_deallocate(mach_port_t, mach_vm_address_t, mach_vm_size_t);

static int protections(mach_vm_address_t at) {
    mach_vm_size_t size = 0;
    vm_region_basic_info_data_64_t info;
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object = 0;
    mach_vm_address_t start = at;
    if (mach_vm_region(mach_task_self(), &start, &size, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &count, &object) || start > at) return -1;
    return info.protection << 4 | info.max_protection;
}

int main(void) {
    const mach_port_t task = mach_task_self();
    static char text[3 * 16384] __attribute__((aligned(16384)));
    strcpy(text + 100, "records of dyld");
    mach_vm_address_t at = 0;
    vm_prot_t current = VM_PROT_READ, maximum = VM_PROT_READ;
    kern_return_t kr = mach_vm_remap_new(task, &at, 200, 0, VM_FLAGS_ANYWHERE | 0x20 | 0x40, task, (uintptr_t)text + 100, TRUE,
                                         &current, &maximum, VM_INHERIT_NONE);
    if (kr || (at & 16383) != 100 || strcmp((char *)at, "records of dyld") || current != 1 || maximum != 1 || protections(at) != 0x11) {
        printf("copy: %d at %#llx, %d/%d %#x\n", kr, at, current, maximum, protections(at));
        return 1;
    }
    strcpy(text + 100, "changed");
    if (strcmp((char *)at, "records of dyld") || mach_vm_deallocate(task, at & ~16383ull, 16384)) return 2;
    at = 0;
    current = VM_PROT_READ;
    maximum = VM_PROT_READ | VM_PROT_WRITE;
    kr = mach_vm_remap_new(task, &at, 200, 0, VM_FLAGS_ANYWHERE, task, (uintptr_t)text + 100, FALSE, &current, &maximum, VM_INHERIT_NONE);
    if (kr || protections(at) != 0x13) { printf("shared: %d %#x\n", kr, protections(at)); return 3; }
    strcpy(text + 100, "seen by both");
    if (strcmp((char *)at, "seen by both")) return 4;
    maximum = VM_PROT_WRITE | VM_PROT_EXECUTE;
    current = 0;
    if (mach_vm_remap_new(task, &at, 200, 0, VM_FLAGS_ANYWHERE, task, (uintptr_t)text, TRUE, &current, &maximum, 0) != KERN_PROTECTION_FAILURE) return 5;
    current = VM_PROT_WRITE;
    maximum = VM_PROT_READ;
    if (mach_vm_remap_new(task, &at, 200, 0, VM_FLAGS_ANYWHERE, task, (uintptr_t)text, TRUE, &current, &maximum, 0) != KERN_INVALID_ARGUMENT) return 6;
    current = VM_PROT_READ;
    maximum = VM_PROT_READ | VM_PROT_WRITE; // more than the text of this program allows
    kr = mach_vm_remap_new(task, &at, 200, 0, VM_FLAGS_ANYWHERE, task, (uintptr_t)&main, FALSE, &current, &maximum, 0);
    if (kr != KERN_PROTECTION_FAILURE) { printf("text: %d\n", kr); return 7; }

    typedef const void *Snapshot;
    void *(*process_current)(void) = dlsym(RTLD_DEFAULT, "dyld_process_create_for_current_task");
    Snapshot (*snapshot)(void *, kern_return_t *) = dlsym(RTLD_DEFAULT, "dyld_process_snapshot_create_for_process");
    void (*each)(Snapshot, void (^)(const void *)) = dlsym(RTLD_DEFAULT, "dyld_process_snapshot_for_each_image");
    const char *(*path)(const void *) = dlsym(RTLD_DEFAULT, "dyld_image_get_installname");
    if (!process_current || !snapshot || !each || !path) { puts("no dyld introspection"); return 8; }
    void *process = process_current();
    Snapshot taken = snapshot(process, &kr);
    if (!taken) { printf("snapshot: %d\n", kr); return 9; }
    __block unsigned images = 0, named = 0;
    each(taken, ^(const void *image) {
        const char *name = path(image);
        ++images;
        if (name && !strcmp(name, "/usr/lib/libSystem.B.dylib")) ++named;
    });
    if (images < _dyld_image_count() || named != 1) { printf("%u images of %u, %u libSystem\n", images, _dyld_image_count(), named); return 10; }
    // The older interface, which CoreSymbolication uses.
    const void *(*info_create)(task_t, uint64_t, kern_return_t *) = dlsym(RTLD_DEFAULT, "_dyld_process_info_create");
    void (*info_each)(const void *, void (^)(uint64_t, const uuid_t, const char *)) = dlsym(RTLD_DEFAULT, "_dyld_process_info_for_each_image");
    const void *info = info_create ? info_create(task, 0, &kr) : NULL;
    if (!info || !info_each) { printf("process info: %d\n", kr); return 11; }
    images = named = 0;
    info_each(info, ^(uint64_t header, const uuid_t uuid, const char *name) {
        ++images;
        if (header == (uintptr_t)_dyld_get_image_header(0) && name && strstr(name, _dyld_get_image_name(0))) ++named;
    });
    if (images < _dyld_image_count() || named != 1) { printf("info: %u images, %u main\n", images, named); return 12; }
    puts("dyld snapshot of this process and mach_vm_remap_new verified");
    return 0;
}
