// The host supplies one digitizer sample. UIKitCore 21D61's UIApplication
// _enqueueHIDEvent: (0x18adf95f4) calls UIEventFetcher _receiveHIDEvent:
// (0x18ae6636c); UIKit owns phase tracking, scene routing and view hit testing.
// HID types, fields and event construction follow WebKit HIDEventGenerator.mm
// and its IOKitSPIIOS.h. The BKS context is that of the UIWindow under the contact.
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include "pointer_bridge.h"
#include "drop_bridge.h"
#include "display_config.h"

extern uint64_t ipa_bridge(uint64_t, uint64_t, uint64_t, uint64_t);
typedef CFTypeRef HIDEvent;
@interface UIWindow (IPAPointerContext)
- (unsigned)_contextId;
@end
@interface UIApplication (IPAPointerDelivery)
- (CFRunLoopRef)_eventFetchRunLoop;
- (void)_enqueueHIDEvent:(HIDEvent)event;
// UIKitCore 21D61: @24@0:8@16. The scene owns the touches event for
// this window. Event-sensitive windows can distinguish it from a hover.
- (UIEvent *)_touchesEventForWindow:(UIWindow *)window;
@end

static HIDEvent (*handEvent)(CFAllocatorRef,uint64_t,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t,
                             double,double,double,double,double,boolean_t,boolean_t,uint32_t);
static HIDEvent (*fingerEvent)(CFAllocatorRef,uint64_t,uint32_t,uint32_t,uint32_t,
                               double,double,double,double,double,boolean_t,boolean_t,uint32_t);
static void (*setField)(HIDEvent,uint32_t,CFIndex);
static void (*setFloat)(HIDEvent,uint32_t,double);
static void (*appendEvent)(HIDEvent,HIDEvent,uint32_t);
static void (*setContext)(HIDEvent,uint32_t,uint8_t,uint8_t,CFStringRef,CFTimeInterval,float);
static __weak UIWindow *contactWindow;
// UIKit objects stay on the main thread. A release on the fetch loop
// invalidates the snapshot without reading or retaining the weak window.
static atomic_bool contactActive;
// A digitizer marks a contact that came in over the edge of the glass (kIOHIDDigitizerEventFromEdgeTip, 1 << 11) for as
// long as it lasts. UIScreenEdgePanGestureRecognizer, and so the swipe back of a UINavigationController, starts for
// marked contacts only (UIKitCore 21D61 0x18a229d6c, _UISEEdgeTypeFailGestureFeature 0x18a30262c). A mouse cannot come
// from outside of the window: as an edge counts what UIKit takes for one, 13 points (_UISEGestureFeatureSettings).
enum { DigitizerFromEdgeTip = 1 << 11 };
static const CGFloat edgeRegion = 13;
static atomic_uint edgeSlots;
extern NSArray<UIWindow *> *ipa_visible_windows(void);
extern UIWindow *ipa_base_window(void);
extern void ipa_observe_keyboard(void); // Keyboard.m
extern void ipa_observe_drop(void); // Picker.m

static UIApplication *application;
static CFRunLoopRef fetchLoop;
static CFRunLoopSourceRef deliverySource;
static BOOL mainDeliveryPending; // accessed on the fetch loop
// Set once before the sources are installed; stage calls are otherwise off.
static uint64_t pointerTraceCapabilities;

static void tracePointer(unsigned stage, uint64_t timestamp, uint32_t phase) {
    if (pointerTraceCapabilities & IPAPointerTracePackets)
        ipa_bridge(IPAPointerTraceStage,stage,timestamp,phase);
}
void ipa_trace_present(BOOL entering) {
    tracePointer(entering ? IPAPointerTracePresentEnter : IPAPointerTracePresentExit,0,0);
}
uint64_t ipa_trace_present_id(void) {
    if (!(pointerTraceCapabilities & IPAPointerTracePresents)) return 0;
    // present runs on the main run loop. A local ID also keeps nested calls
    // distinct without consulting the clock or changing the ring schema.
    static uint64_t nextPresentID;
    if (!++nextPresentID) ++nextPresentID;
    return nextPresentID;
}
void ipa_trace_present_stage(unsigned stage, uint64_t presentID, unsigned outcome) {
    if ((pointerTraceCapabilities & IPAPointerTracePresents) && presentID &&
        stage >= IPAPointerTraceFrameEnter && stage <= IPAPointerTraceDirectPublishExit)
        ipa_bridge(IPAPointerTraceStage,stage,presentID,outcome);
}
typedef struct {
    unsigned context;
    BOOL affine;
    CGPoint origin, right, bottom;
} PointerGeometry;
static pthread_mutex_t geometryLock = PTHREAD_MUTEX_INITIALIZER;
static PointerGeometry geometry;

static CGPoint contextPoint(UIWindow *target, UIWindow *base, CGRect area, double x, double y) {
    CGPoint at = CGPointMake(area.origin.x + x*area.size.width,area.origin.y + y*area.size.height);
    return [target.layer convertPoint:[target convertPoint:at fromWindow:base] toLayer:nil];
}

// Only UIKit's main thread reads the live window hierarchy. Capture its
// mapping after layout so the input thread can submit moves and the end
// of the same contact during rendering.
static void updateGeometry(void) {
    UIWindow *target = contactWindow;
    UIWindow *base = ipa_base_window();
    CGRect area = base.bounds;
    PointerGeometry g = { .context = base && target ? target._contextId : 0 };
    if (g.context) {
        g.origin = contextPoint(target,base,area,0,0);
        g.right = contextPoint(target,base,area,1,0);
        g.bottom = contextPoint(target,base,area,0,1);
        CGPoint corner = contextPoint(target,base,area,1,1);
        g.affine = fabs(corner.x-g.right.x-g.bottom.x+g.origin.x) < 0.0001 &&
                   fabs(corner.y-g.right.y-g.bottom.y+g.origin.y) < 0.0001;
    }
    pthread_mutex_lock(&geometryLock);
    geometry = g;
    pthread_mutex_unlock(&geometryLock);
}

// Core Animation can flush a window transform inside a touch callback before
// the next main-loop observer. Publish it at the same commit boundary.
void ipa_pointer_window_committed(UIWindow *window) {
    if (!atomic_load_explicit(&contactActive, memory_order_acquire)) return;
    UIWindow *target = contactWindow;
    if (target && (window == target || window == ipa_base_window())) updateGeometry();
}

// At two reports per refresh, UIEventFetcher can signal on the first
// report after its tick (21D61 0x18ae67218). A late drain can then take
// half of the next pair too (0x18ae66874). Keep the early move on the
// fetch loop until its partner arrives. All phases still go through UIKit.
static double pairedRefresh;
static CFRunLoopTimerRef timeout;
static HIDEvent pending; // owns one hand, already mapped into its window
static uint64_t pendingTime;

static void submit(HIDEvent hand, uint64_t timestamp, uint32_t phase) {
    tracePointer(IPAPointerTraceHidEnter,timestamp,phase);
    [application _enqueueHIDEvent:hand];
    tracePointer(IPAPointerTraceHidReturn,timestamp,phase);
}

static void flushMove(CFRunLoopTimerRef timer, void *info) {
    if (!pending || (timer && timer != timeout)) return;
    HIDEvent hand = pending;
    pending = NULL;
    CFRunLoopTimerInvalidate(timeout);
    CFRelease(timeout);
    timeout = NULL;
    submit(hand,pendingTime,IPAPointerMove);
    CFRelease(hand);
}

static bool touching(uint32_t phase) {
    return phase == IPAPointerDown || phase == IPAPointerMove || phase == IPAPointerStationary;
}

static bool handActive(const IPAPointerEvent *packet) {
    for (unsigned i = 0; i < IPAMaxFingers; ++i)
        if (touching(packet->fingers[i].phase)) return true;
    return false;
}

static void enqueue(IPAPointerEvent packet, unsigned context) {
    // Never wait for another move on up/cancel or across contacts.
    if (packet.phase != IPAPointerMove) flushMove(NULL,NULL);
    if (!context) return;
    // HIDEventGenerator.mm fingerIdentifiers and IOKitSPIIOS.h. Every
    // report includes stationary and departing fingers, with the same
    // index and identity for the lifetime of each contact.
    static const unsigned identifiers[IPAMaxFingers] = {2,3,4,5,1};
    const unsigned edges = atomic_load_explicit(&edgeSlots, memory_order_acquire);
    uint32_t masks[IPAMaxFingers] = {}, mask = 0;
    for (unsigned i = 0; i < IPAMaxFingers; ++i) {
        IPAFinger f = packet.fingers[i];
        if (!f.phase) continue;
        uint32_t bits = f.phase == IPAPointerStationary ? 0 : f.phase == IPAPointerMove ? 4 : 2 | 32;
        if (f.phase == IPAPointerCancel) bits |= 128;
        if (f.phase != IPAPointerStationary && (f.pressure || f.majorRadius)) bits |= 64;
        if (edges & (1u << i)) bits |= DigitizerFromEdgeTip;
        masks[i] = bits;
        mask |= bits;
    }
    HIDEvent hand = handEvent(NULL,packet.timestamp,3,0,0,mask,0,0,0,0,0,0,0,handActive(&packet),0);
    if (!hand) {
        ipa_bridge(2,(uintptr_t)"digitizer event or UIWindow context",0,0);
    } else {
        // IsBuiltIn (IOHIDEventFieldDefs.h): the screen of the phone itself. UIKit hands the touches of any other
        // digitizer over one by one, at once (0x18ae69890), instead of all those of a refresh together.
        setField(hand,4,1);
        setField(hand,(11u << 16) + 25,1); // DigitizerIsDisplayIntegrated
        for (unsigned i = 0; i < IPAMaxFingers; ++i) {
            IPAFinger f = packet.fingers[i];
            if (!f.phase) continue;
            const bool down = touching(f.phase);
            HIDEvent finger = fingerEvent(NULL,packet.timestamp,identifiers[i],identifiers[i],masks[i],
                                          f.x,f.y,0,down ? f.pressure : 0,0,down,down,0);
            if (!finger) {
                CFRelease(hand);
                ipa_bridge(2,(uintptr_t)"digitizer finger",0,0);
                return;
            }
            if (down && f.majorRadius) {
                setFloat(finger,(11u << 16) + 20,f.majorRadius);
                setFloat(finger,(11u << 16) + 21,f.minorRadius);
            }
            appendEvent(hand,finger,0);
            CFRelease(finger);
        }
        setContext(hand,context,0,0,NULL,0,0);
        dispatch_semaphore_t pair = nil;
        if (pairedRefresh && packet.phase == IPAPointerMove) {
            // sample_grid in drag_motion.h: the last report leads the tick
            // by 4 ms. Split halfway between the two sampling slots. A drag's
            // HID timestamp is the interpolated mouse time, not the slot.
            const double lead = .004;
            // UIEventFetcher takes each report in a block of its own on the fetch loop (_receiveHIDEvent: 0x18ae6636c),
            // and this late in the refresh the first one signals the main loop. If the main thread wakes before the
            // second block ran, the App handles two touch events in every refresh. The main loop runs its blocks
            // before the source of UIKit (__CFRunLoopRun): this one waits until both reports are taken, a fraction of
            // a millisecond when the main thread slept and not at all when it was busy.
            if (pending && fetchLoop != CFRunLoopGetMain()) {
                pair = dispatch_semaphore_create(0);
                CFRunLoopPerformBlock(CFRunLoopGetMain(),kCFRunLoopCommonModes,^{
                    dispatch_semaphore_wait(pair,dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_MSEC));
                });
            }
            flushMove(NULL,NULL);
            const double now = CACurrentMediaTime();
            const double left = ceil(now * pairedRefresh) / pairedRefresh - now;
            if (left > lead + .25 / pairedRefresh) {
                // A stopped mouse may send no second report. Leave half
                // the lead for the fetcher and the main loop in that case.
                CFAbsoluteTime at = CFAbsoluteTimeGetCurrent() + left - lead/2;
                timeout = CFRunLoopTimerCreate(NULL,at,0,0,0,flushMove,NULL);
                if (timeout) {
                    pending = CFRetain(hand);
                    pendingTime = packet.timestamp;
                    CFRunLoopAddTimer(fetchLoop,timeout,kCFRunLoopCommonModes);
                }
            }
        }
        if (!pending) submit(hand,packet.timestamp,packet.phase);
        if (pair) CFRunLoopPerformBlock(fetchLoop,kCFRunLoopCommonModes,^{ dispatch_semaphore_signal(pair); }); // behind them
    }
    if (hand) CFRelease(hand);
}

static void wakeInput(void) {
    CFRunLoopSourceSignal(deliverySource);
    CFRunLoopWakeUp(fetchLoop);
}

static void deliverOnMain(IPAPointerEvent packet) {
    tracePointer(IPAPointerTraceMainEnter,packet.timestamp,packet.phase);
    UIWindow *base = ipa_base_window();
    CGRect area = base.bounds;
    if (packet.phase == IPAPointerDown) {
        bool first = true;
        unsigned edges = atomic_load_explicit(&edgeSlots, memory_order_acquire);
        for (unsigned i = 0; i < IPAMaxFingers; ++i) {
            IPAFinger f = packet.fingers[i];
            if (!f.phase) continue;
            if (f.phase != IPAPointerDown) { first = false; continue; }
            CGPoint p = CGPointMake(area.origin.x + f.x*area.size.width,area.origin.y + f.y*area.size.height);
            edges &= ~(1u << i);
            if (!CGRectContainsPoint(CGRectInset(area,edgeRegion,edgeRegion),p)) edges |= 1u << i;
        }
        atomic_store_explicit(&edgeSlots,edges,memory_order_release);
        // A BKS hand has one context. Keep the first window when more
        // fingers join it, even when the original finger has since left.
        if (first) {
            contactWindow = nil;
            CGPoint at = CGPointMake(area.origin.x + packet.x*area.size.width,area.origin.y + packet.y*area.size.height);
            for (UIWindow *window in ipa_visible_windows().reverseObjectEnumerator) {
                CGPoint p = [window convertPoint:at fromWindow:base];
                if ([window hitTest:p withEvent:[application _touchesEventForWindow:window]]) {
                    contactWindow = window;
                    break;
                }
            }
        }
    }
    UIWindow *target = contactWindow;
    unsigned context = base && target ? target._contextId : 0;
    for (unsigned i = 0; context && i < IPAMaxFingers; ++i) {
        IPAFinger *f = &packet.fingers[i];
        if (!f->phase) continue;
        CGPoint p = contextPoint(target,base,area,f->x,f->y);
        f->x = p.x;
        f->y = p.y;
    }
    if (!handActive(&packet)) contactWindow = nil;
    atomic_store_explicit(&contactActive, contactWindow != nil, memory_order_release);
    updateGeometry();
    tracePointer(IPAPointerTraceMainConverted,packet.timestamp,packet.phase);
    tracePointer(IPAPointerTraceFetchScheduled,packet.timestamp,packet.phase);
    CFRunLoopPerformBlock(fetchLoop,kCFRunLoopCommonModes,^{
        tracePointer(IPAPointerTraceFetchEnter,packet.timestamp,packet.phase);
        enqueue(packet,context);
        mainDeliveryPending = NO;
        tracePointer(IPAPointerTracePendingCleared,packet.timestamp,packet.phase);
        wakeInput();
    });
    CFRunLoopWakeUp(fetchLoop);
}

// Submit one HID sample per iteration of UIKit's fetch loop. Only the down
// needs a hit test. 21D61 UIEventFetcher _receiveHIDEvent: (0x18ae6636c)
// collects the whole stream on this loop. Waiting for a second main-loop
// trip on up extends a short tap by the duration of a busy render.
static void deliverNextPointer(void *info) {
    tracePointer(IPAPointerTraceDeliveryEnter,0,0);
    IPAPointerEvent packet = {};
    if (mainDeliveryPending) {
        tracePointer(IPAPointerTracePending,0,0);
        return;
    }
    if (!ipa_bridge(IPAPointerNext,(uintptr_t)&packet,IPA_POINTER_PREFIX,sizeof packet)) {
        tracePointer(IPAPointerTraceEmpty,0,0);
        return;
    }
    if (!packet.reserved) packet.fingers[0] = (IPAFinger){packet.x,packet.y,0,0,0,packet.phase};
    tracePointer(IPAPointerTraceDequeued,packet.timestamp,packet.phase);
    pthread_mutex_lock(&geometryLock);
    PointerGeometry g = geometry;
    pthread_mutex_unlock(&geometryLock);
    if (packet.phase == IPAPointerDown || !g.affine ||
        !atomic_load_explicit(&contactActive, memory_order_acquire)) {
        mainDeliveryPending = YES;
        tracePointer(IPAPointerTraceMainScheduled,packet.timestamp,packet.phase);
        CFRunLoopPerformBlock(CFRunLoopGetMain(),kCFRunLoopCommonModes,^{ deliverOnMain(packet); });
        CFRunLoopWakeUp(CFRunLoopGetMain());
        return;
    }
    for (unsigned i = 0; i < IPAMaxFingers; ++i) {
        IPAFinger *f = &packet.fingers[i];
        if (!f->phase) continue;
        double x = f->x, y = f->y;
        f->x = g.origin.x + x*(g.right.x-g.origin.x) + y*(g.bottom.x-g.origin.x);
        f->y = g.origin.y + x*(g.right.y-g.origin.y) + y*(g.bottom.y-g.origin.y);
    }
    // A concurrent commit can finish publishing the previous transform, but
    // it cannot start another contact. The next down replaces the weak
    // reference and publishes fresh geometry before clearing pending.
    if (!handActive(&packet))
        atomic_store_explicit(&contactActive, false, memory_order_release);
    enqueue(packet,g.context);
    wakeInput();
}

static void receivePointer(CFMachPortRef port, void *message, CFIndex size, void *info) {
    tracePointer(IPAPointerTraceReceive,0,0);
    wakeInput();
}

void ipa_observe_pointer(void) {
    const uint64_t enabled = ipa_bridge(IPAPointerEnabled,0,0,0);
    if (!enabled) return;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *io = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY);
        void *bks = dlopen("/System/Library/PrivateFrameworks/BackBoardServices.framework/BackBoardServices", RTLD_LAZY);
#define LOAD_HID(target, library, name) do { \
    if (!(library) || !((target) = dlsym((library),(name)))) { \
        ipa_bridge(2,(uintptr_t)(name),0,0); return; \
    } \
} while (0)
        LOAD_HID(handEvent,io,"IOHIDEventCreateDigitizerEvent");
        LOAD_HID(fingerEvent,io,"IOHIDEventCreateDigitizerFingerEvent");
        LOAD_HID(setField,io,"IOHIDEventSetIntegerValue");
        LOAD_HID(setFloat,io,"IOHIDEventSetFloatValue");
        LOAD_HID(appendEvent,io,"IOHIDEventAppendEvent");
        LOAD_HID(setContext,bks,"BKSHIDEventSetDigitizerInfo");
#undef LOAD_HID
        CFMachPortContext context = {0};
        application = [objc_lookUpClass("UIApplication") sharedApplication];
        fetchLoop = [application respondsToSelector:@selector(_eventFetchRunLoop)] ? [application _eventFetchRunLoop] : NULL;
        if (!fetchLoop) fetchLoop = CFRunLoopGetMain();
        CFMachPortRef port = CFMachPortCreate(NULL,receivePointer,&context,NULL);
        CFRunLoopSourceRef source = port ? CFMachPortCreateRunLoopSource(NULL,port,0) : NULL;
        CFRunLoopSourceContext delivery = { .perform = deliverNextPointer };
        deliverySource = CFRunLoopSourceCreate(NULL,LONG_MAX,&delivery);
        if (!source || !deliverySource || !ipa_bridge(IPAPointerSubscribe,CFMachPortGetPort(port),0,0)) {
            ipa_bridge(2,(uintptr_t)"UIWindow pointer Mach source registration",0,0);
        } else {
            IPADisplayConfig config = {};
            ipa_bridge(1,(uintptr_t)&config,sizeof config,0);
            if (config.refresh_hz && round(120.0 / config.refresh_hz) == 2)
                pairedRefresh = config.refresh_hz;
            pointerTraceCapabilities = ipa_bridge(IPAPointerTraceEnabled,0,0,0);
            CFRunLoopAddSource(fetchLoop,deliverySource,kCFRunLoopCommonModes);
            CFRunLoopAddSource(fetchLoop,source,kCFRunLoopCommonModes);
            // UIKit can background the App without a Windows focus change.
            // End even an unsampled hand on its owning window thread. Older
            // hosts ignore the optional argument of the enabled query.
            [NSNotificationCenter.defaultCenter addObserverForName:@"UIApplicationDidEnterBackgroundNotification"
                object:application queue:nil usingBlock:^(NSNotification *note) {
                    ipa_bridge(IPAPointerEnabled,IPAPointerCancel,0,0);
                }];
            ipa_observe_keyboard();
            if (enabled & IPADropAvailable) ipa_observe_drop();
        }
        if (deliverySource) CFRelease(deliverySource);
        if (source) CFRelease(source);
        if (port) CFRelease(port);
    });
}
