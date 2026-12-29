// xnu-10002.81.5 kern_memorystatus.c memorystatus_available_memory_internal,
// kern_memorystatus.h isApp and task.c TASK_VM_INFO_REV4_COUNT.
#include <IOSurface/IOSurfaceRef.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <os/proc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern kern_return_t IOSurfaceSetOwnership(IOSurfaceRef, mach_port_t, int, unsigned);

// kern.max_task_pmem of the iPhone16,2 device tree, or argv[2].
static uint64_t limit = 3376;

static int snapshot(int tracked, uint64_t *footprint) {
    task_vm_info_data_t info;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count) ||
        count < TASK_VM_INFO_REV4_COUNT) return 1;
    uint64_t actual = os_proc_available_memory();
    uint64_t expected = tracked ? 0 : (limit << 20) - info.phys_footprint;
    if (expected != actual || expected != info.limit_bytes_remaining) {
        fprintf(stderr, "tracked=%d footprint=%llu expected=%llu syscall=%llu task=%llu\n",
                tracked, info.phys_footprint, expected, actual, info.limit_bytes_remaining);
        return 2;
    }
    *footprint = info.phys_footprint;
    return 0;
}

int main(int argc, char **argv) {
    uint64_t before, after;
    if (argc < 2) return 1;
    if (argc > 2) limit = strtoull(argv[2], NULL, 10);
    if (!strcmp(argv[1], "track")) {
        int (*track)(pid_t, uint32_t) = dlsym(RTLD_DEFAULT, "proc_track_dirty");
        int (*set)(pid_t, bool) = dlsym(RTLD_DEFAULT, "proc_set_dirty");
        if (!track || !set || snapshot(0, &before)) return 3;
        if (track(getpid(), 1) || snapshot(1, &after)) return 4;
        if (set(getpid(), true) || snapshot(1, &after)) return 5;
        if (set(getpid(), false) || snapshot(1, &after)) return 6;
        puts("unmanaged tracked task remaining=0 clean dirty clean");
        return 0;
    }
    if (strcmp(argv[1], "surface")) return 7;
    int size = 1024 * 1024;
    CFNumberRef bytes = CFNumberCreate(NULL, kCFNumberIntType, &size);
    const void *key = kIOSurfaceAllocSize;
    CFDictionaryRef props = CFDictionaryCreate(NULL, &key, (const void **)&bytes, 1,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    IOSurfaceRef surface = IOSurfaceCreate(props);
    CFRelease(props);
    CFRelease(bytes);
    if (!surface || IOSurfaceLock(surface, 0, NULL)) return 8;
    memset(IOSurfaceGetBaseAddress(surface), 0x8f, size);
    if (IOSurfaceUnlock(surface, 0, NULL) ||
        IOSurfaceSetOwnership(surface, mach_task_self(), 4, 0)) return 9;
    // Resolve both entry points before measuring the two ledger states.
    if (IOSurfaceSetPurgeable(surface, kIOSurfacePurgeableNonVolatile, NULL) ||
        snapshot(0, &before)) return 10;
    if (IOSurfaceSetPurgeable(surface, kIOSurfacePurgeableVolatile, NULL) ||
        snapshot(0, &after) || before != after + size) return 11;
    if (IOSurfaceSetPurgeable(surface, kIOSurfacePurgeableNonVolatile, NULL) ||
        snapshot(0, &after) || before != after) return 12;
    CFRelease(surface);
    puts("IOSurface footprint remaining +1048576 then restored");
    return 0;
}
