// MTLDevice, MTLResource and MTLCommandBuffer queries that apps' monitoring,
// map and rendering libraries make, and an argument encoder made from a list
// of MTLArgumentDescriptor. Every expected value is Metal's own (MTLDevice.h,
// or 21D61 Metal and AGXMetalG16P_B0; see native/guest/shim/Metal.m).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>

// Not declared for the deployment target, or for iOS at all, but there.
@protocol Queries
- (id)architecture;
- (NSString *)name;
- (uint64_t)recommendedMaxWorkingSetSize;
- (NSInteger)compressionType;
- (void)insertDebugCaptureBoundary;
@end

static int failures;
static void check(BOOL ok, const char *what) {
    printf("%s %s\n", ok ? "ok" : "FAIL", what);
    failures += !ok;
}

static NSString *const source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct Arguments {\n"
     "    device uint *out [[id(0)]];\n"
     "    texture2d<float> picture [[id(1)]];\n"
     "    sampler filter [[id(2)]];\n"
     "    float scale [[id(3)]];\n"
     "    array<device uint *, 2> more [[id(4)]];\n"
     "    float3 color [[id(6)]];\n"
     "};\n"
     "kernel void fill(constant Arguments &a [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
     "    a.out[i] = uint(a.picture.sample(a.filter, float2(0.5), level(0)).x * a.scale) + i;\n"
     "    a.more[0][i] = i * 3;\n"
     "    a.more[1][i] = uint(dot(a.color, float3(1)));\n"
     "}\n";

static MTLArgumentDescriptor *member(NSUInteger index, MTLDataType type, NSUInteger count) {
    MTLArgumentDescriptor *d = [MTLArgumentDescriptor argumentDescriptor];
    d.index = index;
    d.dataType = type;
    d.arrayLength = count;
    d.access = type == MTLDataTypePointer ? MTLArgumentAccessReadWrite : MTLArgumentAccessReadOnly;
    if (type == MTLDataTypeTexture) d.textureType = MTLTextureType2D;
    return d;
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        NSError *error = nil;

        NSString *architecture = [(id<Queries>)[(id<Queries>)device architecture] name];
        printf("architecture %s\n", architecture.UTF8String);
        check([architecture isEqual:@"applegpu_g16p"], "architecture of the A17 Pro");
        const uint64_t working = [(id<Queries>)device recommendedMaxWorkingSetSize];
        check(working && working <= NSProcessInfo.processInfo.physicalMemory, "recommendedMaxWorkingSetSize");
        MTLTimestamp cpu = 0, gpu = 0, later = 0, ignored = 0;
        [device sampleTimestamps:&cpu gpuTimestamp:&gpu];
        [device sampleTimestamps:&later gpuTimestamp:&ignored];
        check(cpu && cpu == gpu && later >= cpu, "sampleTimestamps");
        MTLSamplePosition positions[4];
        [device getDefaultSamplePositions:positions count:4];
        check(positions[0].x == .375f && positions[0].y == .125f && positions[3].x == .625f && positions[3].y == .875f, "four sample positions");
        [device getDefaultSamplePositions:positions count:1];
        check(positions[0].x == .5f && positions[0].y == .5f, "one sample position");
        check(device.sparseTileSizeInBytes == 16384, "sparseTileSizeInBytes");
        check([device minimumTextureBufferAlignmentForPixelFormat:MTLPixelFormatRGBA8Unorm] ==
              [device minimumLinearTextureAlignmentForPixelFormat:MTLPixelFormatRGBA8Unorm], "minimumTextureBufferAlignmentForPixelFormat");

        const NSUInteger before = device.currentAllocatedSize;
        NSUInteger holding, heaped, again;
        @autoreleasepool {
            id<MTLBuffer> large = [device newBufferWithLength:32 << 20 options:MTLResourceStorageModePrivate];
            holding = device.currentAllocatedSize;
            MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
            hd.size = 16 << 20;
            hd.storageMode = MTLStorageModePrivate;
            id<MTLHeap> heap = [device newHeapWithDescriptor:hd];
            heaped = device.currentAllocatedSize;
            id<MTLBuffer> inside = [heap newBufferWithLength:1 << 20 options:MTLResourceStorageModePrivate];
            again = device.currentAllocatedSize;
            check(inside.hazardTrackingMode == MTLHazardTrackingModeUntracked && heap.hazardTrackingMode == MTLHazardTrackingModeUntracked,
                  "a heap and its buffers are not tracked");
            check(large.hazardTrackingMode == MTLHazardTrackingModeTracked, "a buffer of the device is tracked");
            [large addDebugMarker:@"part" range:NSMakeRange(0, 16)];
            [large removeAllDebugMarkers];
        }
        printf("allocated %lu, %lu, %lu, %lu, %lu\n", (unsigned long)before, (unsigned long)holding, (unsigned long)heaped,
               (unsigned long)again, (unsigned long)device.currentAllocatedSize);
        check(holding == before + (32 << 20) && heaped == holding + (16 << 20) && again == heaped, "currentAllocatedSize grows by a buffer and a heap");
        check(device.currentAllocatedSize == before, "currentAllocatedSize falls again");

        id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
        if (!library) { printf("FAIL library %s\n", error.localizedDescription.UTF8String); return 1; }
        check(library.type == MTLLibraryTypeExecutable && !library.installName, "an executable library");
        id<MTLFunction> function = [library newFunctionWithName:@"fill"];
        MTLComputePipelineDescriptor *pd = [MTLComputePipelineDescriptor new];
        pd.computeFunction = function;
        pd.label = @"fill";
        __block id<MTLComputePipelineState> pipeline = nil;
        dispatch_semaphore_t made = dispatch_semaphore_create(0);
        [device newComputePipelineStateWithDescriptor:pd options:MTLPipelineOptionNone
            completionHandler:^(id<MTLComputePipelineState> state, MTLComputePipelineReflection *reflection, NSError *e) {
                pipeline = state;
                dispatch_semaphore_signal(made);
            }];
        dispatch_semaphore_wait(made, DISPATCH_TIME_FOREVER);
        check(pipeline && [pipeline.label isEqual:@"fill"], "a compute pipeline from a descriptor, asynchronously");

        // The members of the argument buffer in the reflection of a pipeline.
        MTLComputePipelineReflection *reflection = nil;
        [device newComputePipelineStateWithFunction:function options:MTLPipelineOptionArgumentInfo | MTLPipelineOptionBufferTypeInfo
                                         reflection:&reflection error:&error];
        MTLStructType *structure = reflection.arguments.firstObject.bufferStructType;
        for (MTLStructMember *m in structure.members)
            printf("member %s type %lu id %lu offset %lu\n", m.name.UTF8String, (unsigned long)m.dataType, (unsigned long)m.argumentIndex, (unsigned long)m.offset);
        MTLStructMember *pointer = [structure memberByName:@"out"], *drawn = [structure memberByName:@"picture"],
                        *filtering = [structure memberByName:@"filter"], *scaling = [structure memberByName:@"scale"],
                        *listing = [structure memberByName:@"more"], *coloring = [structure memberByName:@"color"];
        check(structure.members.count == 6 && pointer.dataType == MTLDataTypePointer && pointer.pointerType.elementType == MTLDataTypeUInt &&
              pointer.pointerType.access == MTLArgumentAccessReadWrite && pointer.argumentIndex == 0, "a pointer in an argument buffer");
        check(drawn.dataType == MTLDataTypeTexture && drawn.textureReferenceType.textureType == MTLTextureType2D &&
              drawn.textureReferenceType.textureDataType == MTLDataTypeFloat && drawn.argumentIndex == 1, "a texture in an argument buffer");
        check(filtering.dataType == MTLDataTypeSampler && filtering.argumentIndex == 2 && scaling.dataType == MTLDataTypeFloat &&
              scaling.argumentIndex == 3, "a sampler and a number in an argument buffer");
        MTLStructMember *elements = listing.structType.members.firstObject;
        check(listing.argumentIndex == 4 && elements.dataType == MTLDataTypeArray && elements.arrayType.arrayLength == 2 &&
              elements.arrayType.elementType == MTLDataTypePointer && elements.arrayType.stride == 8 &&
              coloring.dataType == MTLDataTypeFloat3 && coloring.argumentIndex == 6, "an array of pointers in an argument buffer");

        // The same structure from the function and from a list, not in order.
        id<MTLArgumentEncoder> declared = [function newArgumentEncoderWithBufferIndex:0];
        id<MTLArgumentEncoder> listed = [device newArgumentEncoderWithArguments:@[
            member(6, MTLDataTypeFloat3, 0), member(4, MTLDataTypePointer, 2), member(0, MTLDataTypePointer, 0),
            member(2, MTLDataTypeSampler, 0), member(1, MTLDataTypeTexture, 0), member(3, MTLDataTypeFloat, 0)]];
        printf("argument buffer %lu/%lu, listed %lu/%lu\n", (unsigned long)declared.encodedLength, (unsigned long)declared.alignment,
               (unsigned long)listed.encodedLength, (unsigned long)listed.alignment);
        check(declared.encodedLength == listed.encodedLength && declared.alignment == listed.alignment, "size and alignment of the listed structure");

        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float width:4 height:4 mipmapped:NO];
        id<MTLTexture> picture = [device newTextureWithDescriptor:td];
        float texels[16];
        for (int i = 0; i < 16; ++i) texels[i] = 2.5f;
        [picture replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:texels bytesPerRow:16];
        check([(id<Queries>)picture compressionType] == 0 && picture.hazardTrackingMode == MTLHazardTrackingModeTracked, "texture properties");
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.supportArgumentBuffers = YES;
        id<MTLSamplerState> filter = [device newSamplerStateWithDescriptor:sd];
        id<MTLBuffer> out[3];
        for (int i = 0; i < 3; ++i) out[i] = [device newBufferWithLength:64 options:0];
        id<MTLBuffer> arguments[2];
        for (int i = 0; i < 2; ++i) {
            id<MTLArgumentEncoder> encoder = i ? listed : declared;
            arguments[i] = [device newBufferWithLength:encoder.encodedLength options:0];
            memset(arguments[i].contents, 0, encoder.encodedLength);
            [encoder setArgumentBuffer:arguments[i] offset:0];
            [encoder setBuffer:out[0] offset:0 atIndex:0];
            [encoder setTexture:picture atIndex:1];
            [encoder setSamplerState:filter atIndex:2];
            *(float *)[encoder constantDataAtIndex:3] = 4;
            [encoder setBuffer:out[1] offset:0 atIndex:4];
            [encoder setBuffer:out[2] offset:0 atIndex:5];
            const float color[3] = {1, 2, 4};
            memcpy([encoder constantDataAtIndex:6], color, sizeof color);
        }
        check(!memcmp(arguments[0].contents, arguments[1].contents, declared.encodedLength), "both encoders write the same bytes");

        id<MTLCommandBuffer> commands = [queue commandBuffer];
        [(id<Queries>)queue insertDebugCaptureBoundary];
        MTLComputePassDescriptor *cd = [MTLComputePassDescriptor computePassDescriptor];
        cd.dispatchType = MTLDispatchTypeConcurrent;
        id<MTLComputeCommandEncoder> compute = [commands computeCommandEncoderWithDescriptor:cd];
        check(compute.dispatchType == MTLDispatchTypeConcurrent, "dispatch type of the pass descriptor");
        [compute setComputePipelineState:pipeline];
        [compute setBuffer:arguments[1] offset:0 atIndex:0];
        for (int i = 0; i < 3; ++i) [compute useResource:out[i] usage:MTLResourceUsageWrite];
        [compute useResource:picture usage:MTLResourceUsageRead];
        [compute dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
        [compute endEncoding];
        id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoderWithDescriptor:[MTLBlitPassDescriptor blitPassDescriptor]];
        [blit optimizeContentsForCPUAccess:picture];
        [blit optimizeContentsForCPUAccess:picture slice:0 level:0];
        [blit endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        BOOL right = commands.status == MTLCommandBufferStatusCompleted;
        const uint32_t *a = out[0].contents, *b = out[1].contents, *c = out[2].contents;
        for (uint32_t i = 0; i < 16; ++i) right &= a[i] == 10 + i && b[i] == i * 3 && c[i] == 7;
        printf("kernel %u %u %u\n", a[1], b[1], c[1]);
        check(right, "a kernel reads the listed argument buffer");
        printf(failures ? "FAIL metal device queries %d\n" : "PASS metal device queries\n", failures);
    }
    return failures != 0;
}
