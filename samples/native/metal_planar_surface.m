// A planar video buffer as decoded frames arrive: CoreVideo's 420f
// (kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) on an IOSurface, read by
// Metal through CVMetalTextureCache as R8Unorm luma (plane 0) and RG8Unorm
// chroma (plane 1). The CPU writes each plane at its own base address and
// row stride; a second CPU write must reach the same textures again.
#import <CoreVideo/CoreVideo.h>
#import <Metal/Metal.h>
#include <math.h>
#include <stdio.h>

static const int W = 8, H = 4;

static void fill(CVPixelBufferRef pixels, unsigned seed) {
    CVPixelBufferLockBaseAddress(pixels, 0);
    uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(pixels, 0);
    const size_t yRow = CVPixelBufferGetBytesPerRowOfPlane(pixels, 0);
    for (int r = 0; r < H; ++r)
        for (int c = 0; c < W; ++c) y[r * yRow + c] = (uint8_t)(seed + r * 16 + c);
    uint8_t *uv = CVPixelBufferGetBaseAddressOfPlane(pixels, 1);
    const size_t uvRow = CVPixelBufferGetBytesPerRowOfPlane(pixels, 1);
    for (int r = 0; r < H / 2; ++r)
        for (int c = 0; c < W / 2; ++c) {
            uv[r * uvRow + c * 2] = (uint8_t)(seed + 100 + r * 8 + c);
            uv[r * uvRow + c * 2 + 1] = (uint8_t)(seed + 200 - r * 8 - c);
        }
    CVPixelBufferUnlockBaseAddress(pixels, 0);
}

static int check(id<MTLDevice> device, id<MTLCommandQueue> queue, id<MTLComputePipelineState> pipe,
                 id<MTLTexture> luma, id<MTLTexture> chroma, unsigned seed) {
    id<MTLBuffer> out = [device newBufferWithLength:(W * H + W * H / 4) * 16 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    id<MTLComputeCommandEncoder> e = [cmd computeCommandEncoder];
    [e setComputePipelineState:pipe];
    [e setTexture:luma atIndex:0];
    [e setTexture:chroma atIndex:1];
    [e setBuffer:out offset:0 atIndex:0];
    [e dispatchThreads:MTLSizeMake(W, H, 1) threadsPerThreadgroup:MTLSizeMake(W, H, 1)];
    [e endEncoding];
    [cmd commit];
    [cmd waitUntilCompleted];
    if (cmd.status != MTLCommandBufferStatusCompleted) return 1;
    const float *v = out.contents;
    for (int r = 0; r < H; ++r)
        for (int c = 0; c < W; ++c)
            if (fabsf(v[(r * W + c) * 4] - (uint8_t)(seed + r * 16 + c) / 255.0f) > 0.002f) return 2;
    v += W * H * 4;
    for (int r = 0; r < H / 2; ++r)
        for (int c = 0; c < W / 2; ++c) {
            const float *p = v + (r * (W / 2) + c) * 4;
            if (fabsf(p[0] - (uint8_t)(seed + 100 + r * 8 + c) / 255.0f) > 0.002f ||
                fabsf(p[1] - (uint8_t)(seed + 200 - r * 8 - c) / 255.0f) > 0.002f) return 3;
        }
    return 0;
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        NSDictionary *attrs = @{(id)kCVPixelBufferIOSurfacePropertiesKey: @{},
                                (id)kCVPixelBufferMetalCompatibilityKey: @YES};
        CVPixelBufferRef pixels = NULL;
        if (CVPixelBufferCreate(NULL, W, H, kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,
                                (__bridge CFDictionaryRef)attrs, &pixels) != kCVReturnSuccess) return 10;
        IOSurfaceRef surface = CVPixelBufferGetIOSurface(pixels);
        if (!surface || IOSurfaceGetPlaneCount(surface) != 2) return 11;
        CVMetalTextureCacheRef cache = NULL;
        if (CVMetalTextureCacheCreate(NULL, NULL, device, NULL, &cache) != kCVReturnSuccess) return 12;
        CVMetalTextureRef y = NULL, uv = NULL;
        if (CVMetalTextureCacheCreateTextureFromImage(NULL, cache, pixels, NULL, MTLPixelFormatR8Unorm,
                                                      W, H, 0, &y) != kCVReturnSuccess ||
            CVMetalTextureCacheCreateTextureFromImage(NULL, cache, pixels, NULL, MTLPixelFormatRG8Unorm,
                                                      W / 2, H / 2, 1, &uv) != kCVReturnSuccess) return 13;
        id<MTLTexture> luma = CVMetalTextureGetTexture(y), chroma = CVMetalTextureGetTexture(uv);
        if (!luma || !chroma || luma.width != W || chroma.width != W / 2 || chroma.height != H / 2) return 14;
        NSString *src = @"#include <metal_stdlib>\nusing namespace metal;\n"
            "kernel void look(texture2d<float> y [[texture(0)]], texture2d<float> uv [[texture(1)]],"
            " device float4 *out [[buffer(0)]], uint2 p [[thread_position_in_grid]]) {"
            " out[p.y * 8 + p.x] = y.read(p);"
            " if (p.x < 4 && p.y < 2) out[32 + p.y * 4 + p.x] = uv.read(p); }";
        NSError *error = nil;
        id<MTLComputePipelineState> pipe = [device newComputePipelineStateWithFunction:
            [[device newLibraryWithSource:src options:nil error:&error] newFunctionWithName:@"look"] error:&error];
        if (!pipe) { printf("%s\n", error.localizedDescription.UTF8String); return 15; }
        fill(pixels, 3);
        int status = check(device, queue, pipe, luma, chroma, 3);
        if (status) return 20 + status;
        fill(pixels, 40); // the next frame into the same buffer
        status = check(device, queue, pipe, luma, chroma, 40);
        if (status) return 30 + status;
        CFRelease(y);
        CFRelease(uv);
        CFRelease(cache);
        CVPixelBufferRelease(pixels);
        puts("420f luma and chroma planes read twice through CVMetalTextureCache");
    }
    return 0;
}
