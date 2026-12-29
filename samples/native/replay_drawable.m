// Run the actual window thread with an exhausted pool. No GPU, timeouts
// or guessed rendering cost are needed to keep it full.
#include "../../native/guest/shim/WindowRenderer.m"
#include <unistd.h>

static _Atomic unsigned checks;
static void (*returned)(void);
static dispatch_semaphore_t checked;

BOOL ipa_replay_drawable_free(CAMetalLayer *layer, void (*wake)(void)) {
    const unsigned count = atomic_fetch_add(&checks,1) + 1;
    // A retire can also happen before the worker retakes frameLock.
    if (count == 2 && wake) wake();
    else {
        returned = wake;
        dispatch_semaphore_signal(checked);
    }
    return NO;
}
BOOL ipa_drawable_free(CAMetalLayer *layer, CFTimeInterval wait) {
    return ipa_replay_drawable_free(layer,NULL);
}
void ipa_present_ahead(CAMetalLayer *layer) {}
unsigned ipa_slots_count(void) { return 0; }
CFTimeInterval ipa_main_step(void) { return 0; }
void ipa_windows_drawn(BOOL drawn, CFTimeInterval next, CFTimeInterval start, CFTimeInterval cost) { abort(); }
void ipa_windows_ready(void) { abort(); }
void ipa_windows_retry(void) { abort(); }

static void waitForCheck(void) {
    if (dispatch_semaphore_wait(checked,dispatch_time(DISPATCH_TIME_NOW,2*NSEC_PER_SEC))) abort();
}

int main(void) {
    @autoreleasepool {
        CFRunLoopGetMain();
        checked = dispatch_semaphore_create(0);
        frameLock = [NSCondition new];
        separateClock = frameReplays = YES;
        animationDue = 0;
        frameInterval = .0125;
        checkAt = CACurrentMediaTime();
        pthread_t thread;
        if (pthread_create(&thread,NULL,drawFrames,NULL)) abort();
        waitForCheck();
        usleep(400000);
        const unsigned full = atomic_load(&checks);
        fprintf(stderr,"replay full=%u\n",full);
        if (full != 1 || !returned) return 1;
        returned();
        waitForCheck();
        usleep(50000);
        BOOL taken;
        if (!ipa_windows_settle(&taken) || taken) return 2;
        returned(); // a callback that outlives its tree
        usleep(50000);
        fprintf(stderr,"replay checks=%u\n",atomic_load(&checks));
        return atomic_load(&checks) == 3 ? 0 : 3;
    }
}
