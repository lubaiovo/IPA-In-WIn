// The host supplies one mouse contact. UIKitCore 21D61's UIApplication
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
#include "pointer_bridge.h"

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
static void (*appendEvent)(HIDEvent,HIDEvent,uint32_t);
static void (*setContext)(HIDEvent,uint32_t,uint8_t,uint8_t,CFStringRef,CFTimeInterval,float);
static __weak UIWindow *contactWindow;
extern NSArray<UIWindow *> *ipa_visible_windows(void);
extern UIWindow *ipa_base_window(void);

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
// mapping after layout so the input thread can submit moves during rendering.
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
    UIWindow *target = contactWindow;
    if (target && (window == target || window == ipa_base_window())) updateGeometry();
}

static void enqueue(IPAPointerEvent packet, unsigned context, CGPoint point) {
    if (!context) return;
    const bool touching = packet.phase == IPAPointerDown || packet.phase == IPAPointerMove;
    uint32_t mask = packet.phase == IPAPointerMove ? 4 : 2 | 32; // position, touch, identity
    if (packet.phase == IPAPointerCancel) mask |= 128;
    HIDEvent hand = handEvent(NULL,packet.timestamp,3,0,0,mask,0,0,0,0,0,0,0,touching,0);
    HIDEvent finger = fingerEvent(NULL,packet.timestamp,2,2,mask,point.x,point.y,0,0,0,touching,touching,0);
    if (!hand || !finger) {
        ipa_bridge(2,(uintptr_t)"digitizer event or UIWindow context",0,0);
    } else {
        setField(hand,(11u << 16) + 25,1); // DigitizerIsDisplayIntegrated
        appendEvent(hand,finger,0);
        setContext(hand,context,0,0,NULL,0,0);
        tracePointer(IPAPointerTraceHidEnter,packet.timestamp,packet.phase);
        [application _enqueueHIDEvent:hand];
        tracePointer(IPAPointerTraceHidReturn,packet.timestamp,packet.phase);
    }
    if (finger) CFRelease(finger);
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
    UIWindow *target = contactWindow;
    unsigned context = base && target ? target._contextId : 0;
    CGPoint point = context ? contextPoint(target,base,area,packet.x,packet.y) : CGPointZero;
    if (packet.phase == IPAPointerUp || packet.phase == IPAPointerCancel) contactWindow = nil;
    updateGeometry();
    tracePointer(IPAPointerTraceMainConverted,packet.timestamp,packet.phase);
    tracePointer(IPAPointerTraceFetchScheduled,packet.timestamp,packet.phase);
    CFRunLoopPerformBlock(fetchLoop,kCFRunLoopCommonModes,^{
        tracePointer(IPAPointerTraceFetchEnter,packet.timestamp,packet.phase);
        enqueue(packet,context,point);
        mainDeliveryPending = NO;
        tracePointer(IPAPointerTracePendingCleared,packet.timestamp,packet.phase);
        wakeInput();
    });
    CFRunLoopWakeUp(fetchLoop);
}

// Submit one HID sample per iteration of UIKit's fetch loop. Serialize the
// contact boundaries with main-thread hit tests and non-affine conversions.
static void deliverNextPointer(void *info) {
    tracePointer(IPAPointerTraceDeliveryEnter,0,0);
    IPAPointerEvent packet;
    if (mainDeliveryPending) {
        tracePointer(IPAPointerTracePending,0,0);
        return;
    }
    if (!ipa_bridge(IPAPointerNext,(uintptr_t)&packet,sizeof packet,0)) {
        tracePointer(IPAPointerTraceEmpty,0,0);
        return;
    }
    tracePointer(IPAPointerTraceDequeued,packet.timestamp,packet.phase);
    pthread_mutex_lock(&geometryLock);
    PointerGeometry g = geometry;
    pthread_mutex_unlock(&geometryLock);
    if (packet.phase != IPAPointerMove || !g.affine) {
        mainDeliveryPending = YES;
        tracePointer(IPAPointerTraceMainScheduled,packet.timestamp,packet.phase);
        CFRunLoopPerformBlock(CFRunLoopGetMain(),kCFRunLoopCommonModes,^{ deliverOnMain(packet); });
        CFRunLoopWakeUp(CFRunLoopGetMain());
        return;
    }
    CGPoint point = CGPointMake(g.origin.x + packet.x*(g.right.x-g.origin.x) + packet.y*(g.bottom.x-g.origin.x),
                                g.origin.y + packet.x*(g.right.y-g.origin.y) + packet.y*(g.bottom.y-g.origin.y));
    enqueue(packet,g.context,point);
    wakeInput();
}

static void receivePointer(CFMachPortRef port, void *message, CFIndex size, void *info) {
    tracePointer(IPAPointerTraceReceive,0,0);
    wakeInput();
}

void ipa_observe_pointer(void) {
    if (!ipa_bridge(IPAPointerEnabled,0,0,0)) return;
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
            pointerTraceCapabilities = ipa_bridge(IPAPointerTraceEnabled,0,0,0);
            CFRunLoopAddSource(fetchLoop,deliverySource,kCFRunLoopCommonModes);
            CFRunLoopAddSource(fetchLoop,source,kCFRunLoopCommonModes);
        }
        if (deliverySource) CFRelease(deliverySource);
        if (source) CFRelease(source);
        if (port) CFRelease(port);
    });
}
