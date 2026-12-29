// D84AP device tree: memory has reg, chosen has neither reg nor unit-string.
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

extern mach_port_t IORegistryEntryFromPath(mach_port_t, const char *);
extern kern_return_t IORegistryEntryGetLocationInPlane(mach_port_t, const char *, char *);
extern kern_return_t IOObjectRelease(mach_port_t);

int main(void) {
    mach_port_t memory = IORegistryEntryFromPath(0, "IODeviceTree:/memory");
    mach_port_t chosen = IORegistryEntryFromPath(0, "IODeviceTree:/chosen");
    char location[128] = {0};
    if (!memory || !chosen) return 1;
    if (IORegistryEntryGetLocationInPlane(memory, "IODeviceTree", location) || strcmp(location, "0")) return 2;
    location[0] = 0;
    if (IORegistryEntryGetLocationInPlane(memory, "NoSuchPlane", location) || strcmp(location, "0")) return 3;
    if ((uint32_t)IORegistryEntryGetLocationInPlane(chosen, "", location) != 0xe00002f0u) return 4;
    if (IOObjectRelease(memory) || IOObjectRelease(chosen)) return 5;
    puts("registry locations verified");
    return 0;
}
