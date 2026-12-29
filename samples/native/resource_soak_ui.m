// Detached UIKit hierarchy. Drain both the transaction and the autorelease pool
// between batches, and wait for the GPU before reusing a placement offset.
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <UIKit/UIKit.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

int main(int argc, char **argv) {
    const unsigned batch = argc == 2 && !strcmp(argv[1], "smoke") ? 200 : 2000;
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        UIView *parent = [[UIView alloc] initWithFrame:CGRectMake(0, 0, 64, 64)];
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
            width:8 height:8 mipmapped:NO];
        desc.storageMode = MTLStorageModePrivate;
        desc.usage = MTLTextureUsageRenderTarget;
        MTLHeapDescriptor *hd = [MTLHeapDescriptor new];
        hd.type = MTLHeapTypePlacement;
        hd.storageMode = MTLStorageModePrivate;
        hd.size = [device heapTextureSizeAndAlignWithDescriptor:desc].size;
        if (!parent || !queue || !hd.size) return 1;
        for (unsigned start = 0; start < (batch == 200 ? batch : 20000); start += batch) {
            uint64_t from = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            for (unsigned i = start; i < start + batch; ++i) @autoreleasepool {
                UIView *child = [[UIView alloc] initWithFrame:parent.bounds];
                [parent addSubview:child];
                CAMetalLayer *layer = [CAMetalLayer layer];
                layer.device = device;
                [child.layer addSublayer:layer];
                if (layer.superlayer != child.layer || child.superview != parent) return 2;
                [layer removeFromSuperlayer];
                [child removeFromSuperview];
                id<MTLHeap> heap = [device newHeapWithDescriptor:hd];
                id<MTLTexture> texture = [heap newTextureWithDescriptor:desc offset:0];
                id<MTLBuffer> buffer = [device newBufferWithLength:256 options:MTLResourceStorageModeShared];
                if (!texture || !buffer) return 3;
                MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
                pass.colorAttachments[0].texture = texture;
                pass.colorAttachments[0].loadAction = MTLLoadActionClear;
                pass.colorAttachments[0].storeAction = MTLStoreActionStore;
                pass.colorAttachments[0].clearColor = MTLClearColorMake(i & 1, 0, 0, 1);
                id<MTLCommandBuffer> cmd = [queue commandBuffer];
                [[cmd renderCommandEncoderWithDescriptor:pass] endEncoding];
                id<MTLBlitCommandEncoder> blit = [cmd blitCommandEncoder];
                [blit copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
                    sourceSize:MTLSizeMake(8,8,1) toBuffer:buffer destinationOffset:0
                    destinationBytesPerRow:32 destinationBytesPerImage:256];
                [blit endEncoding];
                [cmd commit];
                [cmd waitUntilCompleted];
                const uint8_t *p = buffer.contents;
                if (cmd.status != MTLCommandBufferStatusCompleted || !p || p[0] != (i & 1 ? 255 : 0) || p[255] != 255) return 4;
                if (i % 100 == 99) [CATransaction flush];
            }
            printf("soak ui %u us=%.3f ppid=%d\n", start + batch,
                   (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - from) / (1000.0 * batch), getppid());
            fflush(stdout);
        }
    }
    return 0;
}
