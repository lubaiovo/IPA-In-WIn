// Each named request owns its deadline. Only the main thread touches the result tables.
// Record the caller's actual thread and timestamp before hopping back to that thread.
#import <Foundation/Foundation.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

static NSMutableDictionary<NSString *, NSNumber *> *starts;
static NSMutableSet *done;
static NSArray *selected;
static double now(void) { return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 1e6; }
static NSString *errorText(NSError *error) {
    if (!error) return @"ok";
    NSError *inner = error.userInfo[NSUnderlyingErrorKey];
    NSString *text = [NSString stringWithFormat:@"%@/%ld", error.domain, (long)error.code];
    return inner ? [text stringByAppendingFormat:@" (%@/%ld)", inner.domain, (long)inner.code] : text;
}
#define fmt(...) [NSString stringWithFormat:__VA_ARGS__]
static void answer(NSString *name, NSString *result) {
    double timestamp = now();
    uint64_t tid = 0;
    pthread_threadid_np(NULL, &tid);
    BOOL main = NSThread.isMainThread;
    dispatch_block_t record = ^{
        if (!starts[name]) return;
        printf("thread %s %s/%llu\n", name.UTF8String, main ? "main" : "worker", tid);
        printf("reply %s %.1f %s%s\n", name.UTF8String, timestamp - starts[name].doubleValue,
               result.UTF8String, [done containsObject:name] ? " again" : "");
        [done addObject:name];
    };
    if (main) record();
    else dispatch_async(dispatch_get_main_queue(), record);
}

static void ask(NSString *name, dispatch_block_t request) {
    if (![selected containsObject:name]) return;
    printf("begin %s\n", name.UTF8String);
    // A run-loop timeout alone cannot catch a synchronous IPC that never returns.
    __block atomic_int phase = 0;
    double start = now();
    starts[name] = @(start);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 6 * NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
        int current = atomic_load(&phase);
        if (current == 2) return;
        if (current == 1) {
            // Give the main loop one poll to report a missing callback and move on.
            usleep(30000);
            if (atomic_load(&phase) == 2) return;
        }
        printf("blocked %s %.1f %s\n", name.UTF8String, now() - start, current ? "runloop" : "sync");
        _exit(3);
    });
    @try {
        request();
    } @catch (NSException *e) {
        answer(name, fmt(@"exception %@ %@", e.name, e.reason));
    }
    printf("sync %s %.1f\n", name.UTF8String, now() - start);
    atomic_store(&phase, 1);
    while (![done containsObject:name] && now() - start < 6000)
        [NSRunLoop.mainRunLoop runMode:NSDefaultRunLoopMode beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.01]];
    atomic_store(&phase, 2);
    if (![done containsObject:name]) printf("timeout %s %.1f\n", name.UTF8String, now() - start);
}
