// Exercise first acquisition, resize and pixel storage on independent layers.
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <stdio.h>

static BOOL checkLayer(CAMetalLayer *layer, NSUInteger width, NSUInteger height, NSUInteger index) {
    @autoreleasepool {
        id<CAMetalDrawable> drawable = layer.nextDrawable;
        CGSize size = layer.drawableSize;
        printf("drawable %lu size=%gx%g texture=%lux%lu\n", (unsigned long)index, size.width, size.height,
               (unsigned long)drawable.texture.width, (unsigned long)drawable.texture.height);
        if (!drawable || drawable.layer != layer || drawable.drawableID != index ||
            size.width != width || size.height != height ||
            drawable.texture.width != width || drawable.texture.height != height) return NO;
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = drawable.texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(index & 1, 1, 0, 1);
        id<MTLBuffer> result = [layer.device newBufferWithLength:width*height*4 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> command = [[layer.device newCommandQueue] commandBuffer];
        if (!result || !command) return NO;
        [[command renderCommandEncoderWithDescriptor:pass] endEncoding];
        id<MTLBlitCommandEncoder> copy = [command blitCommandEncoder];
        [copy copyFromTexture:drawable.texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
                   sourceSize:MTLSizeMake(width,height,1) toBuffer:result destinationOffset:0
        destinationBytesPerRow:width*4 destinationBytesPerImage:width*height*4];
        [copy endEncoding];
        [command commit];
        [command waitUntilCompleted];
        if (command.status != MTLCommandBufferStatusCompleted) return NO;
        const uint32_t *pixels = result.contents;
        for (NSUInteger i = 0; i < width*height; ++i)
            if (pixels[i] != ((index & 1) ? 0xffffff00u : 0xff00ff00u)) return NO;
        return YES;
    }
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        CAMetalLayer *a = [CAMetalLayer layer], *b = [CAMetalLayer layer];
        if (!device || !a.device || !b.device) return 1;
        a.framebufferOnly = b.framebufferOnly = NO;
        a.bounds = CGRectMake(8, 2, 7.75, 5.875);
        a.contentsScale = 2;
        if (a.drawableSize.width || a.drawableSize.height || !checkLayer(a, 15, 11, 0)) return 2;
        a.bounds = CGRectMake(2, 4, 20, 12);
        a.contentsScale = 3;
        if (!checkLayer(a, 15, 11, 1)) return 3;
        b.bounds = a.bounds;
        b.contentsScale = a.contentsScale;
        b.drawableSize = CGSizeMake(6.9, 4.1);
        if (!checkLayer(b, 6, 4, 0)) return 4;
        a.drawableSize = CGSizeMake(9, 7);
        a.drawableSize = CGSizeMake(0, 0); // rejected by QuartzCore
        if (!checkLayer(a, 9, 7, 2) || !checkLayer(b, 6, 4, 1)) return 5;
        CAMetalLayer *empty = [CAMetalLayer layer];
        if (empty.nextDrawable) return 6;
        CAMetalLayer *later = [CAMetalLayer layer];
        later.device = nil;
        later.bounds = CGRectMake(0, 0, 12, 5);
        later.contentsScale = 1.5;
        later.framebufferOnly = NO;
        if (later.nextDrawable || later.drawableSize.width || later.drawableSize.height) return 7;
        later.device = device;
        if (!checkLayer(later, 18, 7, 0)) return 8;
        // Return an old drawable after the resized pool has been used.
        // No further acquisition should be needed to release its texture.
        __weak id<MTLTexture> old;
        @autoreleasepool {
            __attribute__((objc_precise_lifetime)) id<CAMetalDrawable> held = later.nextDrawable;
            if (!held) return 9;
            old = held.texture;
            later.drawableSize = CGSizeMake(20, 8);
            if (!later.nextDrawable) return 10;
        }
        if (old || later.drawableSize.width != 20) return 11;
        puts("drawable initialization, explicit resize, isolation and 567 GPU pixels verified");
    }
    return 0;
}
