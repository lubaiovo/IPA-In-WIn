// A picture that one queue draws into an IOSurface and another queue shows. The client commits the drawing, hands the
// surface on and the second queue reads it at once, without waiting for the first: the players that draw their own
// video surfaces do that. The reader must see the drawing that was committed before it, not what the surface held.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#import <Metal/Metal.h>
#include <stdio.h>

enum { kSide = 512, kSurfaces = 4, kFrames = 120 };

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> player = [device newCommandQueue], window = [device newCommandQueue];
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:kSide height:kSide mipmapped:NO];
        desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> drawn[kSurfaces], shown[kSurfaces];
        for (int i = 0; i < kSurfaces; ++i) {
            IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth:@(kSide), (id)kIOSurfaceHeight:@(kSide),
                (id)kIOSurfaceBytesPerElement:@4, (id)kIOSurfacePixelFormat:@((unsigned)'BGRA')});
            drawn[i] = [device newTextureWithDescriptor:desc iosurface:surface plane:0];
            shown[i] = [device newTextureWithDescriptor:desc iosurface:surface plane:0];
            CFRelease(surface);
        }
        id<MTLBuffer> pixels = [device newBufferWithLength:kSide * kSide * 4 options:MTLResourceStorageModeShared];
        int stale = 0, first = -1;
        for (int frame = 0; frame < kFrames; ++frame) @autoreleasepool {
            const int at = frame % kSurfaces, value = frame + 1;
            id<MTLCommandBuffer> draw = [player commandBuffer];
            MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = drawn[at];
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            pass.colorAttachments[0].clearColor = MTLClearColorMake(value / 255.0, value / 255.0, value / 255.0, 1);
            [[draw renderCommandEncoderWithDescriptor:pass] endEncoding];
            [draw commit];
            id<MTLCommandBuffer> show = [window commandBuffer];
            id<MTLBlitCommandEncoder> blit = [show blitCommandEncoder];
            [blit copyFromTexture:shown[at] sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(kSide, kSide, 1)
                         toBuffer:pixels destinationOffset:0 destinationBytesPerRow:kSide * 4 destinationBytesPerImage:kSide * kSide * 4];
            [blit endEncoding];
            [show commit];
            [show waitUntilCompleted];
            const uint8_t *bytes = pixels.contents;
            if (bytes[0] != value || bytes[kSide * kSide * 4 - 4] != value) { ++stale; if (first < 0) first = frame; }
        }
        // A drawing that waits for an event which comes only after the reader must not stop the reader.
        id<MTLSharedEvent> event = [device newSharedEvent];
        id<MTLCommandBuffer> held = [player commandBuffer];
        [held encodeWaitForEvent:event value:1];
        id<MTLBlitCommandEncoder> copy = [held blitCommandEncoder];
        [copy copyFromTexture:drawn[1] sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(kSide, kSide, 1)
                    toTexture:drawn[0] destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [copy endEncoding];
        [held commit];
        id<MTLCommandBuffer> reader = [window commandBuffer];
        id<MTLBlitCommandEncoder> blit = [reader blitCommandEncoder];
        [blit copyFromTexture:shown[0] sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(kSide, kSide, 1)
                     toBuffer:pixels destinationOffset:0 destinationBytesPerRow:kSide * 4 destinationBytesPerImage:kSide * kSide * 4];
        [blit endEncoding];
        [reader encodeSignalEvent:event value:1];
        [reader commit];
        [reader waitUntilCompleted];
        [held waitUntilCompleted];
        if (stale) { printf("surface committed FAILED: %d of %d readers saw an older drawing, first %d\n", stale, kFrames, first); return 1; }
        printf("surface committed passed\n");
    }
    return 0;
}
