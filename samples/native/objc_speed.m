// Warm Objective-C runtime paths. Build without ARC and link Foundation and libobjc.
#import <Foundation/Foundation.h>
#include <stdio.h>
#include <time.h>

@interface SpeedReceiver : NSObject
- (void)ping;
@end
@implementation SpeedReceiver
- (void)ping {}
@end

extern id objc_retain(id);
extern void objc_release(id);
extern id round_trip(id);

// Keep the return addresses exactly four bytes apart, as required by claim.
__asm__(".p2align 2\n"
        "_round_trip:\n"
        "stp x29, x30, [sp, #-16]!\n"
        "mov x29, sp\n"
        "bl _objc_autoreleaseReturnValue\n"
        "bl _objc_claimAutoreleasedReturnValue\n"
        "ldp x29, x30, [sp], #16\n"
        "ret\n");

static __attribute__((noinline)) void send_messages(SpeedReceiver *object, int n) {
    for (int i = 0; i < n; ++i) [object ping];
}

static __attribute__((noinline)) void change_count(SpeedReceiver *object, int n) {
    for (int i = 0; i < n; ++i) objc_release(objc_retain(object));
}

static __attribute__((noinline)) void hand_off(SpeedReceiver *object, int n) {
    for (int i = 0; i < n; ++i) {
        if (round_trip(object) != object) abort();
    }
}

int main(void) {
    @autoreleasepool {
        SpeedReceiver *object = [SpeedReceiver new];
        const struct {
            const char *name;
            void (*loop)(SpeedReceiver *, int);
        } cases[] = {{"send", send_messages}, {"pair", change_count}, {"claim", hand_off}};
        const int n = 1000000;
        for (int i = 0; i < 3; ++i) {
            cases[i].loop(object, 10000);
            for (int round = 0; round < 5; ++round) {
                uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                cases[i].loop(object, n);
                uint64_t elapsed = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - start;
                printf("%s %.3f ns\n", cases[i].name, (double)elapsed / n);
            }
            if ([object retainCount] != 1) return 1;
        }
        [object release];
    }
    return 0;
}
