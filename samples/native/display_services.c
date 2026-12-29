// The display pipes' services, as IOMobileFramebuffer.framework looks for them
// (21D61 ___iomfb_populate_all_display_infos_block_invoke): the services
// matching "IOMobileFramebuffer", one for each display node of the device
// tree. Usage: display_services COUNT, the number of services expected (0
// when the runner was given no device tree).
// From the 21D61 kernel cache: the driver is AppleCLCD2, whose class chain is
// UnifiedPipeline2, IOMobileFramebufferAP, IOMobileFramebufferService,
// IOMobileFramebuffer, IOService (not IOMobileFramebufferLegacy); it sets
// "external" when its provider's node has the property; its provider is the
// node itself; and IOMobileFramebufferAP::newUserClient gives a user client
// for any type. From a 21D61 iPhone16,2's registry: the first service is the
// internal panel, GainMapVersion 0 there and absent on the external one, and
// IOMFBDisplayRefresh gives 120 Hz down to 10 Hz inside and 60 Hz down to
// 24 Hz outside (32.32 fixed-point seconds, and the same in 24 MHz ticks).
// Link with CoreFoundation and IOKit.
#include <CoreFoundation/CoreFoundation.h>
#include <mach/mach.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern CFMutableDictionaryRef IOServiceMatching(const char *);
extern kern_return_t IOServiceGetMatchingServices(mach_port_t, CFDictionaryRef, mach_port_t *);
extern mach_port_t IOIteratorNext(mach_port_t);
extern boolean_t IOObjectConformsTo(mach_port_t, const char *);
extern kern_return_t IOObjectRelease(mach_port_t);
extern CFTypeRef IORegistryEntryCreateCFProperty(mach_port_t, CFStringRef, CFAllocatorRef, uint32_t);
extern kern_return_t IORegistryEntryGetParentEntry(mach_port_t, const char *, mach_port_t *);
extern kern_return_t IOServiceOpen(mach_port_t, mach_port_t, uint32_t, mach_port_t *);
extern kern_return_t IOServiceClose(mach_port_t);

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "display services line %d: %s\n", __LINE__, #x); return 1; } } while (0)

static int number_is(CFTypeRef value, long long expected) {
    long long number = 0;
    return value && CFGetTypeID(value) == CFNumberGetTypeID() &&
           CFNumberGetValue(value, kCFNumberLongLongType, &number) && number == expected;
}

static int data_is(CFTypeRef value, const char *text) {
    if (!value || CFGetTypeID(value) != CFDataGetTypeID()) return 0;
    const size_t length = strlen(text) + 1;
    return (size_t)CFDataGetLength(value) == length && !memcmp(CFDataGetBytePtr(value), text, length);
}

int main(int argc, char **argv) {
    CHECK(argc == 2);
    const int expected = atoi(argv[1]);
    mach_port_t iterator = MACH_PORT_NULL;
    CHECK(IOServiceGetMatchingServices(MACH_PORT_NULL, IOServiceMatching("IOMobileFramebuffer"), &iterator) ==
          KERN_SUCCESS);
    int count = 0, external_count = 0;
    for (mach_port_t service; (service = IOIteratorNext(iterator)) != MACH_PORT_NULL; ++count) {
        for (const char **name = (const char *[]){"AppleCLCD2", "UnifiedPipeline2", "IOMobileFramebufferAP",
                                                  "IOMobileFramebufferService", "IOMobileFramebuffer", "IOService",
                                                  "IORegistryEntry", "OSObject", NULL};
             *name; ++name)
            CHECK(IOObjectConformsTo(service, *name));
        CHECK(!IOObjectConformsTo(service, "IOMobileFramebufferLegacy"));
        CHECK(!IOObjectConformsTo(service, "IOAudio2Device"));

        CFTypeRef external = IORegistryEntryCreateCFProperty(service, CFSTR("external"), kCFAllocatorDefault, 0);
        CHECK(!external || external == kCFBooleanTrue);
        CHECK(!external == !count); // the internal panel comes first
        external_count += external != NULL;
        CHECK(!IORegistryEntryCreateCFProperty(service, CFSTR("dfr"), kCFAllocatorDefault, 0));
        CHECK(!IORegistryEntryCreateCFProperty(service, CFSTR("AppleTV"), kCFAllocatorDefault, 0));
        CFTypeRef gain = IORegistryEntryCreateCFProperty(service, CFSTR("GainMapVersion"), kCFAllocatorDefault, 0);
        CHECK(external ? !gain : number_is(gain, 0));
        if (gain) CFRelease(gain);
        CFTypeRef refresh = IORegistryEntryCreateCFProperty(service, CFSTR("IOMFBDisplayRefresh"), kCFAllocatorDefault, 0);
        CHECK(refresh && CFGetTypeID(refresh) == CFDictionaryGetTypeID());
        CHECK(CFDictionaryGetCount(refresh) == (external ? 6 : 12));
        CHECK(number_is(CFDictionaryGetValue(refresh, CFSTR("displayMinRefreshInterval")), external ? 71582788 : 35794257));
        CHECK(number_is(CFDictionaryGetValue(refresh, CFSTR("displayMinRefreshIntervalMachTime")), external ? 399984 : 200044));
        CHECK(number_is(CFDictionaryGetValue(refresh, CFSTR("displayMaxRefreshIntervalMachTime")), external ? 999984 : 2400528));
        CFRelease(refresh);
        CFTypeRef alignment = IORegistryEntryCreateCFProperty(service, CFSTR("DisplayPipePlaneBaseAlignment"), NULL, 0);
        CHECK(alignment && CFGetTypeID(alignment) == CFDictionaryGetTypeID() && CFDictionaryGetCount(alignment) == 4);
        CHECK(number_is(CFDictionaryGetValue(alignment, CFSTR("DefaultStride")), 0));
        CHECK(number_is(CFDictionaryGetValue(alignment, CFSTR("LinearX_Alignment")), 64));
        CHECK(number_is(CFDictionaryGetValue(alignment, CFSTR("LinearY_Alignment")), 1));
        CHECK(number_is(CFDictionaryGetValue(alignment, CFSTR("PlaneBaseAlignmentLinear")), 64));
        CFRelease(alignment);
        CFTypeRef pitch = IORegistryEntryCreateCFProperty(service, CFSTR("DisplayPipeStrideRequirements"), NULL, 0);
        CHECK(pitch && CFGetTypeID(pitch) == CFDictionaryGetTypeID() && CFDictionaryGetCount(pitch) == 2);
        CHECK(number_is(CFDictionaryGetValue(pitch, CFSTR("StrideLinearHorizontal")), 64));
        CHECK(number_is(CFDictionaryGetValue(pitch, CFSTR("StrideLinearVertical")), 1));
        CFRelease(pitch);

        // The provider is the tree's node: its device_type says which pipe
        // this is, and its own "external" is what the driver went by.
        mach_port_t parent = MACH_PORT_NULL;
        CHECK(IORegistryEntryGetParentEntry(service, "IOService", &parent) == KERN_SUCCESS && parent != MACH_PORT_NULL);
        CFTypeRef type = IORegistryEntryCreateCFProperty(parent, CFSTR("device_type"), kCFAllocatorDefault, 0);
        CHECK(data_is(type, external ? "ext-display-subsystem" : "display-subsystem"));
        CFRelease(type);
        CFTypeRef node_external = IORegistryEntryCreateCFProperty(parent, CFSTR("external"), kCFAllocatorDefault, 0);
        CHECK(!node_external == !external);
        if (node_external) CFRelease(node_external);
        CHECK(IOObjectRelease(parent) == KERN_SUCCESS);

        // A user client for any type, each its own connection.
        mach_port_t first = MACH_PORT_NULL, second = MACH_PORT_NULL;
        CHECK(IOServiceOpen(service, mach_task_self(), 0, &first) == KERN_SUCCESS && first != MACH_PORT_NULL);
        CHECK(IOServiceOpen(service, mach_task_self(), 7, &second) == KERN_SUCCESS && second != first);
        CHECK(IOServiceClose(first) == KERN_SUCCESS);
        CHECK(IOServiceClose(second) == KERN_SUCCESS);
        CHECK(IOObjectRelease(service) == KERN_SUCCESS);
    }
    CHECK(IOObjectRelease(iterator) == KERN_SUCCESS);
    CHECK(count == expected);
    CHECK(external_count == (expected ? 1 : 0));
    printf("display services: %d verified\n", count);
    return 0;
}
