// CPU time of command buffers that read large IOSurfaces nobody or somebody
// writes meanwhile. A surface read once on a second queue is uploaded every
// time, so both ways are timed in one process.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>
#import <QuartzCore/QuartzCore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { W = 1170, H = 1536, FRAMES = 120 };
static id<MTLDevice> device;
static id<MTLCommandQueue> queue, other;
static id<MTLTexture> copy;

static void frame(id<MTLCommandQueue> on, NSArray *tiles) {
    id<MTLCommandBuffer> cb = [on commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    for (id<MTLTexture> tile in tiles)
        [blit copyFromTexture:tile sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(W,H,1)
                    toTexture:copy destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
    [blit endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
}

// Milliseconds a frame. `period`: the last row of each tile changes every so many frames.
static double run(int count, int period, BOOL reuse) {
    @autoreleasepool {
        NSMutableArray *tiles = [NSMutableArray array];
        IOSurfaceRef surfaces[16];
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
        desc.storageMode = MTLStorageModeShared;
        desc.usage = MTLTextureUsageShaderRead;
        for (int k = 0; k < count; ++k) {
            surfaces[k] = IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth:@(W), (id)kIOSurfaceHeight:@(H),
                (id)kIOSurfaceBytesPerElement:@4, (id)kIOSurfaceBytesPerRow:@(4*1184), (id)kIOSurfacePixelFormat:@((uint32_t)'BGRA')});
            memset(IOSurfaceGetBaseAddress(surfaces[k]), 17 * k + 1, IOSurfaceGetAllocSize(surfaces[k]));
            [tiles addObject:[device newTextureWithDescriptor:desc iosurface:surfaces[k] plane:0]];
        }
        frame(queue, tiles);
        if (!reuse) frame(other, tiles);
        for (int k = 0; k < 8; ++k) frame(queue, tiles);
        double busy = 0;
        for (int f = 0; f < FRAMES; ++f) {
            if (period && f % period == 0) for (int k = 0; k < count; ++k)
                ((uint8_t *)IOSurfaceGetBaseAddress(surfaces[k]))[(H - 1) * IOSurfaceGetBytesPerRow(surfaces[k]) + 40] ^= 1;
            const double start = CACurrentMediaTime();
            frame(queue, tiles);
            busy += CACurrentMediaTime() - start;
        }
        uint32_t seen = 0;
        [copy getBytes:&seen bytesPerRow:4 * W fromRegion:MTLRegionMake2D(10, H - 1, 1, 1) mipmapLevel:0];
        uint8_t *last = IOSurfaceGetBaseAddress(surfaces[count - 1]);
        if (memcmp(&seen, last + (H - 1) * IOSurfaceGetBytesPerRow(surfaces[count - 1]) + 40, 4)) { puts("stale pixels"); exit(3); }
        [tiles removeAllObjects];
        for (int k = 0; k < count; ++k) CFRelease(surfaces[k]);
        return busy * 1000 / FRAMES;
    }
}

int main(void) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0);
        device = MTLCreateSystemDefaultDevice();
        queue = [device newCommandQueue];
        other = [device newCommandQueue];
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
        desc.storageMode = MTLStorageModeShared;
        copy = [device newTextureWithDescriptor:desc];
        const struct { int count, period; } cases[] = {{1, 0}, {3, 0}, {4, 0}, {5, 0}, {8, 0}, {1, 1}, {3, 1}, {3, 2}, {3, 8}};
        for (int c = 0; c < (int)(sizeof(cases) / sizeof(*cases)); ++c) {
            double times[2][3];
            for (int k = 0; k < 6; ++k) times[k & 1][k / 2] = run(cases[c].count, cases[c].period, k & 1);
            for (int w = 0; w < 2; ++w) for (int k = 0; k < 2; ++k) for (int j = 0; j < 2; ++j)
                if (times[w][j] > times[w][j + 1]) { double t = times[w][j]; times[w][j] = times[w][j + 1]; times[w][j + 1] = t; }
            printf("tiles=%d changed=%s upload=%.2f reuse=%.2f ms\n", cases[c].count,
                   cases[c].period == 0 ? "never" : cases[c].period == 1 ? "always" : cases[c].period == 2 ? "every 2" : "every 8", times[0][1], times[1][1]);
        }
        puts("surface cycle done");
        return 0;
    }
}
