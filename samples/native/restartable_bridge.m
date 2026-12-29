// task_restartable_ranges_synchronize while another thread fetches touches from the host.
// libobjc synchronizes its method-cache readers this way; it is the only caller, under a lock
// of its own, and aborts if another one is under way. So flush its caches. The other thread is inside a host
// call that needs the Mach IPC lock: the waiter must not hold that lock (xnu-10002.81.5
// osfmk/kern/restartable.c thread_rr_wait_if_needed drops the task lock to wait).
// The same holds for a thread that is suspended, or whose registers are read, there:
// monitors inside Apps sample their main thread this way.
#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>
#import <mach/mach.h>
#import <pthread.h>
#import <stdatomic.h>
extern void _objc_flush_caches(Class cls); // nil: every class, then collect the old caches
static uint64_t bridge(uint64_t op, uint64_t a, uint64_t b) {
    register uint64_t x0 __asm__("x0") = a, x1 __asm__("x1") = b, x2 __asm__("x2") = 0, x16 __asm__("x16") = op;
    __asm__ volatile("svc #0x1338" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x16) : "memory", "cc");
    return x0;
}
static atomic_bool done;
static atomic_ulong fetched;
static _Atomic mach_port_t target;
@interface Delegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation Delegate
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    [self.window makeKeyAndVisible];
    for (int i = 0; i < 3; ++i)
        [NSThread detachNewThreadWithBlock:^{
            atomic_store(&target, pthread_mach_thread_np(pthread_self()));
            uint8_t event[32] __attribute__((aligned(16)));
            while (!atomic_load(&done)) { bridge(9, (uint64_t)event, sizeof event); atomic_fetch_add(&fetched, 1); }
        }];
    [NSThread detachNewThreadWithBlock:^{
        while (atomic_load(&fetched) < 100) usleep(100);
        int flushes = 0;
        for (const CFTimeInterval end = CACurrentMediaTime() + 2; CACurrentMediaTime() < end; ++flushes) _objc_flush_caches(Nil);
        kern_return_t stopped = KERN_SUCCESS;
        for (int i = 0; i < 5000; ++i) {
            arm_thread_state64_t state; mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
            const mach_port_t thread = atomic_load(&target);
            kern_return_t result = thread_suspend(thread);
            if (result == KERN_SUCCESS) result = thread_get_state(thread, ARM_THREAD_STATE64, (thread_state_t)&state, &count);
            if (result == KERN_SUCCESS) result = thread_resume(thread);
            if (result == KERN_SUCCESS) result = thread_get_state(thread, ARM_THREAD_STATE64, (thread_state_t)&state, &count);
            if (result != KERN_SUCCESS) stopped = result;
        }
        atomic_store(&done, true);
        printf("PASS restartable synchronize flushes=%d suspend result=%d fetched=%lu\n", flushes, stopped, atomic_load(&fetched));
        fflush(stdout);
    }];
    return YES;
}
@end
int main(int argc, char **argv) { @autoreleasepool { return UIApplicationMain(argc, argv, nil, @"Delegate"); } }
