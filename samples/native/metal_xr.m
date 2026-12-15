// MTLPixelFormatBGR10_XR on an IOSurface of kCVPixelFormatType_30RGBLEPackedWideGamut
// ('w30r'): CPU words reach shaders as (code - 384) / 510 with alpha 1, a
// render clear comes back as rounded codes with the two top bits zero, and
// replaceRegion/getBytes round-trip the words of an ordinary texture.
#import <Metal/Metal.h>
#include <IOSurface/IOSurfaceRef.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

static uint32_t word(unsigned r, unsigned g, unsigned b) { return b | g << 10 | r << 20; }

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        const int w = 4, h = 4;
        NSDictionary *properties = @{(id)kIOSurfaceWidth: @(w), (id)kIOSurfaceHeight: @(h),
            (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @64,
            (id)kIOSurfacePixelFormat: @((unsigned)'w30r')};
        IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
        if (!surface) return 1;
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGR10_XR
            width:w height:h mipmapped:NO];
        d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        id<MTLTexture> texture = [device newTextureWithDescriptor:d iosurface:surface plane:0];
        if (!texture) return 2;

        // CPU words, then a shader read of four of them.
        const uint32_t codes[4] = {word(384, 512, 768), word(0, 1023, 894), word(895, 384, 0), word(129, 640, 500)};
        IOSurfaceLock(surface, 0, NULL);
        uint8_t *base = IOSurfaceGetBaseAddress(surface);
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
            const float expected[4] = {(r - 384.f) / 510, (g - 384.f) / 510, (b - 384.f) / 510, 1};
            for (int c = 0; c < 4; ++c)
                if (!(fabsf(read[c] - expected[c]) < 0.001f)) {
                    printf("read %d: %f %f %f %f\n", i, read[0], read[1], read[2], read[3]);
                    return 4;
                }
        }

        // A render clear: (1, -0.5, 0.2) are codes 894, 129 and 486.
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = texture;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(1, -0.5, 0.2, 0.3);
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
                if (value != word(894, 129, 486)) {
                    printf("clear %d,%d: %08x\n", x, y, value);
                    return 5;
                }
            }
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
    }
    return 0;
}
