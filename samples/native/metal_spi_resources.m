#import <Metal/Metal.h>
#import <objc/message.h>
#include <stdio.h>
#include <string.h>

// Placement heaps, wired-memory option bits, an unaligned bytes-no-copy
// buffer, command-buffer userDictionary, trace object IDs, texture write
// rounding modes and a texture of a private YCbCr pixel format, as 21D61
// system daemons use them (native/README.md, phase 94).
static id<MTLCommandBuffer> fill(id<MTLCommandQueue> queue, id<MTLBuffer> buffer, NSRange range, uint8_t value) {
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    id<MTLBlitCommandEncoder> enc = [cmd blitCommandEncoder];
    [enc fillBuffer:buffer range:range value:value];
    [enc endEncoding];
    [cmd commit];
    [cmd waitUntilCompleted];
    return cmd;
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        const MTLResourceOptions shared = MTLResourceStorageModeShared;

        // Placement heap: buffers at the client's offsets (multiples of the
        // device's heap alignment) share the heap's bytes.
        const NSUInteger align = [dev heapBufferSizeAndAlignWithLength:4096 options:shared].align;
        MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
        hd.type = MTLHeapTypePlacement;
        hd.storageMode = MTLStorageModeShared;
        hd.size = 2 * align;
        id<MTLHeap> heap = [dev newHeapWithDescriptor:hd];
        if (!align || !heap || heap.type != MTLHeapTypePlacement) return 1;
        id<MTLBuffer> whole = [heap newBufferWithLength:2 * align options:shared offset:0];
        id<MTLBuffer> part = [heap newBufferWithLength:align options:shared offset:align];
        if (!whole || !part || whole.heapOffset != 0 || part.heapOffset != align) return 2;
        memset(whole.contents, 0x11, 2 * align);
        fill(queue, part, NSMakeRange(0, 4096), 0x5a);
        const uint8_t *bytes = whole.contents;
        for (unsigned i = 0; i < align + 4096; ++i) if (bytes[i] != (i < align ? 0x11 : 0x5a)) return 3;

        // Wired memory (resource option bits 21-22) is accepted.
        if (![dev newBufferWithLength:16 options:shared | 0x600000]) return 4;

        // Bytes-no-copy over 16-byte aligned memory that is not page aligned.
        NSMutableData *data = [NSMutableData dataWithLength:0x2548];
        id<MTLBuffer> client = [dev newBufferWithBytesNoCopy:data.mutableBytes length:data.length options:shared deallocator:nil];
        if (!client || client.contents != data.mutableBytes) return 5;
        fill(queue, client, NSMakeRange(16, 32), 0x77);
        const uint8_t *client_bytes = data.bytes;
        for (unsigned i = 0; i < 64; ++i) if (client_bytes[i] != (i >= 16 && i < 48 ? 0x77 : 0)) return 6;

        // SPI userDictionary and globalTraceObjectID.
        id<MTLCommandBuffer> cmd = [queue commandBuffer];
        SEL dictionary = sel_registerName("userDictionary"), trace = sel_registerName("globalTraceObjectID");
        NSMutableDictionary *user = ((id (*)(id, SEL))objc_msgSend)(cmd, dictionary);
        user[@"key"] = @1;
        if (((id (*)(id, SEL))objc_msgSend)(cmd, dictionary) != user) return 7;
        id<MTLComputeCommandEncoder> first = [cmd computeCommandEncoder];
        const uint64_t id1 = ((uint64_t (*)(id, SEL))objc_msgSend)(first, trace);
        if (!id1 || ((uint64_t (*)(id, SEL))objc_msgSend)(first, trace) != id1) return 8;
        [first endEncoding];
        id<MTLComputeCommandEncoder> second = [cmd computeCommandEncoder];
        const uint64_t id2 = ((uint64_t (*)(id, SEL))objc_msgSend)(second, trace);
        [second endEncoding];
        if (!id2 || id2 == id1) return 9;
        [cmd commit];
        [cmd waitUntilCompleted];

        // Texture write rounding: only the default mode.
        SEL rounding = sel_registerName("supportsTextureWriteRoundingMode:");
        if (!((BOOL (*)(id, SEL, NSInteger))objc_msgSend)(dev, rounding, 0) ||
            ((BOOL (*)(id, SEL, NSInteger))objc_msgSend)(dev, rounding, 1)) return 10;

        // MTLPixelFormatYCBCR8_420_2P (500): made, never touched here.
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)500
            width:8 height:8 mipmapped:NO];
        desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        if (![dev newTextureWithDescriptor:desc]) return 11;

        puts("placement heap aliases, wired options, unaligned no-copy buffer, userDictionary, trace IDs, "
             "rounding modes and a YCbCr texture verified");

        // A stitchable Core Image kernel of the system's camera library: the
        // reflection Core Image binds it with (SPI -[MTLFunction arguments],
        // importedLibraries).
        NSURL *url = [NSURL fileURLWithPath:@"/System/Library/VideoProcessors/CCPortrait.bundle/CoreImageKernels.ci.metallib"];
        NSError *error = nil;
        id<MTLLibrary> library = [dev newLibraryWithURL:url error:&error];
        id<MTLFunction> kernel = [library newFunctionWithName:@"crispHairDownsamplingSingle"];
        if (!kernel || kernel.functionType != MTLFunctionTypeVisible) return 12;
        NSArray *bindings = ((NSArray * (*)(id, SEL))objc_msgSend)(kernel, sel_registerName("arguments"));
        NSArray *imports = ((NSArray * (*)(id, SEL))objc_msgSend)(kernel, sel_registerName("importedLibraries"));
        if (bindings.count != 5 || imports) return 13;
        NSMutableString *seen = [NSMutableString string];
        for (id binding in bindings) {
            MTLType *type = ((MTLType * (*)(id, SEL))objc_msgSend)(binding, sel_registerName("dataTypeDescription"));
            [seen appendFormat:@"%@:%lu:%lu", ((NSString * (*)(id, SEL))objc_msgSend)(binding, sel_registerName("name")),
                (unsigned long)((NSUInteger (*)(id, SEL))objc_msgSend)(binding, sel_registerName("type")), (unsigned long)type.dataType];
            if (type.dataType == MTLDataTypeStruct) {
                MTLStructType *s = (MTLStructType *)type;
                NSString *typeName = ((NSString * (*)(id, SEL))objc_msgSend)(s, sel_registerName("typeName"));
                [seen appendFormat:@":%@", typeName];
                for (MTLStructMember *m in s.members) [seen appendFormat:@"/%@=%lu", m.name, (unsigned long)m.dataType];
            }
            [seen appendString:@" "];
        }
        printf("stitchable kernel arguments: %s\n", seen.UTF8String);
        if (![seen isEqualToString:@"inputImage:29:1:coreimage::Sampler_h/t=58/s=59/m=60/dc=4 inputImageExtent:18:19 "
                                    "inputScaleX:18:3 inputScaleY:18:3 dst:29:1:coreimage::destination/c=4 "]) return 14;
        return 0;
    }
}
