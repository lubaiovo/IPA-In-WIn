// 21D61 IOKit, device.defs io_registry_entry_get_name_in_plane (2843).
#include <mach/mach.h>
#include <stdio.h>
#include <string.h>

extern mach_port_t IORegistryEntryFromPath(mach_port_t, const char *);
extern kern_return_t IORegistryEntryGetName(mach_port_t, char *);
extern kern_return_t IORegistryEntryGetNameInPlane(mach_port_t, const char *, char *);
extern kern_return_t IOObjectRelease(mach_port_t);

int main(void) {
    mach_port_t root = IORegistryEntryFromPath(0, "IOService:/");
    char name[128] = {0}, plane[128];
    if (!root || IORegistryEntryGetName(root, name) || !name[0]) return 1;
    const char *planes[] = {"", "IOService", "NoSuchRegistryPlane"};
    for (unsigned i = 0; i < 3; ++i) {
        memset(plane, 0xff, sizeof plane);
        if (IORegistryEntryGetNameInPlane(root, planes[i], plane) ||
            strncmp(name, plane, sizeof plane)) return 2;
    }
    if (IORegistryEntryGetNameInPlane(root, "IODeviceTree", plane) || !plane[0]) return 3;
    if (IOObjectRelease(root)) return 4;
    puts("registry plane names verified");
    return 0;
}
