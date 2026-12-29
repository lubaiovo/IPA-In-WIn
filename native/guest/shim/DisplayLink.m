// Public CADisplayLink.h: one run loop, multiple modes, retained while
// registered. The virtual screen's refresh clock is phased to Mach time.
// Keep QuartzCore's original link object, frame-rate preferences and target
// validation. Supply the refresh source normally registered by CARenderServer.
#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <math.h>
#include <pthread.h>
#include "display_config.h"

extern uint64_t ipa_bridge(uint64_t, uint64_t, uint64_t, uint64_t);
static const char stateKey;
static BOOL unlockFrameRate; // the user's setting: run at the screen's rate whatever rate the app asks for
static double screenRefresh;

// Minimum presentation intervals follow the same setting.
CFTimeInterval ipa_frame_duration(CFTimeInterval requested) {
    return unlockFrameRate && screenRefresh > 0 ? fmin(requested, 1.0 / screenRefresh) : requested;
}
// The refresh that a display link of the main thread was last told of: the windows' own step belongs to it.
static CFTimeInterval mainStep;
CFTimeInterval ipa_main_step(void) { return mainStep; }
static IMP createLink;
static IMP createDisplayLink;

@interface IPALinkState : NSObject {
@public
    // The timer takes its snapshot under the state lock. Keep the
    // per-tick fields here, off QuartzCore's original link object.
    __strong id _target;
    SEL _action;
    double _timestamp, _next;
}
@property(nonatomic, strong) id target;
@property(nonatomic) SEL action;
@property(nonatomic, strong) NSRunLoop *loop;
@property(nonatomic, strong) NSMutableSet<NSString *> *modes;
@property(nonatomic, strong) NSTimer *timer;
@property(nonatomic, strong) CADisplayLink *registeredLink;
@property(nonatomic) double refresh;
@property(nonatomic) BOOL paused, invalidated;
@end
@implementation IPALinkState
@synthesize target = _target, action = _action;
@end

@interface IPAVirtualDisplayLink : CADisplayLink
@end

@implementation IPAVirtualDisplayLink
- (IPALinkState *)ipaState { return objc_getAssociatedObject(self, &stateKey); }
- (void)ipaArm:(IPALinkState *)state {
    __attribute__((objc_precise_lifetime)) CADisplayLink *keepAlive = self;
    [state.timer invalidate];
    state.timer = nil;
    if (state.invalidated || !state.target || state.paused || !state.modes.count) return;
    double requested = 0;
    if ([self respondsToSelector:@selector(preferredFrameRateRange)]) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunguarded-availability-new"
        CAFrameRateRange range = super.preferredFrameRateRange;
#pragma clang diagnostic pop
        requested = range.preferred > 0 ? range.preferred : range.maximum;
    }
    if (requested <= 0) requested = super.preferredFramesPerSecond;
    if (requested <= 0) requested = state.refresh;
    if (unlockFrameRate) requested = state.refresh;
    double stride = fmax(1, round(state.refresh / requested));
    double interval = stride / state.refresh;
    __block BOOL catchUp = NO;
    double now = CACurrentMediaTime();
    double first = (floor(now / interval) + 1) * interval;
    NSTimer *timer = [NSTimer timerWithTimeInterval:interval repeats:YES block:^(NSTimer *fired) {
        id target;
        SEL action;
        double time;
        @synchronized (state) {
            if (state.invalidated || state.timer != fired || state.paused) return;
            double now = CACurrentMediaTime();
            time = unlockFrameRate ? now : floor(now / interval) * interval;
            if (time <= state->_timestamp) return;
            state->_timestamp = time;
            state->_next = time + interval;
            target = state->_target;
            action = state->_action;
        }
        if (pthread_main_np()) mainStep = time;
        // CADisplayLink.h delivers a selector to its target. Objective-C
        // dispatch also resolves a proxy's actual receiver for the message.
        ((void (*)(id, SEL, CADisplayLink *))objc_msgSend)(target, action, self);
        // Like an adaptive refresh screen: a frame that took longer than one
        // refresh is followed at once, without waiting for the next tick.
        // At a fixed rate the same holds for a tick that passed during the call:
        // CA::Display::DisplayLink gets its ticks as messages of a run loop port
        // (_CADisplayTimer, 0x18942240c), and one that waits there comes next. A
        // repeating NSTimer would skip it, and the picture after it as well.
        double late = CACurrentMediaTime();
        // After firing immediately, restore the original phase too. Otherwise
        // the repeating timer keeps the lateness of that one call indefinitely.
        const BOOL missed = !unlockFrameRate && floor(late / interval) * interval > time;
        if (unlockFrameRate || missed || catchUp) @synchronized (state) {
            catchUp = missed;
            if (state.timer == fired) fired.fireDate = [NSDate dateWithTimeIntervalSinceNow:
                fmax(0, state->_timestamp + interval - late)];
        }
    }];
    timer.fireDate = [NSDate dateWithTimeIntervalSinceNow:fmax(0, first - now)];
    state.timer = timer;
    for (NSString *mode in state.modes) [state.loop addTimer:timer forMode:mode];
}
- (void)addToRunLoop:(NSRunLoop *)runloop forMode:(NSRunLoopMode)mode {
    IPALinkState *s = self.ipaState;
    @synchronized (s) {
        if (s.invalidated || !s.target || !runloop || !mode || [s.modes containsObject:mode]) return;
        if (s.loop && runloop != s.loop)
            [NSException raise:NSInvalidArgumentException format:@"CADisplayLink already has a run loop"];
        s.loop = runloop;
        s.registeredLink = self;
        [s.modes addObject:mode];
        if (s.timer) [runloop addTimer:s.timer forMode:mode];
        else [self ipaArm:s];
    }
}
- (void)removeFromRunLoop:(NSRunLoop *)runloop forMode:(NSRunLoopMode)mode {
    // CADisplayLink.h: removing the last mode releases the registration's
    // reference. ARC's precise lifetime keeps the receiver alive to return.
    __attribute__((objc_precise_lifetime)) CADisplayLink *keepAlive = self;
    IPALinkState *s = self.ipaState;
    @synchronized (s) {
        if (runloop != s.loop || ![s.modes containsObject:mode]) return;
        [s.modes removeObject:mode];
        [self ipaArm:s];
        if (!s.modes.count) { s.loop = nil; s.registeredLink = nil; }
    }
}
- (void)invalidate {
    // The timer block and registeredLink may hold the last references. An
    // ordinary strong local can be released early by ARC; precise lifetime
    // keeps QuartzCore's original object alive through its own cleanup.
    __attribute__((objc_precise_lifetime)) CADisplayLink *keepAlive = self;
    __attribute__((objc_precise_lifetime)) id retiredTarget;
    IPALinkState *s = self.ipaState;
    @synchronized (s) {
        if (s.invalidated) return;
        s.invalidated = YES;
        // 21D61 CA::Display::DisplayLinkItem::invalidate 0x1894db954 drops the
        // target only while the link is attached to a run loop's display link;
        // a link in no mode keeps it until the link itself is destroyed.
        if (s.loop) {
            retiredTarget = s.target;
            s.target = nil;
        }
        [s.timer invalidate];
        s.timer = nil;
        s.loop = nil;
        [s.modes removeAllObjects];
        s.registeredLink = nil;
    }
    // Retain the original system cleanup, outside the state lock. The target
    // remains alive through it; its eventual deallocation can safely reenter.
    [super invalidate];
}
- (CFTimeInterval)timestamp { IPALinkState *s=self.ipaState; @synchronized (s) { return s ? s->_timestamp : 0; } }
- (CFTimeInterval)targetTimestamp { IPALinkState *s=self.ipaState; @synchronized (s) { return s ? s->_next : 0; } }
- (CFTimeInterval)duration { return 1.0 / self.ipaState.refresh; }
- (BOOL)isPaused { IPALinkState *s=self.ipaState; @synchronized (s) { return s.paused; } }
- (void)setPaused:(BOOL)paused {
    IPALinkState *s = self.ipaState;
    @synchronized (s) { if (s.paused != paused) { s.paused = paused; [self ipaArm:s]; } }
}
- (void)setPreferredFramesPerSecond:(NSInteger)value {
    IPALinkState *s = self.ipaState;
    @synchronized (s) { [super setPreferredFramesPerSecond:value]; [self ipaArm:s]; }
}
- (void)setPreferredFrameRateRange:(CAFrameRateRange)value {
    IPALinkState *s = self.ipaState;
    @synchronized (s) { [super setPreferredFrameRateRange:value]; [self ipaArm:s]; }
}
- (void)setFrameInterval:(NSInteger)value {
    IPALinkState *s = self.ipaState;
    @synchronized (s) { [super setFrameInterval:value]; [self ipaArm:s]; }
}
@end

static CADisplayLink *prepareLink(CADisplayLink *link, id target, SEL action) {
    if (!link) return nil;
    // The public factory calls the display-specific factory internally, so
    // the link may already be prepared, without the caller's target.
    if (object_getClass(link) == IPAVirtualDisplayLink.class) {
        IPALinkState *state = objc_getAssociatedObject(link, &stateKey);
        state.target = target;
        state.action = action;
        return link;
    }
    if (object_getClass(link) != CADisplayLink.class ||
        class_getInstanceSize(IPAVirtualDisplayLink.class) != class_getInstanceSize(CADisplayLink.class)) {
        ipa_bridge(2, (uintptr_t)"CADisplayLink concrete class layout", 0, 0);
        return nil;
    }
    IPALinkState *state = [IPALinkState new];
    state.target = target;
    state.action = action;
    // The factory is installed after reading the panel configuration.
    // Options::panel_display only swaps dimensions on rotation.
    state.refresh = screenRefresh;
    state.modes = [NSMutableSet set];
    objc_setAssociatedObject(link, &stateKey, state, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    object_setClass(link, IPAVirtualDisplayLink.class);
    return link;
}

// QuartzCore's own link retains its target until its run loop registration ends
// (CA::Display::DisplayLinkItem::update_link 0x18948b8d0). That registration
// is replaced here, so the original would never let go: a target that owns its
// link, which is how most apps use one, would leak. It accepts no target
// (0x1894c97d8) and never delivers a frame, so only the state above keeps it.
static CADisplayLink *virtualLink(id cls, SEL cmd, id target, SEL action) {
    return prepareLink(((id (*)(id, SEL, id, SEL))createLink)(cls, cmd, nil, action), target, action);
}

// 21D61 +[CADisplayLink displayLinkWithDisplay:target:selector:] at
// 0x1894c95d8, Objective-C encoding @40@0:8@16@24:32. MTKView calls this
// factory directly, so both entry points must attach the refresh source.
static CADisplayLink *virtualDisplayLink(id cls, SEL cmd, id display, id target, SEL action) {
    return prepareLink(((id (*)(id, SEL, id, id, SEL))createDisplayLink)(cls, cmd, display, nil, action),
                       target, action);
}

void ipa_install_display_link(void) {
    IPADisplayConfig config = {};
    ipa_bridge(1, (uintptr_t)&config, sizeof config, 0);
    unlockFrameRate = config.unlock_frame_rate != 0;
    screenRefresh = config.refresh_hz;
    Method factory = class_getClassMethod(CADisplayLink.class, @selector(displayLinkWithTarget:selector:));
    if (!factory) { ipa_bridge(2, (uintptr_t)"+[CADisplayLink displayLinkWithTarget:selector:]", 0, 0); return; }
    createLink = method_setImplementation(factory, (IMP)virtualLink);
    Method displayFactory = class_getClassMethod(CADisplayLink.class,
        sel_registerName("displayLinkWithDisplay:target:selector:"));
    if (displayFactory) createDisplayLink = method_setImplementation(displayFactory, (IMP)virtualDisplayLink);
}
