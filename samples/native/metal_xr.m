// MTLPixelFormatBGR10_XR on an IOSurface of kCVPixelFormatType_30RGBLEPackedWideGamut
// ('w30r'): CPU words reach shaders as (code - 384) / 510 with alpha 1, a
// render clear comes back as rounded codes with the two top bits zero, and
// replaceRegion/getBytes round-trip the words of an ordinary texture.
#import <Metal/Metal.h>
#include <IOSurface/IOSurfaceRef.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#ifdef XR_ALPHA_PROBE
#include <CoreVideo/CoreVideo.h>
#endif

#ifdef XR_SRGB_PROBE
// MTLPixelFormatBGR10_XR_sRGB: the codes are on the extended sRGB curve, shaders and clears have linear light.
static float light(float v) {
    const float a = fabsf(v);
    return copysignf(a <= 0.04045f ? a / 12.92f : powf((a + 0.055f) / 1.055f, 2.4f), v);
}
#define CLEARED word(894, 9, 631)
#else
static float light(float v) { return v; }
#define CLEARED word(894, 129, 486)
#endif
static uint32_t word(unsigned r, unsigned g, unsigned b) { return b | g << 10 | r << 20; }

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        const int w = 4, h = 4;
#ifdef XR_ALPHA_PROBE
        // 21D61 CoreVideo specifies wide RGB plus an opaque 8-bit alpha
        // black block. Deliberately leave gaps and use unequal row pitches.
        NSDictionary *format = CFBridgingRelease(CVPixelFormatDescriptionCreateWithPixelFormatType(NULL, 'b3a8'));
        NSArray *planes = format[@"Planes"];
        if (![format[@"ContainsAlpha"] boolValue] || ![format[@"ContainsRGB"] boolValue] ||
            ![format[@"ComponentRange"] isEqual:@"WideRange"] || planes.count != 2 ||
            [planes[0][@"BitsPerBlock"] intValue] != 32 || [planes[1][@"BitsPerBlock"] intValue] != 8)
            return 7;
        NSDictionary *properties = @{(id)kIOSurfaceWidth: @(w), (id)kIOSurfaceHeight: @(h),
            (id)kIOSurfacePixelFormat: @((unsigned)'b3a8'), (id)kIOSurfaceAllocSize: @4096,
            (id)kIOSurfacePlaneInfo: @[
                @{(id)kIOSurfacePlaneWidth:@(w), (id)kIOSurfacePlaneHeight:@(h),
                  (id)kIOSurfacePlaneBytesPerElement:@4, (id)kIOSurfacePlaneBytesPerRow:@64,
                  (id)kIOSurfacePlaneOffset:@0, (id)kIOSurfacePlaneSize:@256},
                @{(id)kIOSurfacePlaneWidth:@(w), (id)kIOSurfacePlaneHeight:@(h),
                  (id)kIOSurfacePlaneBytesPerElement:@1, (id)kIOSurfacePlaneBytesPerRow:@32,
                  (id)kIOSurfacePlaneOffset:@512, (id)kIOSurfacePlaneSize:@128}]};
#ifdef XR_SRGB_PROBE
        const MTLPixelFormat pixelFormat = (MTLPixelFormat)551;
#else
        const MTLPixelFormat pixelFormat = (MTLPixelFormat)550;
#endif
#else
#ifdef XR_SRGB_PROBE
        const MTLPixelFormat pixelFormat = MTLPixelFormatBGR10_XR_sRGB;
#else
        const MTLPixelFormat pixelFormat = MTLPixelFormatBGR10_XR;
#endif
        NSDictionary *properties = @{(id)kIOSurfaceWidth: @(w), (id)kIOSurfaceHeight: @(h),
            (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @64,
            (id)kIOSurfacePixelFormat: @((unsigned)'w30r')};
#endif
        IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
        if (!surface) return 1;
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pixelFormat
            width:w height:h mipmapped:NO];
        d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        id<MTLTexture> texture = [device newTextureWithDescriptor:d iosurface:surface plane:0];
        if (!texture) return 2;

        // CPU words, then a shader read of four of them.
        const uint32_t codes[4] = {word(384, 512, 768), word(0, 1023, 894), word(895, 384, 0), word(129, 640, 500)};
        IOSurfaceLock(surface, 0, NULL);
        uint8_t *base = IOSurfaceGetBaseAddress(surface);
#ifdef XR_ALPHA_PROBE
        uint8_t *opacity = IOSurfaceGetBaseAddressOfPlane(surface, 1);
        if (opacity != base+512 || IOSurfaceGetBytesPerRowOfPlane(surface, 1) != 32) return 8;
        memset(base, 0xa5, 4096);
        const uint8_t alpha[4] = {0, 64, 128, 255};
        for (int y=0; y<h; ++y) memcpy(opacity + 32*y, alpha, w);
#endif
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x)
                memcpy(base + y * 64 + x * 4, &codes[(x + y) % 4], 4);
        IOSurfaceUnlock(surface, 0, NULL);
        NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
            "kernel void probe(texture2d<float, access::read> t [[texture(0)]], device float4 *out [[buffer(0)]], "
            "uint3 p [[thread_position_in_grid]]) { out[p.x] = t.read(uint2(p.x, 0)); }";
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
        id<MTLComputePipelineState> pipeline =
            [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"probe"] error:&error];
        if (!pipeline) return 3;
        id<MTLBuffer> out = [device newBufferWithLength:4 * 16 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cmd = [queue commandBuffer];
        id<MTLComputeCommandEncoder> compute = [cmd computeCommandEncoder];
        [compute setComputePipelineState:pipeline];
        [compute setTexture:texture atIndex:0];
        [compute setBuffer:out offset:0 atIndex:0];
        [compute dispatchThreads:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [compute endEncoding];
        [cmd commit];
        [cmd waitUntilCompleted];
        const float *read = out.contents;
        for (int i = 0; i < 4; ++i, read += 4) {
            const unsigned r = codes[i] >> 20 & 0x3ff, g = codes[i] >> 10 & 0x3ff, b = codes[i] & 0x3ff;
            float expected[4] = {light((r - 384.f) / 510), light((g - 384.f) / 510), light((b - 384.f) / 510), 1};
#ifdef XR_ALPHA_PROBE
            expected[3] = alpha[i] / 255.f;
#endif
            for (int c = 0; c < 4; ++c)
                if (!(fabsf(read[c] - expected[c]) < 0.001f)) {
                    printf("read %d: %f %f %f %f\n", i, read[0], read[1], read[2], read[3]);
                    return 4;
                }
        }

        // A render clear: (1, -0.5, 0.2) are codes 894, 129 and 486; of linear light 894, 9 and 631.
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = texture;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(1, -0.5, 0.2, 0.5);
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        cmd = [queue commandBuffer];
        [[cmd renderCommandEncoderWithDescriptor:pass] endEncoding];
        [cmd commit];
        [cmd waitUntilCompleted];
        IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL);
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                uint32_t value;
                memcpy(&value, base + y * 64 + x * 4, 4);
                if (value != CLEARED) {
                    printf("clear %d,%d: %08x\n", x, y, value);
                    return 5;
                }
            }
#ifdef XR_ALPHA_PROBE
        for (int i=0; i<4096; ++i) {
            if (i<256 && (i%64)<w*4) continue;
            const int value = i>=512 && i<640 && (i%32)<w ? 128 : 0xa5;
            if (base[i]!=value) {
                printf("alpha/padding at %d: %u expected %d\n", i, base[i], value);
                return 9;
            }
        }
        IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
        CFRelease(surface);
        puts("b3a8 wide RGB and alpha shader reads, clear, pitches and padding verified");
#else
        IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);

        // replaceRegion and getBytes of an ordinary texture keep the words.
        d.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> plain = [device newTextureWithDescriptor:d];
        [plain replaceRegion:MTLRegionMake2D(1, 1, 2, 2) mipmapLevel:0 withBytes:codes bytesPerRow:8];
        uint32_t back[4] = {0};
        [plain getBytes:back bytesPerRow:8 fromRegion:MTLRegionMake2D(1, 1, 2, 2) mipmapLevel:0];
        if (memcmp(back, codes, sizeof codes)) {
            printf("round trip: %08x %08x %08x %08x\n", back[0], back[1], back[2], back[3]);
            return 6;
        }
        CFRelease(surface);
        puts("BGR10_XR IOSurface words, shader reads, render clear and CPU round trip verified");
#endif
    }
    return 0;
}
