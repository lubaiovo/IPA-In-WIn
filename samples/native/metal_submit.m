#import <Metal/Metal.h>
#include <stdio.h>

@protocol SubmitSPI
- (BOOL)commitAndWaitUntilSubmitted;
@end

static BOOL submit(id<MTLCommandBuffer> buffer) {
    return [(id<SubmitSPI>)buffer commitAndWaitUntilSubmitted];
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLBuffer> bytes = [device newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> a = [queue commandBuffer], b = [queue commandBuffer], c = [queue commandBuffer];
        if (!queue || !a || !b || !c || !bytes) return 1;
        [a enqueue]; [b enqueue]; [c enqueue];
        unsigned i = 0;
        for (id<MTLCommandBuffer> command in @[a,b,c]) {
            id<MTLBlitCommandEncoder> blit = [command blitCommandEncoder];
            [blit fillBuffer:bytes range:NSMakeRange(i*16,64-i*16) value:0x31+i];
            [blit endEncoding];
            ++i;
        }
        // No prefix, then one committed entry followed by an uncommitted
        // one, then the whole remaining queue.
        if (submit(c) || c.status != MTLCommandBufferStatusCommitted) return 2;
        if (submit(a) || a.status < MTLCommandBufferStatusScheduled ||
            c.status != MTLCommandBufferStatusCommitted) return 3;
        dispatch_semaphore_t leave = dispatch_semaphore_create(0);
        __block BOOL completed = NO;
        [b addCompletedHandler:^(id<MTLCommandBuffer> ignored) {
            dispatch_semaphore_wait(leave,DISPATCH_TIME_FOREVER);
            completed = YES;
        }];
        if (!submit(b) || b.status < MTLCommandBufferStatusScheduled ||
            c.status < MTLCommandBufferStatusScheduled || completed) return 4;
        dispatch_semaphore_signal(leave);
        [b waitUntilCompleted];
        [c waitUntilCompleted];
        if (!completed || c.status != MTLCommandBufferStatusCompleted) return 5;
        for (unsigned j=0; j<64; ++j)
            if (((uint8_t *)bytes.contents)[j] != (j < 16 ? 0x31 : j < 32 ? 0x32 : 0x33)) return 6;
        puts("Metal submit false false true, callback gate and 64 bytes verified");
        return 0;
    }
}
