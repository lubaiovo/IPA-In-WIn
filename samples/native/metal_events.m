// MTLEvent / MTLSharedEvent：事件值、监听器、CPU 与 GPU 互等、同一个命令缓冲里的先后。
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <mach/mach.h>
#include <stdio.h>
#include <unistd.h>

@interface NSObject (EventSPI)
- (id)newSharedEventWithOptions:(NSInteger)options;
- (id)newSharedEventWithMachPort:(mach_port_t)port;
- (mach_port_t)eventPort;
- (BOOL)waitUntilSignaledValue:(uint64_t)value timeoutMS:(uint64_t)milliseconds;
@end

static int failures;
static void check(BOOL ok, const char *what) {
    printf("%s %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) ++failures;
}
static id<MTLBuffer> word(id<MTLDevice> device, uint32_t value) {
    id<MTLBuffer> b = [device newBufferWithLength:4096 options:MTLResourceStorageModeShared];
    *(uint32_t *)b.contents = value;
    return b;
}
static void copy(id<MTLCommandBuffer> cb, id<MTLBuffer> from, id<MTLBuffer> to) {
    id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
    [e copyFromBuffer:from sourceOffset:0 toBuffer:to destinationOffset:0 size:4096];
    [e endEncoding];
}
static BOOL after(dispatch_semaphore_t s, double seconds) {
    return !dispatch_semaphore_wait(s, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(seconds * NSEC_PER_SEC)));
}

int main(void) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IONBF, 0);
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> a = [device newCommandQueue], b = [device newCommandQueue];

        // 值只升不降；可回退的事件例外。
        id<MTLSharedEvent> e = [device newSharedEvent];
        check(e.signaledValue == 0, "new event is 0");
        e.signaledValue = 5;
        e.signaledValue = 3;
        check(e.signaledValue == 5, "value does not go down");
        id<MTLSharedEvent> r = [(id)device newSharedEventWithOptions:1];
        r.signaledValue = 5;
        r.signaledValue = 3;
        check(r.signaledValue == 3, "rollback event goes down");
        check([(id)device newSharedEventWithOptions:4] == nil, "unknown options fail");
        check([(id)e waitUntilSignaledValue:5 timeoutMS:0], "wait for a value reached");
        CFAbsoluteTime t = CFAbsoluteTimeGetCurrent();
        const BOOL timed = ![(id)e waitUntilSignaledValue:6 timeoutMS:200];
        t = CFAbsoluteTimeGetCurrent() - t;
        check(timed && t > 0.18 && t < 2, "wait times out");

        // 句柄和端口指向同一个事件。
        id<MTLSharedEvent> h = [device newSharedEventWithHandle:[e newSharedEventHandle]];
        id<MTLSharedEvent> p = [(id)device newSharedEventWithMachPort:[(id)e eventPort]];
        h.signaledValue = 7;
        check(e.signaledValue == 7 && p.signaledValue == 7 && h != e, "handle and port share the value");

        // 监听器：到值才来、值是要求的那个、顺序按登记；已到的立刻来。
        dispatch_queue_t q = dispatch_queue_create("events", DISPATCH_QUEUE_SERIAL);
        MTLSharedEventListener *listener = [[MTLSharedEventListener alloc] initWithDispatchQueue:q];
        NSMutableArray *seen = [NSMutableArray new];
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        void (^note)(id<MTLSharedEvent>, uint64_t) = ^(id<MTLSharedEvent> event, uint64_t value) {
            dispatch_assert_queue(q);
            [seen addObject:event == e ? @(value) : @(-1)];
            dispatch_semaphore_signal(done);
        };
        [e notifyListener:listener atValue:10 block:note];
        [e notifyListener:listener atValue:9 block:note];
        [e notifyListener:listener atValue:20 block:note];
        [e notifyListener:listener atValue:7 block:note];
        check(after(done, 5) && [seen isEqual:@[@7]], "listener hears a value reached at once");
        e.signaledValue = 12;
        check(after(done, 5) && after(done, 5) && [seen isEqual:(@[@7, @10, @9])], "listener hears each value once, in order");
        check(!after(done, 0.2), "listener does not hear early");

        // 线程等另一个线程发的值。
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 50 * NSEC_PER_MSEC), dispatch_get_global_queue(0, 0), ^{ e.signaledValue = 15; });
        check([(id)e waitUntilSignaledValue:15 timeoutMS:5000] && e.signaledValue == 15, "wait wakes for another thread");

        // GPU 等 CPU：命令在 commit 之后、发信号之前写入的数据上执行；waitUntilScheduled 不受影响。
        id<MTLBuffer> from = word(device, 1), to = word(device, 0);
        id<MTLCommandBuffer> cb = [a commandBuffer];
        [cb pushDebugGroup:@"outer"];
        [cb encodeWaitForEvent:e value:16];
        copy(cb, from, to);
        [cb encodeSignalEvent:e value:17];
        [cb popDebugGroup];
        [cb commit];
        [cb waitUntilScheduled];
        usleep(50000);
        check(*(uint32_t *)to.contents == 0 && e.signaledValue == 15 && cb.status == MTLCommandBufferStatusScheduled, "GPU waits for the CPU");
        *(uint32_t *)from.contents = 42;
        e.signaledValue = 16;
        check([(id)e waitUntilSignaledValue:17 timeoutMS:5000] && *(uint32_t *)to.contents == 42, "GPU signal follows its work");
        [cb waitUntilCompleted];
        check(cb.status == MTLCommandBufferStatusCompleted && cb.GPUEndTime >= cb.GPUStartTime, "buffer completes");

        // 两个队列互等，来回 50 次。
        id<MTLEvent> between = [device newEvent];
        id<MTLBuffer> x = word(device, 7), y = word(device, 0), z = word(device, 0);
        t = CFAbsoluteTimeGetCurrent();
        id<MTLCommandBuffer> last = nil;
        for (uint64_t k = 0; k < 50; ++k) {
            id<MTLCommandBuffer> second = [b commandBuffer]; // 先提交等的那边
            [second encodeWaitForEvent:between value:2 * k + 1];
            copy(second, y, z);
            [second encodeSignalEvent:between value:2 * k + 2];
            [second commit];
            id<MTLCommandBuffer> first = [a commandBuffer];
            if (k) [first encodeWaitForEvent:between value:2 * k];
            copy(first, x, y);
            [first encodeSignalEvent:between value:2 * k + 1];
            [first commit];
            last = second;
        }
        [last waitUntilCompleted];
        t = CFAbsoluteTimeGetCurrent() - t;
        check(*(uint32_t *)z.contents == 7, "two queues take turns");
        printf("turns %.1f us each\n", t / 100 * 1e6);

        // 同一队列：信号在自己之后被等，不停住；只有信号的缓冲跟在之前的工作后面。
        id<MTLEvent> same = [device newEvent];
        id<MTLBuffer> one = word(device, 3), two = word(device, 0);
        cb = [a commandBuffer];
        copy(cb, one, two);
        [cb encodeSignalEvent:same value:1];
        [cb encodeWaitForEvent:same value:1];
        [cb commit];
        id<MTLCommandBuffer> only = [a commandBuffer];
        [only encodeWaitForEvent:same value:1];
        [only encodeSignalEvent:e value:18];
        [only commit];
        check([(id)e waitUntilSignaledValue:18 timeoutMS:5000] && *(uint32_t *)two.contents == 3, "signal alone follows earlier buffers");

        // 完成回调里等本队列后面缓冲发的信号：不能互相卡住。
        dispatch_semaphore_t heard = dispatch_semaphore_create(0);
        cb = [a commandBuffer];
        [cb addCompletedHandler:^(id<MTLCommandBuffer> c) {
            if ([(id)e waitUntilSignaledValue:19 timeoutMS:5000]) dispatch_semaphore_signal(heard);
        }];
        [cb commit];
        only = [a commandBuffer];
        [only encodeSignalEvent:e value:19];
        [only commit];
        check(after(heard, 6), "a completion handler can wait for a later signal");

        // 缓冲完成时它发的信号已经到了。
        id<MTLSharedEvent> told = [device newSharedEvent];
        unsigned late = 0;
        for (uint64_t k = 1; k <= 500; ++k) @autoreleasepool {
            cb = [a commandBuffer];
            copy(cb, one, two);
            [cb encodeSignalEvent:told value:k];
            [cb commit];
            [cb waitUntilCompleted];
            late += told.signaledValue != k;
        }
        printf("late signals %u of 500\n", late);
        check(!late, "a completed buffer has signaled");

        // 用完就放，反复创建不耗尽。
        BOOL made = YES;
        for (int k = 0; k < 20000 && made; ++k) @autoreleasepool {
            id<MTLSharedEvent> v = [device newSharedEvent];
            made = v && v.signaledValue == 0;
            v.signaledValue = 1;
        }
        check(made, "20000 events one after another");
        printf("metal events %s\n", failures ? "FAILED" : "passed");
        return failures ? 1 : 0;
    }
}
