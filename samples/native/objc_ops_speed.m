// How long the common operations of Objective-C code take when translated: message sends to one and to many
// targets, calls through pointers, reference counts, allocation, fresh pages, locks, system calls and a round trip
// to another thread. Prints nanoseconds for each; compare with a device, where a message send takes one or two.
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dispatch/dispatch.h>
#include <mach/mach_time.h>
#include <malloc/malloc.h>
#include <os/lock.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static double seconds(void) { return (double)clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9; }
static volatile long sink;
#define TARGETS 64
#define F(n) __attribute__((noinline)) static long f##n(long x) { return x + n; } \
             static long m##n(id self, SEL _cmd) { return n; }
#define F8(a) F(a##0) F(a##1) F(a##2) F(a##3) F(a##4) F(a##5) F(a##6) F(a##7)
F8(0) F8(1) F8(2) F8(3) F8(4) F8(5) F8(6) F8(7)
#define P8(a) f##a##0, f##a##1, f##a##2, f##a##3, f##a##4, f##a##5, f##a##6, f##a##7
static long (*const functions[TARGETS])(long) = {P8(0), P8(1), P8(2), P8(3), P8(4), P8(5), P8(6), P8(7)};
#define M8(a) (IMP)m##a##0, (IMP)m##a##1, (IMP)m##a##2, (IMP)m##a##3, (IMP)m##a##4, (IMP)m##a##5, (IMP)m##a##6, (IMP)m##a##7
static const IMP methods[TARGETS] = {M8(0), M8(1), M8(2), M8(3), M8(4), M8(5), M8(6), M8(7)};

@interface Plain : NSObject
- (long)value;
@end
@implementation Plain
- (long)value { return 1; }
@end

#define MEASURE(name, count, ...) do { \
    const double start = seconds(); \
    for (long i = 0; i < (count); ++i) { __VA_ARGS__; } \
    const double each = (seconds() - start) * 1e9 / (double)(count); \
    printf("%-34s %9.1f ns\n", name, each); \
} while (0)

int main(void) {
    @autoreleasepool {
        id objects[TARGETS];
        SEL value = @selector(value);
        for (int i = 0; i < TARGETS; ++i) {
            char name[32];
            snprintf(name, sizeof name, "Speed%d", i);
            Class made = objc_allocateClassPair([NSObject class], name, 0);
            class_addMethod(made, value, methods[i], "q@:");
            objc_registerClassPair(made);
            objects[i] = [made new];
        }
        Plain *plain = [Plain new];
        long (*volatile one)(long) = f00;
        long total = 0;
        unsigned order = 12345;
#define NEXT (order = order * 1103515245u + 12345u, (order >> 16) & (TARGETS - 1))

        MEASURE("call, direct", 20000000, total += f00(i));
        MEASURE("call through pointer, one target", 20000000, total += one(i));
        MEASURE("call through pointer, 64 targets", 20000000, total += functions[NEXT](i));
        MEASURE("message, one target", 20000000, total += [plain value]);
        MEASURE("message, 64 classes", 20000000, total += ((long (*)(id, SEL))objc_msgSend)(objects[NEXT], value));
        MEASURE("retain and release", 10000000, [plain retain]; [plain release]);
        MEASURE("alloc, init, release", 2000000, [[[NSObject alloc] init] release]);
        MEASURE("autorelease in a pool", 2000000, @autoreleasepool { [[[NSObject alloc] init] autorelease]; });
        MEASURE("malloc and free, 48 bytes", 5000000, void *p = malloc(48); *(volatile char *)p = 1; free(p));
        MEASURE("malloc and free, 32 KiB written", 100000, char *p = malloc(32 << 10); memset(p, 1, 32 << 10); free(p));
        MEASURE("malloc and free, 2 MiB written", 2000, char *p = malloc(2 << 20); memset(p, 1, 2 << 20); free(p));
        MEASURE("calloc and free, 256 KiB read", 20000, char *p = calloc(1, 256 << 10); for (int k = 0; k < 256 << 10; k += 4096) total += p[k]; free(p));
        MEASURE("mmap, touch, munmap, 1 MiB", 2000, char *p = mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
                for (int k = 0; k < 1 << 20; k += 4096) p[k] = 1; munmap(p, 1 << 20));
        MEASURE("class_copyMethodList, NSString", 20000, unsigned n = 0; Method *list = class_copyMethodList([NSString class], &n); total += n; free(list));
        {
            unsigned n = 0; Method *list = class_copyMethodList([NSString class], &n); free(list);
            printf("  (NSString has %u methods)\n", n);
        }
        MEASURE("stringWithFormat", 500000, @autoreleasepool { total += [NSString stringWithFormat:@"%ld-%@", i, @"x"].length; });
        NSMutableDictionary *table = [NSMutableDictionary new];
        NSMutableArray *keys = [NSMutableArray new];
        for (int i = 0; i < 1000; ++i) { [keys addObject:[NSString stringWithFormat:@"key%d", i]]; table[keys[i]] = @(i); }
        MEASURE("dictionary lookup", 5000000, total += [table[keys[i % 1000]] longValue]);
        static os_unfair_lock unfair = OS_UNFAIR_LOCK_INIT;
        MEASURE("os_unfair_lock", 20000000, os_unfair_lock_lock(&unfair); os_unfair_lock_unlock(&unfair));
        static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
        MEASURE("pthread_mutex", 20000000, pthread_mutex_lock(&mutex); pthread_mutex_unlock(&mutex));
        static pthread_key_t key;
        pthread_key_create(&key, NULL);
        MEASURE("pthread_getspecific", 20000000, total += (long)pthread_getspecific(key));
        MEASURE("mach_absolute_time", 5000000, total += (long)mach_absolute_time());
        MEASURE("getpid, a system call", 2000000, total += getpid());
        MEASURE("gettimeofday", 2000000, struct timeval tv; gettimeofday(&tv, NULL); total += tv.tv_usec);
        dispatch_queue_t queue = dispatch_queue_create("speed", DISPATCH_QUEUE_SERIAL);
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        MEASURE("block to a queue and back", 20000, dispatch_async(queue, ^{ dispatch_semaphore_signal(done); });
                dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER));
        MEASURE("dispatch_sync, empty", 2000000, dispatch_sync(queue, ^{ sink = i; }));
        static char from[1 << 16], to[1 << 16];
        MEASURE("memcpy, 64 KiB", 200000, memcpy(to, from, sizeof to); from[i & 0xffff] = (char)i);
        MEASURE("bzero, 64 KiB", 200000, bzero(to, sizeof to); total += to[i & 0xffff]);
        sink = total;
    }
    return 0;
}
