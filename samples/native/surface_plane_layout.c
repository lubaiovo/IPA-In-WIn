// Plane bases and component descriptions of IOSurfaceCreate, as the 21D61
// IOSurface driver checks them:
//   0xfffffff029cf0be0..0df8  IOSurfacePlaneBase: an OSNumber kept beside the
//     plane offset, the offset when absent. Every earlier plane must end
//     (base + size) at or before it, and the offset may not precede it.
//   0xfffffff029cf5f44  the five IOSurfacePlaneComponent* arrays: at most four
//     numbers of at most 255 each, all arrays of one length, none empty; a
//     value that is not an array is ignored.
//   0xfffffff029cef89c  a surface without IOSurfacePlaneInfo takes the arrays
//     from the creation dictionary itself.
#include <IOSurface/IOSurfaceRef.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "surface plane layout line %d: %s\n", __LINE__, #x); return 1; \
} } while (0)

enum { AllocBytes = 8192, NoBase = -1 };

static void set_number(CFMutableDictionaryRef dictionary, CFStringRef key, int64_t value) {
    CFNumberRef number = CFNumberCreate(NULL, kCFNumberSInt64Type, &value);
    CFDictionarySetValue(dictionary, key, number);
    CFRelease(number);
}

static void set_numbers(CFMutableDictionaryRef dictionary, CFStringRef key, const int64_t *values, int count) {
    CFMutableArrayRef array = CFArrayCreateMutable(NULL, count, &kCFTypeArrayCallBacks);
    for (int i = 0; i < count; ++i) {
        CFNumberRef number = CFNumberCreate(NULL, kCFNumberSInt64Type, &values[i]);
        CFArrayAppendValue(array, number);
        CFRelease(number);
    }
    CFDictionarySetValue(dictionary, key, array);
    CFRelease(array);
}

static CFMutableDictionaryRef dictionary(void) {
    return CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
}

struct plane {
    int64_t width, height, bytes_per_element, bytes_per_row, offset, size, base;
    int components;
    int64_t depths[4], offsets[4], names[4], types[4], ranges[4];
};

static IOSurfaceRef create_planar(const struct plane *planes, int count) {
    CFMutableDictionaryRef properties = dictionary();
    set_number(properties, kIOSurfaceWidth, 64);
    set_number(properties, kIOSurfaceHeight, 32);
    set_number(properties, kIOSurfacePixelFormat, 0x34323076); // '420v'
    set_number(properties, kIOSurfaceAllocSize, AllocBytes);
    CFMutableArrayRef list = CFArrayCreateMutable(NULL, count, &kCFTypeArrayCallBacks);
    for (int i = 0; i < count; ++i) {
        const struct plane *p = &planes[i];
        CFMutableDictionaryRef plane = dictionary();
        set_number(plane, kIOSurfacePlaneWidth, p->width);
        set_number(plane, kIOSurfacePlaneHeight, p->height);
        set_number(plane, kIOSurfacePlaneBytesPerElement, p->bytes_per_element);
        set_number(plane, kIOSurfacePlaneBytesPerRow, p->bytes_per_row);
        set_number(plane, kIOSurfacePlaneOffset, p->offset);
        set_number(plane, kIOSurfacePlaneSize, p->size);
        // The kernel keeps the low byte of an OSNumber and ignores other types.
        if (i == 0) set_number(plane, CFSTR("IOSurfaceAddressFormat"), 0x101);
        else CFDictionarySetValue(plane, CFSTR("IOSurfaceAddressFormat"), CFSTR("2"));
        if (p->base != NoBase) set_number(plane, kIOSurfacePlaneBase, p->base);
        if (p->components) {
            set_numbers(plane, kIOSurfacePlaneComponentBitDepths, p->depths, p->components);
            set_numbers(plane, kIOSurfacePlaneComponentBitOffsets, p->offsets, p->components);
            set_numbers(plane, kIOSurfacePlaneComponentNames, p->names, p->components);
            set_numbers(plane, kIOSurfacePlaneComponentTypes, p->types, p->components);
            set_numbers(plane, kIOSurfacePlaneComponentRanges, p->ranges, p->components);
        }
        CFArrayAppendValue(list, plane);
        CFRelease(plane);
    }
    CFDictionarySetValue(properties, kIOSurfacePlaneInfo, list);
    CFRelease(list);
    IOSurfaceRef surface = IOSurfaceCreate(properties);
    CFRelease(properties);
    return surface;
}

static const struct plane luma = {64, 32, 1, 64, 64, 4096, 0, 1, {8}, {0}, {5}, {1}, {2}};
static const struct plane chroma = {32, 16, 2, 64, 4128, 2048, 4096, 2, {8, 8}, {0, 8}, {7, 6}, {1, 1}, {2, 2}};

static int check_planar(void) {
    const struct plane planes[] = {luma, chroma};
    IOSurfaceRef surface = create_planar(planes, 2);
    CHECK(surface != NULL);
    CHECK(IOSurfaceGetPlaneCount(surface) == 2);
    uint32_t (*address_format)(IOSurfaceRef, size_t) = dlsym(RTLD_DEFAULT, "IOSurfaceGetAddressFormatOfPlane");
    CHECK(address_format && address_format(surface, 0) == 1 && address_format(surface, 1) == 0);
    CHECK(IOSurfaceLock(surface, 0, NULL) == KERN_SUCCESS);
    uint8_t *base = IOSurfaceGetBaseAddress(surface);
    CHECK(base != NULL);
    // The plane address comes from the offset, not from the base.
    CHECK(IOSurfaceGetBaseAddressOfPlane(surface, 0) == base + 64);
    CHECK(IOSurfaceGetBaseAddressOfPlane(surface, 1) == base + 4128);
    memset(IOSurfaceGetBaseAddressOfPlane(surface, 0), 0x11, 64 * 32);
    memset(IOSurfaceGetBaseAddressOfPlane(surface, 1), 0x22, 64 * 16);
    CHECK(base[64] == 0x11 && base[64 + 64 * 32 - 1] == 0x11 && base[4128] == 0x22 && base[4128 + 64 * 16 - 1] == 0x22);
    CHECK(IOSurfaceUnlock(surface, 0, NULL) == KERN_SUCCESS);
    for (int i = 0; i < 2; ++i) {
        const struct plane *p = &planes[i];
        CHECK(IOSurfaceGetWidthOfPlane(surface, i) == (size_t)p->width);
        CHECK(IOSurfaceGetHeightOfPlane(surface, i) == (size_t)p->height);
        CHECK(IOSurfaceGetBytesPerElementOfPlane(surface, i) == (size_t)p->bytes_per_element);
        CHECK(IOSurfaceGetBytesPerRowOfPlane(surface, i) == (size_t)p->bytes_per_row);
        CHECK(IOSurfaceGetNumberOfComponentsOfPlane(surface, i) == (size_t)p->components);
        for (int c = 0; c < p->components; ++c) {
            CHECK(IOSurfaceGetBitDepthOfComponentOfPlane(surface, i, c) == (size_t)p->depths[c]);
            CHECK(IOSurfaceGetBitOffsetOfComponentOfPlane(surface, i, c) == (size_t)p->offsets[c]);
            CHECK((int64_t)IOSurfaceGetNameOfComponentOfPlane(surface, i, c) == p->names[c]);
            CHECK((int64_t)IOSurfaceGetTypeOfComponentOfPlane(surface, i, c) == p->types[c]);
            CHECK((int64_t)IOSurfaceGetRangeOfComponentOfPlane(surface, i, c) == p->ranges[c]);
        }
    }
    CFRelease(surface);

    // Without a base the base is the offset: the same layout, packed.
    struct plane packed[] = {luma, chroma};
    packed[0].base = packed[1].base = NoBase;
    packed[0].offset = 0; packed[0].size = 4096;
    packed[1].offset = 4096;
    surface = create_planar(packed, 2);
    CHECK(surface != NULL);
    CHECK(IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) == KERN_SUCCESS);
    base = IOSurfaceGetBaseAddress(surface);
    CHECK(IOSurfaceGetBaseAddressOfPlane(surface, 0) == base && IOSurfaceGetBaseAddressOfPlane(surface, 1) == base + 4096);
    CHECK(IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL) == KERN_SUCCESS);
    CFRelease(surface);

    // The second plane's base lies inside the first plane.
    struct plane overlapping[] = {luma, chroma};
    overlapping[1].base = 4000;
    CHECK(create_planar(overlapping, 2) == NULL);
    // Without a base, the offset stands in for it and overlaps just the same.
    overlapping[1].base = NoBase;
    overlapping[1].offset = 4000;
    CHECK(create_planar(overlapping, 2) == NULL);
    // An offset before the plane's own base.
    struct plane before[] = {luma, chroma};
    before[1].base = 4200;
    CHECK(create_planar(before, 2) == NULL);
    // A base that does not fit 32 bits.
    struct plane wide[] = {luma, chroma};
    wide[1].base = 0x100000000ll;
    CHECK(create_planar(wide, 2) == NULL);
    puts("surface plane layout: plane bases, offsets and per-plane components verified");
    return 0;
}

enum { Depths = 1, Offsets = 2, Names = 4, Types = 8, Ranges = 16 };

static IOSurfaceRef create_packed(int lists, int depth_count, int other_count, int64_t first_depth, int scalar_names) {
    static const int64_t offsets[] = {0, 8, 16, 24, 32}, names[] = {4, 3, 2, 1, 0}, ones[] = {1, 1, 1, 1, 1};
    int64_t depths[] = {first_depth, 8, 8, 8, 8};
    CFMutableDictionaryRef properties = dictionary();
    set_number(properties, kIOSurfaceWidth, 16);
    set_number(properties, kIOSurfaceHeight, 16);
    set_number(properties, kIOSurfaceBytesPerElement, 4);
    set_number(properties, kIOSurfaceBytesPerRow, 64);
    set_number(properties, kIOSurfaceAllocSize, 4096);
    set_number(properties, kIOSurfacePixelFormat, 0x42475241); // 'BGRA'
    if (lists & Depths) set_numbers(properties, kIOSurfacePlaneComponentBitDepths, depths, depth_count);
    if (lists & Offsets) set_numbers(properties, kIOSurfacePlaneComponentBitOffsets, offsets, other_count);
    if (scalar_names) set_number(properties, kIOSurfacePlaneComponentNames, 4);
    else if (lists & Names) set_numbers(properties, kIOSurfacePlaneComponentNames, names, other_count);
    if (lists & Types) set_numbers(properties, kIOSurfacePlaneComponentTypes, ones, other_count);
    if (lists & Ranges) set_numbers(properties, kIOSurfacePlaneComponentRanges, ones, other_count);
    IOSurfaceRef surface = IOSurfaceCreate(properties);
    CFRelease(properties);
    return surface;
}

static int check_packed(void) {
    const int all = Depths | Offsets | Names | Types | Ranges;
    IOSurfaceRef surface = create_packed(all, 4, 4, 8, 0);
    CHECK(surface != NULL);
    CHECK(IOSurfaceGetPlaneCount(surface) == 0);
    CHECK(IOSurfaceGetWidth(surface) == 16 && IOSurfaceGetBytesPerRow(surface) == 64);
    CFRelease(surface);
    // A value that is not an array is ignored.
    surface = create_packed(all, 4, 4, 8, 1);
    CHECK(surface != NULL);
    CFRelease(surface);
    // One array alone is enough.
    surface = create_packed(Depths, 3, 0, 5, 0);
    CHECK(surface != NULL);
    CFRelease(surface);
    CHECK(create_packed(Depths, 0, 0, 8, 0) == NULL);           // empty
    CHECK(create_packed(Depths, 5, 0, 8, 0) == NULL);           // more than four
    CHECK(create_packed(Depths | Offsets, 4, 3, 8, 0) == NULL); // lengths differ
    CHECK(create_packed(Depths, 4, 0, 256, 0) == NULL);         // does not fit a byte
    puts("surface plane layout: component arrays of a surface without plane info verified");
    return 0;
}

int main(void) {
    CHECK(check_planar() == 0);
    CHECK(check_packed() == 0);
    puts("surface plane layout: verified");
    return 0;
}
