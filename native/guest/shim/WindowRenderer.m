// The windows' layer trees drawn by QuartzCore's own GPU renderer.
//
// On a device backboardd draws what the Apps have committed: QuartzCore's
// CA::OGL renderer reads each CA::Render::Context and draws it with Metal.
// The same code is reachable inside the App through CARenderer, and every
// window here has a genuine local CAContext (CAContext.m). So nothing of the
// composition is written again: -[CARenderer setContext:] (21D61 QuartzCore
// 0x1896ca7f0) selects a window's committed tree and the frame is drawn into
// the drawable of the display behind the windows. Its shaders come from the
// AIR slices of QuartzCore's default.metallib.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIWindow.h>
#import <UIKit/UIScreen.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <os/lock.h>
#include <stdatomic.h>
#include <time.h>

extern uint64_t ipa_bridge(uint64_t, uint64_t, uint64_t, uint64_t);
extern CFTimeInterval ipa_main_step(void);
extern void ipa_present_ahead(CAMetalLayer *layer);
extern BOOL ipa_drawable_free(CAMetalLayer *layer, CFTimeInterval wait);
extern BOOL ipa_replay_drawable_free(CAMetalLayer *layer, void (*wake)(void));
extern unsigned ipa_slots_count(void);
// CAContext.m, on the main thread: what became of the last picture.
extern void ipa_windows_drawn(BOOL drawn, CFTimeInterval next, CFTimeInterval start, CFTimeInterval cost);
extern void ipa_windows_ready(void);
extern void ipa_windows_retry(void);

@interface CARenderer (IPAContext)
- (void)setContext:(id)context;
- (void)setDestination:(id<MTLTexture>)texture;
@end
@interface CALayer (IPAContext)
- (id)context;
@end
@interface NSObject (IPALocalContext)
+ (id)localContextWithOptions:(NSDictionary *)options;
- (unsigned)contextId;
@end
@interface NSObject (IPASceneLayers)
- (id)_FBSScene;
- (id)settings;
- (long)interfaceOrientation;
- (NSArray *)layers;
- (unsigned)contextID;
- (long)alignment;
@end

static CARenderer *renderer;
static id<MTLCommandQueue> commandQueue;

// How the device is held: the orientation in the settings of the scene.
static long sceneOrientation(NSArray<UIWindow *> *windows, NSObject **scene) {
    for (UIWindow *window in windows)
        if ((*scene = [(id)window.windowScene _FBSScene])) return [[*scene settings] interfaceOrientation];
    return 1;
}

// From the context of a window to the display, which shows a scene of this size upright. The windows of a scene are in the
// space of the scene. A layer that is aligned with the display (21D61 FBSSceneLayer alignment 1: the window of the keyboard)
// is in that of the panel, which is upright in portrait, and turns with the device in the hands of its user. So is, for a
// moment, a window that has not turned with its scene: the panel keeps showing what it shows, and an App that has laid out
// its content sideways beforehand (a video that opens over all of the screen) shows it upright from the start.
static CGAffineTransform placement(UIWindow *window, unsigned contextId, CGSize size, long orientation, NSObject *scene) {
    static long sideways = 3; // how the device was last held on its side
    if (orientation < 1 || orientation > 4) return CGAffineTransformIdentity;
    BOOL panel = NO;
    CALayer *root = window.layer;
    while (root.superlayer) root = root.superlayer;
    const BOOL across = size.width != size.height && root.bounds.size.width == size.height && root.bounds.size.height == size.width;
    if (orientation > 2 && size.width != size.height) {
        sideways = orientation;
        panel = across;
    } else if (orientation == 1) {
        if (!across) return CGAffineTransformIdentity;
        return sideways == 3 ? CGAffineTransformMake(0,1,-1,0,size.width,0) : CGAffineTransformMake(0,-1,1,0,0,size.height);
    } else for (NSObject *layer in [scene layers]) if ([layer contextID] == contextId) { panel = [layer alignment] == 1; break; }
    if (!panel) return CGAffineTransformIdentity;
    if (orientation == 2) return CGAffineTransformMake(-1,0,0,-1,size.width,size.height);
    return orientation == 3 ? CGAffineTransformMake(0,-1,1,0,0,size.height) : CGAffineTransformMake(0,1,-1,0,size.width,0);
}

// One tree over the display's pixels: a CALayerHost for each window, back to
// front, at the screen's scale, so that a backdrop in one window filters the
// windows below it. UIKit's trees put y = 0 at the top and draw contents
// upright there; CARenderer alone draws them upside down. The flipped
// geometry of the root, kept through the hosts (preservesFlip), and its
// mirrored transform leave positions as they are and turn the contents.
static id displayContext;
static void updateDisplayTree(NSArray<UIWindow *> *windows, CGRect bounds) {
    static CALayer *root;
    static NSMutableArray<CALayer *> *hosts;
    static NSMutableArray<NSNumber *> *ids;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    if (!root) {
        displayContext = [objc_lookUpClass("CAContext") localContextWithOptions:@{}];
        root = [CALayer layer];
        root.geometryFlipped = YES;
        root.transform = CATransform3DMakeScale(1,-1,1);
        ((void (*)(id,SEL,id))objc_msgSend)(displayContext,sel_registerName("setLayer:"),root);
        hosts = [NSMutableArray array]; ids = [NSMutableArray array];
    }
    if (!CGRectEqualToRect(root.bounds,bounds)) {
        root.bounds = bounds;
        root.position = CGPointMake(bounds.size.width/2,bounds.size.height/2);
    }
    NSUInteger count = 0;
    NSObject *scene = nil;
    const long orientation = sceneOrientation(windows,&scene);
    for (UIWindow *window in windows) {
        // Same 21D61 CAContext getter as in RenderSlots.m. Only box
        // the identifier when changing the host's context.
        const unsigned contextId = [[window.layer context] contextId];
        if (!contextId) continue;
        if (count == hosts.count) {
            CALayer *host = [objc_lookUpClass("CALayerHost") layer];
            [host setValue:@YES forKey:@"preservesFlip"];
            host.anchorPoint = CGPointZero;
            [hosts addObject:host]; [ids addObject:@0];
            [root addSublayer:host];
        }
        CALayer *host = hosts[count];
        if (ids[count].unsignedIntValue != contextId) {
            NSNumber *identifier = @(contextId);
            [host setValue:identifier forKey:@"contextId"];
            ids[count] = identifier;
        }
        const CGFloat scale = window.screen.scale;
        if (!CGRectEqualToRect(host.bounds,window.layer.bounds)) host.bounds = window.layer.bounds;
        const CGAffineTransform place = placement(window,contextId,
                                                  CGSizeMake(bounds.size.width/scale,bounds.size.height/scale),orientation,scene);
        const CATransform3D turned = CATransform3DMakeAffineTransform(
            CGAffineTransformMake(place.a*scale,place.b*scale,place.c*scale,place.d*scale,0,0));
        const CGPoint corner = CGPointMake(place.tx*scale,place.ty*scale);
        if (!CATransform3DEqualToTransform(host.transform,turned)) host.transform = turned;
        if (!CGPointEqualToPoint(host.position,corner)) host.position = corner;
        ++count;
    }
    while (hosts.count > count) { [hosts.lastObject removeFromSuperlayer]; [hosts removeLastObject]; [ids removeLastObject]; }
    [CATransaction commit];
    [CATransaction flush];
}

// The drawables of the composed windows. Not the black screen base of
// ipa_screen_base, which is filled once for each size and stays black.
CAMetalLayer *ipa_window_display(void) {
    static CAMetalLayer *layer;
    if (!layer) {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) return nil;
        layer = [CAMetalLayer layer];
        layer.device = device;
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        layer.opaque = YES;
        ipa_present_ahead(layer);
    }
    return layer;
}

// One picture of the windows: the tree as it was committed, the size of the display, and when it is to show.
typedef struct {
    CGSize pixels;
    CFTimeInterval shownAt, start, step, tree; // `tree`: what the main thread took for it
    NSUInteger windows;
    unsigned number;
    CFTimeInterval cpu; // traces only: the CPU time of the main thread so far, seconds
} IPAWindowFrame;

// IPA_TRACE_GPU_WINDOWS: one line a picture, and one a shown picture.
static BOOL tracesFrames(void) {
    static int trace = -1;
    if (trace < 0) trace = getenv("IPA_TRACE_GPU_WINDOWS") != NULL;
    return trace;
}

static _Atomic CFTimeInterval extraShown;
CFTimeInterval ipa_windows_extra(void) { return atomic_load(&extraShown); }

// Draws the committed tree into the next drawable of the display. *next is when the windows' animations need another
// frame drawn (CARenderer.h nextFrameTime), infinity when nothing moves; *due is the same as the time of the display.
static BOOL drawFrame(CAMetalLayer *display, IPAWindowFrame frame, CFTimeInterval *next, CFTimeInterval *due) {
    *next = *due = INFINITY;
    const CFTimeInterval start = CACurrentMediaTime();
    const BOOL trace = tracesFrames();
    if (!CGSizeEqualToSize(display.drawableSize,frame.pixels)) display.drawableSize = frame.pixels;
    id<CAMetalDrawable> drawable = [display nextDrawable];
    if (!drawable) return NO;
    if (!renderer) {
        Class type = objc_lookUpClass("CARenderer");
        NSString *const __unsafe_unretained *queueKey = (NSString *const __unsafe_unretained *)dlsym(RTLD_DEFAULT,"kCARendererMetalCommandQueue");
        NSString *const __unsafe_unretained *spaceKey = (NSString *const __unsafe_unretained *)dlsym(RTLD_DEFAULT,"kCARendererColorSpace");
        if (!type || !queueKey || !spaceKey) return NO;
        commandQueue = [display.device newCommandQueue];
        CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        renderer = [type rendererWithMTLTexture:drawable.texture options:@{*queueKey:commandQueue, *spaceKey:(__bridge id)space}];
        CGColorSpaceRelease(space);
        if (!renderer) return NO;
    } else [renderer setDestination:drawable.texture];
    const CFTimeInterval created = CACurrentMediaTime();
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = drawable.texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0,0,0,1);
    id<MTLCommandBuffer> clear = [commandQueue commandBuffer];
    [[clear renderCommandEncoderWithDescriptor:pass] endEncoding];
    [clear commit];
    const CGRect bounds = CGRectMake(0,0,frame.pixels.width,frame.pixels.height);
    renderer.bounds = bounds;
    [renderer setContext:displayContext];
    // The render server draws a frame for the time at which the display shows it, the timestamp of its refresh: an
    // animation is as far as the picture is late, whoever drew it and however long before. Drawn for the time of the
    // drawing, a picture of the main thread (two refreshes ahead) and one of this thread (a few ms ahead) of the same
    // animation were 23 ms apart at 60 Hz. Never before now: an animation that was committed since would not have
    // begun at that time, and its layer would show the value of the model.
    // An unlocked picture presents immediately, but still follows any timed replay in the display's queue.
    const CFTimeInterval now = CACurrentMediaTime(), target = frame.shownAt ?: ipa_windows_extra();
    const CFTimeInterval time = MAX(target,now);
    [renderer beginFrameAtTime:time timeStamp:NULL];
    [renderer addUpdateRect:bounds];
    [renderer render];
    *due = [renderer nextFrameTime]; // `time` itself while an animation runs (CARenderer.h)
    *next = *due - (time-now);
    [renderer endFrame];
    const CFTimeInterval encoded = CACurrentMediaTime();
    id<MTLCommandBuffer> last = [commandQueue commandBuffer];
    if (trace) {
        // cpu: how much the main thread had run when it committed this picture. Unlike the times beside it, the
        // difference of two of these does not grow when other programs take the processor.
        const CFTimeInterval step = frame.step, composed = frame.start, shownAt = frame.shownAt, cpu = frame.cpu;
        [drawable addPresentedHandler:^(id<MTLDrawable> shown) {
            fprintf(stderr,"[gpu-windows] step=%.6f composed=%.6f due=%.6f shown=%.6f cpu=%.6f\n",step,composed,shownAt,
                    shown.presentedTime,cpu);
        }];
    }
    if (frame.shownAt > 0) [last presentDrawable:drawable atTime:frame.shownAt];
    else [last presentDrawable:drawable];
    [last commit];
    // encode_us: from the start on the main thread, with the wait for this thread, to the end of the renderer.
    if (trace) fprintf(stderr,"[gpu-windows] windows=%lu encode_us=%.0f commit_us=%.0f create_us=%.0f tree_us=%.0f draw_us=%.0f main=%d\n",
                       (unsigned long)frame.windows,(encoded-frame.start)*1e6,(CACurrentMediaTime()-encoded)*1e6,(created-start)*1e6,
                       frame.tree*1e6,(encoded-start)*1e6,pthread_main_np());
    return YES;
}

// The thread that draws the windows. On a device backboardd draws what the Apps have committed while their main threads
// go on; a frame of a list takes QuartzCore's renderer 2 to 3 ms here, a sixth of what the main thread has for a step at
// 60 Hz. The renderer takes its copy of the tree under the lock of the context, which a commit takes as well (21D61
// -[CARenderer beginFrameAtTime:timeStamp:] 0x1896c9cd8: pthread_mutex_lock at +0x12c, CA::Render::Update::add_context,
// pthread_mutex_unlock at +0x144), and draws from the copy.
// The main thread makes the next picture only when this one is drawn (ipa_windows_settle), which it is a refresh later:
// the tree, the drawables and videos in it (ipa_queue_drawable, ipa_slots_*) and the base of the host stay as they are
// while the thread reads them. IPA_WINDOW_THREAD=0 draws on the main thread, to compare.
static NSCondition *frameLock;
static unsigned lastFrame; // of the main thread: the callbacks of earlier frames say nothing about the windows now
static IPAWindowFrame frameWaiting;
static BOOL frameIsWaiting, frameDrawing;
static os_unfair_lock frameReading = OS_UNFAIR_LOCK_INIT; // while the thread draws, for ipa_windows_unread
static CAMetalLayer *frameDisplay;
// Main thread only. The committed tree retains the image queues, but the
// layers own their Metal buffer registrations and GL native windows.
// Removing a sublayer during encoding must not tear those down.
static NSArray *frameOwners;
// The committed tree can still acquire pictures while UIKit is busy.
// Only the window thread samples it, and only between a successful draw
// and the main thread taking the tree back in ipa_windows_settle.
static NSArray *frameUpdates;
static CFTimeInterval frameInterval, checkAt;
static BOOL notifyMain;
// The thread samples the pictures of frameUpdates for the places that the main thread leaves empty.
static BOOL frameSamples;
// On a device backboardd draws the committed animations at every refresh, whatever the App's main thread does: a push
// slides on while the new page lays itself out. Here the main thread asks for every picture, so a busy main thread
// froze them. `frameReplays`: the thread may draw this tree again by itself, for the places that the main thread
// leaves empty; `animationDue`: -[CARenderer nextFrameTime] of the last picture, infinity when nothing moves.
// IPA_WINDOW_ANIMATIONS=0 leaves them to the main thread, to compare.
static BOOL frameReplays;
static CFTimeInterval animationDue = INFINITY;
// Only local Metal presenters can signal this condition. Remote producers
// write shared memory without sending a message for each new picture.
static BOOL metalOnly;
static _Atomic BOOL waitingForMetal;
void ipa_windows_metal_presented(void) {
    if (!atomic_load(&waitingForMetal)) return;
    [frameLock lock];
    if (atomic_exchange(&waitingForMetal,NO)) [frameLock signal];
    [frameLock unlock];
}
// Same reserve as refreshOfPicture in CAContext.m. A step of the main thread
// takes its place until this long before it shows (refreshOfPicture). Only then
// may the videos have the place for themselves: a list would lose its step to them.
static const CFTimeInterval reserve = .0055;
// CARenderer.h: a continuous animation needs a natural delay. On 21D61
// nextFrameTime can be 6.25 ms after the sample even for a linear motion.
// waitsForDisplay may already have spent half a refresh waiting for a
// display link. If the hint won't fit in the other half, sample on the
// display clock. This is independent of the reserve for video above.
CFTimeInterval ipa_animation_lookahead(CFTimeInterval interval) {
    const CFTimeInterval hint = .00625;
    return hint > interval/2 ? hint : 0;
}
// How long before its refresh the thread draws a picture of its own. `reserve` for the first place that the main
// thread leaves empty: one of its steps may still take the place until then. From the drawing to the display a picture
// of the whole window takes 10 ms here (60 Hz, measured: 86% of the pictures drawn 5.5 ms ahead showed 5 ms late), so
// the places after that one, which the main thread has missed by more than a refresh, are drawn earlier.
static CFTimeInterval checkLead = .0055;
static CFTimeInterval replayLead(void) { return MAX(reserve,MIN(frameInterval-.002,.0145)); }
// A refresh shorter than the reserve has no free place, and unlocked pictures
// have no scheduled refresh at all. Give animations their own clock then.
// Give the main thread at least 1/60 s beyond the tree cost allowed by
// drawAgainAfter in CAContext.m before starting an independent clock.
static BOOL separateClock;
static BOOL waitingForDrawable;
static BOOL background; // main thread only
// A change of windows can precede the next pass of the main run loop
// by an arbitrarily long time. Stop only speculative redraws. The
// requested picture still completes and settle still owns retirement.
void ipa_windows_stop_replay(void) {
    if (!separateClock) return; // only the main thread chooses the clock
    [frameLock lock];
    frameReplays = NO;
    checkAt = 0;
    waitingForDrawable = NO;
    [frameLock unlock];
}
void ipa_windows_background(BOOL hidden) {
    background = hidden;
    if (hidden) ipa_windows_stop_replay();
}
// Arm before checking the pool, so a return during the check is not
// missed. A late wake from an older frame can only cause another check.
static void drawableReturned(void) {
    [frameLock lock];
    if (waitingForDrawable) {
        waitingForDrawable = NO;
        [frameLock signal];
    }
    [frameLock unlock];
}
static void startReplayClock(IPAWindowFrame frame, CFTimeInterval next) {
    const CFTimeInterval interval = frameInterval;
    const CFTimeInterval ready = MAX(CACurrentMediaTime(),frame.start + MAX(interval,2*frame.tree));
    const CFTimeInterval after = MAX(ready,next) + MAX(interval,1.0/60);
    // For animations alone, keep sampling at the display rate while the
    // main thread is busy. One refresh of lead leaves the next place for
    // the returning main thread (two refreshes ahead). An unlocked draw
    // samples at the time of drawing and can present immediately.
    if (ipa_animation_lookahead(interval) && !frameUpdates) {
        checkLead = frame.shownAt ? interval : 0;
        // A future beginTime can already span the entire grace period.
        // Adding it again after the deadline loses short animations.
        // Keep the original grace for continuous two-refresh hints.
        const CFTimeInterval first = next > ready + 2*interval ? MAX(ready+1.0/60,next) : after;
        checkAt = frame.shownAt ? ceil(first/interval)*interval : first;
        return;
    }
    // Allow about 10 ms to show, with 2 ms to spare between turns. Keep
    // fixed-rate pictures on whole refreshes (three at 240 Hz). Unlocked
    // presentations have no phase to follow; use 80 Hz at most.
    checkLead = .0105;
    frameInterval = frame.shownAt ? ceil(.0125/interval)*interval : MAX(interval,.0125);
    checkAt = frame.shownAt ? ceil((after+checkLead)/interval)*interval-checkLead : after;
}
BOOL ipa_windows_sampling(void) {
    if (!frameLock) return NO;
    [frameLock lock];
    const BOOL active = checkAt != 0 && frameSamples;
    [frameLock unlock];
    return active;
}

static BOOL samplePictures(BOOL *changed) {
    for (BOOL (^update)(BOOL *) in frameUpdates) if (!update(changed)) return NO;
    return YES;
}

// A timeout can reach the main loop after the worker has already drawn
// that very frame. Only take back a picture still waiting for a drawable.
static void takeLateFrame(unsigned number) {
    [frameLock lock];
    const BOOL take = frameIsWaiting && frameWaiting.number == number;
    if (take) { frameIsWaiting = NO; checkAt = 0; }
    [frameLock unlock];
    if (take) ipa_windows_retry(); // settle releases the owners before the next scan
}

static void *drawFrames(void *unused) {
    pthread_setname_np("IPA windows");
    CFRunLoopRef main = CFRunLoopGetMain();
    BOOL idle = NO; // the last look found no new picture
    for (;;) @autoreleasepool {
        [frameLock lock];
        const CFTimeInterval wake = waitingForDrawable || atomic_load(&waitingForMetal) ? 0 : checkAt;
        const CFTimeInterval delay = wake ? wake - CACurrentMediaTime() : 0;
        if (delay > 0 || (!wake && !frameIsWaiting)) {
            if (wake) [frameLock waitUntilDate:[NSDate dateWithTimeIntervalSinceNow:delay]];
            else [frameLock wait];
            [frameLock unlock];
            continue; // recheck even on an early wake or a replacement
        }
        if (!frameIsWaiting) {
            IPAWindowFrame frame = frameWaiting;
            frame.start = CACurrentMediaTime();
            frame.tree = 0;
            frame.step = 0;
            // Do not replay a backlog or wait for a GPU slot on a speculative
            // redraw. Too late for this place, the next one has its own turn.
            const CFTimeInterval turn = checkAt + floor((frame.start-checkAt)/frameInterval)*frameInterval;
            checkAt = turn + frameInterval;
            if (frame.start - turn > .0025) {
                [frameLock unlock];
                continue;
            }
            frame.shownAt = turn + checkLead;
            // Include all intervening refreshes, even if the renderer's
            // hint spans more than two. Always sample at the real time.
            const CFTimeInterval through = frame.shownAt + ipa_animation_lookahead(frameInterval);
            const BOOL moving = frameReplays && animationDue <= through;
            // No independent video sampling on the animation clock.
            if (separateClock && !moving) {
                // A short animation can end before a delayed one starts.
                // Sleep across whole turns that cannot reach the next
                // sample, preserving the phase and the refresh of lead.
                const double turns = floor((animationDue-through)/frameInterval);
                if (frameReplays && isfinite(turns) && turns > 1)
                    checkAt = turn + turns*frameInterval;
                [frameLock unlock];
                continue;
            }
            frameDrawing = YES;
            waitingForDrawable = separateClock;
            // Arm before reading lastTexture under the class monitor.
            // A racing present is either sampled here or clears the flag.
            const BOOL arm = metalOnly && idle && !moving;
            if (arm) atomic_store(&waitingForMetal,YES);
            [frameLock unlock];
            os_unfair_lock_lock(&frameReading);
            BOOL ok = YES, changed = NO, drew = NO;
            CFTimeInterval next = INFINITY, due = INFINITY;
            const BOOL available = separateClock ? ipa_replay_drawable_free(frameDisplay,drawableReturned)
                                                 : ipa_drawable_free(frameDisplay,0);
            if (available) {
                ok = samplePictures(&changed);
                idle = ok && !changed && !moving;
            } else idle = NO; // retry a full display even without another present
            if (ok && available && (changed || moving)) {
                ok = drew = drawFrame(frameDisplay,frame,&next,&due);
                if (ok) atomic_store(&extraShown,frame.shownAt);
                [CATransaction flush];
            }
            os_unfair_lock_unlock(&frameReading);
            [frameLock lock];
            frameDrawing = NO;
            if (!ok) checkAt = 0;
            if (drew) animationDue = frameReplays ? due : INFINITY;
            if (separateClock) {
                // Yield even if the next turn arrives before the main loop
                // handles ipa_windows_ready. It asked to take the tree back.
                if (notifyMain || !isfinite(animationDue)) checkAt = 0;
                if (available || !checkAt) waitingForDrawable = NO;
            } else if (checkAt) { // the main thread has not taken the tree back meanwhile
                const CFTimeInterval lead = drew && moving && isfinite(animationDue) ? replayLead() : reserve;
                if (lead != checkLead) { checkLead = lead; checkAt = frame.shownAt + frameInterval - lead; }
                // Nothing to sample and nothing that moves: until the main thread's next picture.
                if (!frameSamples && !isfinite(animationDue)) checkAt = 0;
            }
            if (arm && (!idle || !checkAt)) atomic_store(&waitingForMetal,NO);
            const BOOL notify = notifyMain || !ok;
            notifyMain = NO;
            [frameLock broadcast];
            [frameLock unlock];
            if (notify) {
                CFRunLoopPerformBlock(main,kCFRunLoopCommonModes,^{
                    if (!ok && frame.number == lastFrame) ipa_windows_retry();
                    ipa_windows_ready();
                });
                CFRunLoopWakeUp(main);
            }
            continue;
        }
        const unsigned checking = frameWaiting.number;
        [frameLock unlock];
        // The GPU can be busy with other Apps for longer than nextDrawable waits. That is no failure: present() of
        // CAContext.m takes the frame back, tries again and decides when bitmaps take over.
        const BOOL available = ipa_drawable_free(frameDisplay,.1);
        [frameLock lock];
        if (!available || !frameIsWaiting || frameWaiting.number != checking) {
            // A replacement can arrive during the wait, or before the
            // main loop handles this timeout. Never take that frame back.
            const BOOL late = frameIsWaiting && frameWaiting.number == checking;
            [frameLock unlock];
            if (late) {
                CFRunLoopPerformBlock(main,kCFRunLoopCommonModes,^{ takeLateFrame(checking); });
                CFRunLoopWakeUp(main);
            }
            continue;
        }
        const IPAWindowFrame frame = frameWaiting;
        idle = NO;
        const BOOL sampling = frameSamples && checkAt != 0;
        frameIsWaiting = NO;
        frameDrawing = YES;
        [frameLock unlock];
        @autoreleasepool {
            CFTimeInterval next = INFINITY, due = INFINITY;
            os_unfair_lock_lock(&frameReading);
            BOOL changed = NO;
            const BOOL valid = !sampling || samplePictures(&changed);
            const BOOL drawn = valid && drawFrame(frameDisplay,frame,&next,&due);
            [CATransaction flush]; // of the display's size, which no tree shows
            os_unfair_lock_unlock(&frameReading);
            [frameLock lock];
            frameDrawing = NO; // before the main thread wakes: it looks at this once
            notifyMain = NO;
            animationDue = drawn && frameReplays ? due : INFINITY;
            checkLead = reserve;
            if (separateClock && isfinite(animationDue)) startReplayClock(frame,next);
            else if (checkAt || isfinite(animationDue)) checkAt = drawn ? frame.shownAt + frameInterval - reserve : 0;
            [frameLock broadcast];
            [frameLock unlock];
            CFRunLoopPerformBlock(main,kCFRunLoopCommonModes,^{
                if (frame.number == lastFrame) {
                    frameOwners = nil;
                    if (!valid) ipa_windows_retry();
                    else ipa_windows_drawn(drawn,next,frame.start,frame.tree);
                }
                ipa_windows_ready();
            });
            CFRunLoopWakeUp(main);
        }
    }
    return NULL;
}

// Before the main thread changes what the thread may be reading. NO while the thread draws: the main thread then leaves
// the windows for later and goes on, ipa_windows_ready wakes it. Otherwise a frame that is not begun is taken back; its
// changes are not on the display yet, and *taken tells so.
BOOL ipa_windows_settle(BOOL *taken) {
    *taken = NO;
    if (!frameLock) return YES;
    [frameLock lock];
    const BOOL settled = !frameDrawing;
    if (!settled) notifyMain = YES;
    if (settled) {
        *taken = frameIsWaiting;
        frameIsWaiting = NO;
        checkAt = 0;
        waitingForDrawable = NO;
        animationDue = INFINITY;
        atomic_store(&waitingForMetal,NO);
    }
    [frameLock unlock];
    if (settled) { frameOwners = nil; frameUpdates = nil; }
    return settled;
}
// The picture that the main thread draws itself comes after the thread's.
static void waitForThread(void) {
    if (!frameLock) return;
    [frameLock lock];
    frameIsWaiting = NO;
    checkAt = 0;
    waitingForDrawable = NO;
    atomic_store(&waitingForMetal,NO);
    while (frameDrawing) [frameLock wait];
    checkAt = 0; // the thread sets it again after a picture with animations
    animationDue = INFINITY;
    [frameLock unlock];
}
static BOOL drawUnskipped(CAMetalLayer *display, IPAWindowFrame frame, CFTimeInterval *next) {
    CFTimeInterval due;
    os_unfair_lock_lock(&frameReading);
    const BOOL drawn = drawFrame(display,frame,next,&due);
    os_unfair_lock_unlock(&frameReading);
    return drawn;
}
// For other threads: does the work unless the thread draws, which waits for it.
void ipa_windows_unread(void (^work)(void)) {
    if (!os_unfair_lock_trylock(&frameReading)) return;
    work();
    os_unfair_lock_unlock(&frameReading);
}

// Draws the windows: 0 when there is no renderer or drawable, 1 when the picture is drawn and *next is when the
// windows' animations need another frame, 2 when the thread draws it and tells with ipa_windows_drawn. `immediately`:
// before this call returns, when the host changes what it shows with this picture.
int ipa_render_windows(NSArray<UIWindow *> *windows, CAMetalLayer *display, CGSize pixels, CFTimeInterval shownAt, BOOL immediately,
                       __attribute__((objc_precise_lifetime)) NSArray *owners, NSArray *updates, BOOL replay, CFTimeInterval interval,
                       CFTimeInterval *next) {
    *next = INFINITY;
    waitForThread();
    const CFTimeInterval start = CACurrentMediaTime();
    updateDisplayTree(windows,CGRectMake(0,0,pixels.width,pixels.height));
    const IPAWindowFrame frame = {pixels,shownAt,start,ipa_main_step(),CACurrentMediaTime()-start,windows.count,++lastFrame,
                                  tracesFrames() ? clock_gettime_nsec_np(CLOCK_THREAD_CPUTIME_ID)*1e-9 : 0};
    static int threaded = -1;
    if (threaded < 0) { const char *value = getenv("IPA_WINDOW_THREAD"); threaded = !value || atoi(value); }
    if (!threaded || immediately || !renderer) return drawUnskipped(display,frame,next);
    if (!frameLock) {
        frameLock = [NSCondition new];
        frameDisplay = display;
        pthread_attr_t attributes;
        pthread_attr_init(&attributes);
        pthread_attr_set_qos_class_np(&attributes,QOS_CLASS_USER_INTERACTIVE,0);
        pthread_attr_setdetachstate(&attributes,PTHREAD_CREATE_DETACHED);
        pthread_t thread;
        const int error = pthread_create(&thread,&attributes,drawFrames,NULL);
        pthread_attr_destroy(&attributes);
        if (error) { frameLock = nil; threaded = 0; return drawUnskipped(display,frame,next); }
    }
    frameOwners = owners;
    [frameLock lock];
    frameUpdates = updates;
    frameInterval = interval;
    metalOnly = updates.count && !ipa_slots_count();
    static int animations = -1;
    if (animations < 0) { const char *value = getenv("IPA_WINDOW_ANIMATIONS"); animations = !value || atoi(value); }
    separateClock = !shownAt || interval <= reserve;
    frameSamples = updates.count && !separateClock;
    frameReplays = animations && replay && !(separateClock && background);
    animationDue = INFINITY;
    checkLead = reserve;
    if (frameSamples) checkAt = shownAt-interval-reserve;
    frameWaiting = frame;
    frameIsWaiting = YES;
    [frameLock signal];
    [frameLock unlock];
    return 2;
}
