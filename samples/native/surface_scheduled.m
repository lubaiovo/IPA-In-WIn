// Consume an IOSurface at scheduling, before Metal completion handlers run.
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include <stdio.h>

static int consume(IOSurfaceLockOptions readOptions) {
    @autoreleasepool {
        const size_t w = 37, h = 19, row = IOSurfaceAlignProperty(kIOSurfaceBytesPerRow, w * 4);
        NSDictionary *options = @{(id)kIOSurfaceWidth: @(w), (id)kIOSurfaceHeight: @(h),
            (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @(row),
            (id)kIOSurfacePixelFormat: @((unsigned)'BGRA')};
        IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)options);
        if (!surface || IOSurfaceLock(surface, 0, NULL)) return 1;
        uint8_t *base = IOSurfaceGetBaseAddress(surface);
        memset(base, 0x55, h * row);
        if (IOSurfaceUnlock(surface, 0, NULL)) return 2;
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
            width:w height:h mipmapped:NO];
        desc.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> target = [device newTextureWithDescriptor:desc iosurface:surface plane:0];
        if (!target || !queue) return 3;
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(1, 0, 0, 1);
        id<MTLCommandBuffer> cmd = [queue commandBuffer];
        [[cmd renderCommandEncoderWithDescriptor:pass] endEncoding];
        __block unsigned red = 0, busy = 0;
        [cmd addScheduledHandler:^(id<MTLCommandBuffer> cb) {
            if (cb.status != MTLCommandBufferStatusScheduled) return;
            IOSurfaceLockOptions avoid = kIOSurfaceLockReadOnly | kIOSurfaceLockAvoidSync;
            busy = IOSurfaceLock(surface, avoid, NULL);
            if (!busy && IOSurfaceUnlock(surface, avoid, NULL)) return;
            uint32_t seed = 0, after = 0;
            if (IOSurfaceLock(surface, readOptions, &seed)) return;
            for (size_t y = 0; y < h; ++y) {
                for (size_t x = 0; x < w; ++x) red += ((uint32_t *)(base + y * row))[x] == 0xffff0000;
                for (size_t x = 4 * w; x < row; ++x) if (base[y * row + x] != 0x55) return;
            }
            if (IOSurfaceUnlock(surface, readOptions, &after) || after != seed) return;
            // A second lock needs no GPU work. Retirement must not replay the download.
            if (IOSurfaceLock(surface, kIOSurfaceLockAvoidSync, NULL)) return;
            base[0] = 0x33;
            if (IOSurfaceUnlock(surface, kIOSurfaceLockAvoidSync, NULL)) red = 0;
        }];
        [cmd commit];
        [cmd waitUntilCompleted];
        printf("scheduled IOSurface avoid=%08x red=%u cpu=%02x\n", busy, red, base[0]);
        // 21D61 IOSurface 0xfffffff029cf6ec4: kIOReturnCannotLock on pending readback.
        int ok = busy == 0xe00002cc && red == w * h && base[0] == 0x33;
        CFRelease(surface);
        return ok ? 0 : 4;
    }
}

int main(void) {
    int result = consume(kIOSurfaceLockReadOnly);
    // Espresso 21D61 uses the additional ordering bit in the lock trap.
    return result ? result : consume(kIOSurfaceLockReadOnly | 4);
}
