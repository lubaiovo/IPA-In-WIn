// xnu-10002.81.5 IORegistryEntry::fromPath: "IOService:/" is the service
// plane's first child, gRootNub (IOPlatformExpertDevice); its getName() is
// the board. IOPlatformExpertDevice::generatePlatformUUID (arm) publishes
// IOPlatformUUID: SHA-1 name-based (version 5) UUID text in upper case. Two
// readers and the inband bytes call must agree. gethostuuid (syscall 142)
// is denied to the App sandbox before it copies anything. Prints the UUID.
#include <CoreFoundation/CoreFoundation.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef unsigned int io_object_t;
typedef unsigned int mach_port_t;
typedef char io_name_t[128];
extern const mach_port_t kIOMasterPortDefault;
extern io_object_t IORegistryEntryFromPath(mach_port_t, const char *);
extern int IORegistryEntryGetName(io_object_t, io_name_t);
extern CFTypeRef IORegistryEntryCreateCFProperty(io_object_t, CFStringRef, CFAllocatorRef, uint32_t);
extern int IORegistryEntryGetProperty(io_object_t, const char *, char *, uint32_t *);
extern int IOObjectRelease(io_object_t);
extern int IOObjectGetClass(io_object_t, io_name_t);
extern boolean_t IOObjectConformsTo(io_object_t, const char *);

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "line %d: %s\n", __LINE__, #c); return 1; } } while (0)

int main(int argc, char **argv) {
    const io_object_t root = IORegistryEntryFromPath(kIOMasterPortDefault, "IOService:/");
    CHECK(root);
    io_name_t name = {0};
    CHECK(IORegistryEntryGetName(root, name) == 0 && !strcmp(name, "D84AP"));
    io_name_t cls = {0};
    CHECK(!IORegistryEntryCreateCFProperty(root, CFSTR("IOClassNameOverride"), kCFAllocatorDefault, 0));
    CHECK(IOObjectGetClass(root, cls) == 0 && !strcmp(cls, "IOPlatformExpertDevice"));
    CHECK(IOObjectConformsTo(root, cls) && IOObjectConformsTo(root, "IOService") &&
          IOObjectConformsTo(root, "IORegistryEntry") && IOObjectConformsTo(root, "OSObject") &&
          !IOObjectConformsTo(root, "IOPlatformExpert") && !IOObjectConformsTo(root, "AppleCLCD2"));
    // IODeviceTreeSupport.cpp MakeReferenceTable allocates plain IOService
    // objects for imported nodes. The virtual root alone has the nub class.
    const io_object_t chosen = IORegistryEntryFromPath(kIOMasterPortDefault, "IODeviceTree:/chosen");
    if (argc == 1 || !strcmp(argv[1], "tree")) {
        // Without a tree there is /chosen too, for the chip and its ECID. An App may not read them (the sandbox).
        CHECK(chosen && chosen != root);
        CHECK(!IORegistryEntryCreateCFProperty(chosen, CFSTR("unique-chip-id"), kCFAllocatorDefault, 0) &&
              !IORegistryEntryCreateCFProperty(chosen, CFSTR("chip-id"), kCFAllocatorDefault, 0));
        CHECK(IOObjectGetClass(chosen, cls) == 0 && !strcmp(cls, "IOService"));
        CHECK(IOObjectConformsTo(chosen, cls) && IOObjectConformsTo(chosen, "IORegistryEntry") &&
              IOObjectConformsTo(chosen, "OSObject") && !IOObjectConformsTo(chosen, "IOPlatformExpertDevice") &&
              !IOObjectConformsTo(chosen, "AppleCLCD2"));
        CHECK(IOObjectRelease(chosen) == 0);
        puts("IODeviceTree:/chosen IOService class verified");
    } else {
        CHECK(!"known arguments");
    }
    CFTypeRef value = IORegistryEntryCreateCFProperty(root, CFSTR("IOPlatformUUID"), kCFAllocatorDefault, 0);
    CHECK(value && CFGetTypeID(value) == CFStringGetTypeID());
    char text[64] = {0};
    CHECK(CFStringGetCString(value, text, sizeof text, kCFStringEncodingASCII) && strlen(text) == 36);
    for (int i = 0; i < 36; ++i) {
        const char c = text[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) CHECK(c == '-');
        else CHECK((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F'));
    }
    CHECK(text[14] == '5' && strchr("89AB", text[19])); // version 5, RFC 4122 variant
    char bytes[64] = {0};
    uint32_t size = sizeof bytes;
    CHECK(IORegistryEntryGetProperty(root, "IOPlatformUUID", bytes, &size) == 0 && size == 37 && !strcmp(bytes, text));
    const io_object_t again = IORegistryEntryFromPath(kIOMasterPortDefault, "IOService:/");
    CFTypeRef second = IORegistryEntryCreateCFProperty(again, CFSTR("IOPlatformUUID"), kCFAllocatorDefault, 0);
    CHECK(second && CFEqual(value, second));
    CFRelease(second); CFRelease(value);
    IOObjectRelease(again); IOObjectRelease(root);
    unsigned char host[16];
    memset(host, 0xa5, sizeof host);
    const struct timespec wait = {1, 0};
    errno = 0;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    const int denied = syscall(142, host, &wait); // as apps reach it, through syscall(2)
#pragma clang diagnostic pop
    CHECK(denied == -1 && errno == EPERM);
    for (int i = 0; i < 16; ++i) CHECK(host[i] == 0xa5);
    printf("IOService:/ %s IOPlatformUUID %s\n", name, text);
    return 0;
}
