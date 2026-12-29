#import <Metal/Metal.h>
#include <mach/mach.h>
#include <stdio.h>

@protocol DeviceTopology
- (NSUInteger)gpuCoreCount;
@end

extern mach_port_t IOServiceGetMatchingService(mach_port_t, CFDictionaryRef CF_RELEASES_ARGUMENT);
extern CFMutableDictionaryRef IORegistryEntryIDMatching(uint64_t);
extern kern_return_t IORegistryEntryGetRegistryEntryID(mach_port_t, uint64_t *);
extern kern_return_t IORegistryEntryCreateCFProperties(mach_port_t, CFMutableDictionaryRef *, CFAllocatorRef, uint32_t);
extern kern_return_t IOObjectRelease(mach_port_t);

// registryID is the number of the GPU's IOKit service. Monitors look up its properties that way.
static int check_registry(uint64_t number) {
    const mach_port_t service = IOServiceGetMatchingService(0, IORegistryEntryIDMatching(number));
    uint64_t found = 0;
    CFMutableDictionaryRef properties = NULL;
    if (!service || IORegistryEntryGetRegistryEntryID(service, &found) || found != number) return 1;
    if (IORegistryEntryCreateCFProperties(service, &properties, NULL, 0) || !properties) return 2;
    if (![((__bridge NSDictionary *)properties)[@"MetalPluginClassName"] isKindOfClass:NSString.class]) return 3;
    CFRelease(properties);
    IOObjectRelease(service);
    return IOServiceGetMatchingService(0, IORegistryEntryIDMatching(number + 0x12345678)) ? 4 : 0;
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device || !device.registryID || device.registryID != MTLCreateSystemDefaultDevice().registryID) return 1;
        printf("Metal adapter registry ID %llu\n", (unsigned long long)device.registryID);
        if (check_registry(device.registryID)) return 16;
        if ([(id<DeviceTopology>)device gpuCoreCount] != 6) return 12;
        for (NSUInteger count = 0; count <= 16; ++count)
            if ([device supportsTextureSampleCount:count] != (count == 1 || count == 2 || count == 4))
                return 2;
        if ([device supportsTextureSampleCount:NSUIntegerMax]) return 3;
        if (![device supportsFamily:(MTLGPUFamily)1009] ||
            [device supportsFamily:(MTLGPUFamily)1010] || [device supportsFamily:MTLGPUFamilyMac2]) return 4;
        // Raster order groups are reported unsupported: the AIR translator
        // emits no rasterizer ordered views for [[raster_order_group]].
        if (!device.programmableSamplePositionsSupported || device.rasterOrderGroupsSupported ||
            device.argumentBuffersSupport != MTLArgumentBuffersTier2 ||
            !device.supportsShaderBarycentricCoordinates || !device.supportsQueryTextureLOD ||
            device.maxThreadgroupMemoryLength != 32 * 1024) return 5;
        // Build with the other iOS 14 deployment-target probes. On the 21D61
        // runtime this 16.4 getter must both exist and return YES.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunguarded-availability-new"
        if (![device respondsToSelector:@selector(supportsBCTextureCompression)] ||
            !device.supportsBCTextureCompression) return 6;
#pragma clang diagnostic pop
        // Ask the backing device to validate the largest resource layout
        // without reserving several GiB of VRAM on the test machine.
        NSUInteger limit = device.maxBufferLength;
        if (!limit || limit == NSUIntegerMax) return 7;
        MTLSizeAndAlign layout = [device heapBufferSizeAndAlignWithLength:limit options:MTLResourceStorageModePrivate];
        if (!layout.align || layout.size < limit ||
            [device newBufferWithLength:limit + 1 options:MTLResourceStorageModePrivate] ||
            [device newBufferWithLength:NSUIntegerMax options:MTLResourceStorageModeShared]) return 8;
        id<MTLBuffer> buffer = [device newBufferWithLength:65536 options:MTLResourceStorageModeShared];
        if (buffer.length != 65536 || !buffer.contents) return 9;
        volatile unsigned char *ends = buffer.contents;
        ends[0] = 0x35;
        ends[buffer.length - 1] = 0xa7;
        if (ends[0] != 0x35 || ends[buffer.length - 1] != 0xa7) return 10;
        // The driver hands out units of 256 bytes. QQ asks for 24 bytes and writes its colors past them.
        id<MTLBuffer> small[8];
        for (int i = 0; i < 8; ++i) {
            small[i] = [device newBufferWithLength:24 options:MTLResourceStorageModeShared];
            if (small[i].length != 24 || (uintptr_t)small[i].contents % 256) return 17;
            memset(small[i].contents, i + 1, 256);
        }
        for (int i = 0; i < 8; ++i)
            if (((unsigned char *)small[i].contents)[0] != i + 1 || ((unsigned char *)small[i].contents)[255] != i + 1) return 18;
        MTLRasterizationRateLayerDescriptor *layer =
            [[MTLRasterizationRateLayerDescriptor alloc] initWithSampleCount:MTLSizeMake(1, 1, 1)];
        layer.horizontalSampleStorage[0] = layer.verticalSampleStorage[0] = 1.0f;
        MTLRasterizationRateMapDescriptor *map = [MTLRasterizationRateMapDescriptor
            rasterizationRateMapDescriptorWithScreenSize:MTLSizeMake(16, 16, 1) layer:layer];
        if (map.layerCount != 1 || [device supportsRasterizationRateMapWithLayerCount:0] ||
            [device supportsRasterizationRateMapWithLayerCount:1] ||
            [device supportsRasterizationRateMapWithLayerCount:2] ||
            [device supportsRasterizationRateMapWithLayerCount:NSUIntegerMax] ||
            [device newRasterizationRateMapWithDescriptor:map]) return 11;
        puts("uniform rasterization; rate-map creation declined");
        if (device.counterSets.count) return 12;
        for (NSUInteger point = MTLCounterSamplingPointAtStageBoundary; point <= MTLCounterSamplingPointAtBlitBoundary; ++point)
            if ([device supportsCounterSampling:(MTLCounterSamplingPoint)point]) return 13;
        if ([device supportsCounterSampling:(MTLCounterSamplingPoint)NSUIntegerMax]) return 14;
        puts("no counter sets or encoder sampling points");
        if (device.readWriteTextureSupport != MTLReadWriteTextureTierNone) return 15;
        printf("maxBufferLength=%lu layout=%lu align=%lu; oversized allocations rejected\n",
               (unsigned long)limit, (unsigned long)layout.size, (unsigned long)layout.align);
        puts("Apple9 sample counts 1/2/4; programmable positions, no raster groups, tier2, barycentrics, LOD, BC; 32768 bytes");
        return 0;
    }
}
