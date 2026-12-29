// 21D61 HALS_IOA2UCDevice on the D84AP device tree. Link with IOKit and CoreFoundation.
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach.h>
#include <stdio.h>
#include <stdint.h>

extern CFMutableDictionaryRef IOServiceMatching(const char *);
extern kern_return_t IOServiceGetMatchingServices(mach_port_t, CFDictionaryRef, mach_port_t *);
extern mach_port_t IOIteratorNext(mach_port_t);
extern kern_return_t IOObjectRelease(mach_port_t);
extern CFTypeRef IORegistryEntryCreateCFProperty(mach_port_t, CFStringRef, CFAllocatorRef, uint32_t);
extern kern_return_t IOServiceOpen(mach_port_t, mach_port_t, uint32_t, mach_port_t *);
extern kern_return_t IOServiceClose(mach_port_t);
extern kern_return_t IOConnectMapMemory64(mach_port_t, uint32_t, mach_port_t, mach_vm_address_t *, mach_vm_size_t *, uint32_t);
extern kern_return_t IOConnectUnmapMemory64(mach_port_t, uint32_t, mach_port_t, mach_vm_address_t);
extern kern_return_t IOConnectCallMethod(mach_port_t, uint32_t, const uint64_t *, uint32_t,
                                         const void *, size_t, uint64_t *, uint32_t *, void *, size_t *);
extern kern_return_t IOConnectTrap6(mach_port_t, uint32_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);

#define CHECK(x) do { if (!(x)) { printf("audio offline line %d\n", __LINE__); return 1; } } while (0)
static kern_return_t call(mach_port_t client, uint32_t op) {
    return IOConnectCallMethod(client, op, NULL, 0, NULL, 0, NULL, NULL, NULL, NULL);
}

int main(void) {
    mach_port_t it;
    unsigned tested = 0;
    CHECK(!IOServiceGetMatchingServices(0, IOServiceMatching("IOAudio2Device"), &it));
    for (mach_port_t dev; (dev = IOIteratorNext(it)); ) {
        CFArrayRef streams = IORegistryEntryCreateCFProperty(dev, CFSTR("input streams"), NULL, 0);
        CHECK(streams && CFGetTypeID(streams) == CFArrayGetTypeID());
        if (CFArrayGetCount(streams)) {
            CFDictionaryRef stream = CFArrayGetValueAtIndex(streams, 0);
            int sid;
            CHECK(CFNumberGetValue(CFDictionaryGetValue(stream, CFSTR("stream ID")), kCFNumberIntType, &sid));
            mach_port_t client, task = mach_task_self();
            CHECK(!IOServiceOpen(dev, task, 0, &client));
            CHECK((uint32_t)call(client, 0) == 0xe00002d8u);
            mach_vm_address_t status = 0, ring = 0;
            mach_vm_size_t size = 0;
            CHECK(!IOConnectMapMemory64(client, 0, task, &status, &size, 1) && status && size >= 24);
            size = 0;
            CHECK(!IOConnectMapMemory64(client, 0x10000000 + sid, task, &ring, &size, 1) && ring);
            uint64_t seed = ((volatile uint64_t *)status)[2];
            CHECK((uint32_t)call(client, 0) == 0xe00002d7u);
            CHECK((uint32_t)IOConnectTrap6(client, 0, 1, 16, 0, 0, 0, 0) == 0xe00002d7u);
            CHECK((uint32_t)call(client, 0) == 0xe00002d7u && ((volatile uint64_t *)status)[2] == seed);
            CHECK(!call(client, 1));
            CHECK(!IOConnectUnmapMemory64(client, 0x10000000 + sid, task, ring));
            CHECK(!IOConnectUnmapMemory64(client, 0, task, status));
            CHECK(!IOServiceClose(client));
            ++tested;
        }
        CFRelease(streams);
        CHECK(!IOObjectRelease(dev));
    }
    CHECK(!IOObjectRelease(it) && tested);
    puts("offline audio input verified");
    return 0;
}
