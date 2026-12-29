// A present that is due later holds up neither the command buffer nor the
// thread: the buffer completes when the GPU is done, the picture appears at its
// time. Pictures of a layer appear in the order of their presents, a drawable
// stays taken until it is shown, and minimum durations do not add up the time
// that threads take to wake.
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <math.h>
#include <stdio.h>

static id<MTLDevice> device;
static id<MTLCommandQueue> queue;

static id<MTLCommandBuffer> draw(id<CAMetalDrawable> drawable) {
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = drawable.texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    [[cb renderCommandEncoderWithDescriptor:pass] endEncoding];
    return cb;
}

int main(void) {
    @autoreleasepool {
        device = MTLCreateSystemDefaultDevice();
        queue = [device newCommandQueue];
        CAMetalLayer *layer = [CAMetalLayer layer];
        layer.device = device;
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer.drawableSize = CGSizeMake(64, 64);

        NSMutableArray<NSNumber *> *order = [NSMutableArray array];
        dispatch_semaphore_t shown = dispatch_semaphore_create(0);
        NSMutableArray<id<CAMetalDrawable>> *drawables = [NSMutableArray array];
        const CFTimeInterval start = CACurrentMediaTime();
        CFTimeInterval completed = 0;
        for (int i = 0; i < 3; ++i) {
            id<CAMetalDrawable> drawable = layer.nextDrawable;
            if (!drawable) return 1;
            [drawables addObject:drawable];
            [drawable addPresentedHandler:^(id<MTLDrawable> d) {
                @synchronized (order) { [order addObject:@(d.presentedTime)]; }
                dispatch_semaphore_signal(shown);
            }];
            id<MTLCommandBuffer> cb = draw(drawable);
            // At once, 0.3 s after it, and at once again, which is after both.
            if (i == 1) [cb presentDrawable:drawable afterMinimumDuration:0.3];
            else [cb presentDrawable:drawable];
            [cb commit];
            [cb waitUntilCompleted];
            completed = CACurrentMediaTime() - start;
        }
        if (completed > 0.2) { printf("the command buffers waited %.3f s for the screen\n", completed); return 2; }
        // The first one is shown and free again. The other two are taken until
        // the second one is due, and so is the fourth.
        id<CAMetalDrawable> fourth = layer.nextDrawable, fifth = layer.nextDrawable;
        const CFTimeInterval waited = CACurrentMediaTime() - start;
        if (!fourth || !fifth || waited < 0.3) { printf("a drawable that waits was handed out after %.3f s\n", waited); return 3; }
        for (int i = 0; i < 3; ++i) if (dispatch_semaphore_wait(shown, dispatch_time(DISPATCH_TIME_NOW, 3*NSEC_PER_SEC))) return 4;
        const CFTimeInterval a = drawables[0].presentedTime, b = drawables[1].presentedTime, c = drawables[2].presentedTime;
        if (b - a < 0.3 - 0.000002 || c < b) { printf("shown at 0, %.4f, %.4f s\n", b - a, c - a); return 5; }
        fourth = fifth = nil;
        [drawables removeAllObjects];

        // A hundred pictures, 1/60 s apart.
        CAMetalLayer *steady = [CAMetalLayer layer];
        steady.device = device;
        steady.pixelFormat = MTLPixelFormatBGRA8Unorm;
        steady.drawableSize = CGSizeMake(64, 64);
        const int count = 101;
        dispatch_group_t all = dispatch_group_create();
        __block CFTimeInterval first = INFINITY, last = 0;
        for (int i = 0; i < count; ++i) @autoreleasepool {
            id<CAMetalDrawable> drawable = steady.nextDrawable;
            if (!drawable) return 6;
            dispatch_group_enter(all);
            [drawable addPresentedHandler:^(id<MTLDrawable> d) {
                @synchronized (order) { first = fmin(first, d.presentedTime); last = fmax(last, d.presentedTime); }
                dispatch_group_leave(all);
            }];
            id<MTLCommandBuffer> cb = draw(drawable);
            [cb presentDrawable:drawable afterMinimumDuration:1.0/60];
            [cb commit];
        }
        if (dispatch_group_wait(all, dispatch_time(DISPATCH_TIME_NOW, 5*NSEC_PER_SEC))) return 7;
        const double each = (last - first) / (count - 1) * 1000;
        printf("completed after %.1f ms, fifth drawable after %.1f ms, %.3f ms between pictures\n", completed*1000, waited*1000, each);
        if (each < 16.6 || each > 16.72) return 8;
        puts("timed presents hold up nothing");
    }
    return 0;
}
