// Verify public MTLDrawable dispatch, scheduled-handler order, lifetime,
// and actual CAMetalLayer presentation independently of any application.
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <stdio.h>
#include <string.h>

@interface GuestDrawable : NSObject <MTLDrawable>
@property(nonatomic) NSUInteger drawableID;
@property(nonatomic) CFTimeInterval presentedTime;
@property(nonatomic,copy) MTLDrawablePresentedHandler observer;
@property(nonatomic) int method, calls;
@end
@implementation GuestDrawable
- (void)record:(int)method time:(CFTimeInterval)time {
    ++_calls;
    _method=method;
    _presentedTime=time;
    if (_observer) _observer(self);
}
- (void)present { [self record:1 time:0]; }
- (void)presentAtTime:(CFTimeInterval)time { [self record:2 time:time]; }
- (void)presentAfterMinimumDuration:(CFTimeInterval)duration { [self record:3 time:duration]; }
- (void)addPresentedHandler:(MTLDrawablePresentedHandler)block { self.observer=block; }
@end

static int custom(id<MTLCommandQueue> queue) {
    for (int method=1;method<=3;++method) @autoreleasepool {
        id<MTLCommandBuffer> cb=[queue commandBuffer];
        GuestDrawable *item=[GuestDrawable new];
        item.drawableID=method;
        __weak GuestDrawable *weak=item;
        __block int seq=0;
        [cb addScheduledHandler:^(id<MTLCommandBuffer> buffer) {
            if (buffer.status==MTLCommandBufferStatusScheduled && weak && weak.calls==0 && seq==0) seq=1;
        }];
        double time=method==1 ? 0 : method==2 ? 42.125 : 0.0625;
        [item addPresentedHandler:^(id<MTLDrawable> drawable) {
            if (seq==1 && drawable==weak && drawable.drawableID==method && drawable.presentedTime==time) seq=2;
        }];
        if (method==1) [cb presentDrawable:item];
        if (method==2) [cb presentDrawable:item atTime:time];
        if (method==3) [cb presentDrawable:item afterMinimumDuration:time];
        [cb addScheduledHandler:^(id<MTLCommandBuffer> buffer) {
            if (buffer.status==MTLCommandBufferStatusScheduled && seq==2 &&
                weak.method==method && weak.calls==1) seq=3;
        }];
        [cb addCompletedHandler:^(id<MTLCommandBuffer> buffer) {
            if (seq==3 && buffer.status==MTLCommandBufferStatusCompleted) seq=4;
        }];
        item=nil;
        if (!weak || seq) return 10;
        [cb commit]; [cb waitUntilCompleted];
        if (seq!=4) { printf("method %d sequence %d\n",method,seq); return 11; }
    }
    puts("three guest drawable selectors and scheduled order verified");
    return 0;
}

static int native_layer(id<MTLDevice> dev,id<MTLCommandQueue> queue,BOOL orderOnly) {
    for (unsigned pass=0;pass<2;++pass) @autoreleasepool {
        CAMetalLayer *layer=[CAMetalLayer layer];
        layer.device=dev;
        layer.drawableSize=CGSizeMake(16,16);
        layer.pixelFormat=MTLPixelFormatBGRA8Unorm;
        for (NSUInteger i=0;i<4;++i) @autoreleasepool {
            id<CAMetalDrawable> drawable=layer.nextDrawable;
            if (!drawable || drawable.layer!=layer || drawable.presentedTime!=0) return 20;
            if (!orderOnly && drawable.drawableID!=i) {
                printf("expected id %lu got %lu\n",(unsigned long)i,(unsigned long)drawable.drawableID);
                return 21;
            }
            if (i==1) continue; // An abandoned drawable still consumes an ID.
            MTLRenderPassDescriptor *p=[MTLRenderPassDescriptor renderPassDescriptor];
            p.colorAttachments[0].texture=drawable.texture;
            p.colorAttachments[0].loadAction=MTLLoadActionClear;
            p.colorAttachments[0].storeAction=MTLStoreActionStore;
            p.colorAttachments[0].clearColor=MTLClearColorMake(i==0,i==2,i==3,1);
            __block int seq=0;
            id<MTLCommandBuffer> cb=[queue commandBuffer];
            [[cb renderCommandEncoderWithDescriptor:p] endEncoding];
            [cb addScheduledHandler:^(id<MTLCommandBuffer> buffer) {
                if (buffer.status==MTLCommandBufferStatusScheduled && !drawable.presentedTime) seq=1;
            }];
            [cb presentDrawable:drawable];
            [cb addScheduledHandler:^(id<MTLCommandBuffer> buffer) {
                if (seq==1 && buffer.status==MTLCommandBufferStatusScheduled && drawable.presentedTime>0) seq=2;
            }];
            [cb commit]; [cb waitUntilCompleted];
            if (seq!=2 || drawable.presentedTime<=0) {printf("layer sequence %d\n",seq);return 22;}
        }
    }
    puts("two layers zero-based IDs, skipped drawable and scheduled presentation verified");
    return 0;
}

int main(int argc,char **argv) {
    @autoreleasepool {
        id<MTLDevice> dev=MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue=[dev newCommandQueue];
        if (!queue) return 1;
        if (argc==2) return native_layer(dev,queue,!strcmp(argv[1],"order"));
        int error=custom(queue);
        return error ? error : native_layer(dev,queue,NO);
    }
}
