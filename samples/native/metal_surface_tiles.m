// Repeated IOSurface reads with padding, alias writes and queue changes.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>

int main(void) {
    @autoreleasepool {
        enum { w = 1021, h = 768, bytes = 4*w };
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> first = [device newCommandQueue], second = [device newCommandQueue];
        IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)@{
            (id)kIOSurfaceWidth:@(w), (id)kIOSurfaceHeight:@(h), (id)kIOSurfaceBytesPerElement:@4,
            (id)kIOSurfaceBytesPerRow:@4096, (id)kIOSurfacePixelFormat:@((uint32_t)'BGRA')});
        if (!surface || !first || !second || IOSurfaceLock(surface, 0, NULL)) return 1;
        size_t row = IOSurfaceGetBytesPerRow(surface);
        uint8_t *base = IOSurfaceGetBaseAddress(surface);
        if (!base || row <= bytes) return 2;
        memset(base, 0x57, row*h);
        IOSurfaceUnlock(surface, 0, NULL);
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
            width:w height:h mipmapped:NO];
        desc.storageMode = MTLStorageModeShared;
        desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        id<MTLTexture> tile = [device newTextureWithDescriptor:desc iosurface:surface plane:0];
        id<MTLTexture> alias = [device newTextureWithDescriptor:desc iosurface:surface plane:0];
        id<MTLTexture> copy = [device newTextureWithDescriptor:desc];
        if (!tile || !alias || !copy) return 3;
        uint8_t *out = malloc(bytes*h);
        if (!out) return 4;
        for (unsigned pass = 0; pass < 15; ++pass) {
            id<MTLCommandQueue> queue = pass == 12 ? second : first;
            // Change only the last byte without bumping the seed.
            if (pass == 3) base[(h-1)*row+bytes-1] ^= 1;
            if (pass == 6) {
                MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
                rp.colorAttachments[0].texture = alias;
                rp.colorAttachments[0].loadAction = MTLLoadActionClear;
                rp.colorAttachments[0].storeAction = MTLStoreActionStore;
                rp.colorAttachments[0].clearColor = MTLClearColorMake(0,1,0,1);
                id<MTLCommandBuffer> paint = [queue commandBuffer];
                [[paint renderCommandEncoderWithDescriptor:rp] endEncoding];
                [paint commit];
                [paint waitUntilCompleted];
                if (paint.status != MTLCommandBufferStatusCompleted || base[1] != 255) return 5;
                // Restore the old input. Reusing pre-clear data would now show green.
                memset(base, 0x57, row*h);
                base[(h-1)*row+bytes-1] ^= 1;
            }
            if (pass == 9) {
                uint32_t pixel = 0x12345678;
                [alias replaceRegion:MTLRegionMake2D(0,0,1,1) mipmapLevel:0 withBytes:&pixel bytesPerRow:4];
                if (memcmp(base, &pixel, 4)) return 6;
                memset(base, 0x57, 4);
            }
            if (pass == 12) base[row+3] ^= 8;
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
            [blit copyFromTexture:tile sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
                sourceSize:MTLSizeMake(w,h,1) toTexture:copy destinationSlice:0 destinationLevel:0
                destinationOrigin:MTLOriginMake(0,0,0)];
            [blit endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) return 7;
            [copy getBytes:out bytesPerRow:bytes fromRegion:MTLRegionMake2D(0,0,w,h) mipmapLevel:0];
            for (size_t y = 0; y < h; ++y) {
                if (memcmp(base+y*row, out+y*bytes, bytes)) return 10+pass;
                for (size_t x = bytes; x < row; ++x) if (base[y*row+x] != 0x57) return 30+pass;
            }
        }
        free(out);
        CFRelease(surface);
        puts("IOSurface tile copies, raw store, alias clear, replace and queue switch passed");
        return 0;
    }
}
