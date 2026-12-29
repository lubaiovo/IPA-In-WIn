// Render-server slots across processes (slot_bridge.h).
//
// A daemon that plays video for an app (mediaplaybackd) puts each video's
// CAImageQueue in a slot of its render context: 21D61 MediaToolbox
// FPSupport_EnsureCAImageQueue (0x1989fbe94) calls CAImageQueueCreate,
// -[CAContext createSlot] and -[CAContext setObject:forSlot:] on the context of
// fpSupport_getContext (0x1989fc034), +[CAContext remoteContext] in a process
// that is not the render server. The app's FigVideoLayer shows the slot through
// a CASlotProxy, and on a device the render server draws the queue's current
// image there and tells the producer which images it may take back.
//
// Here no process is the render server. The daemon gets the local context an
// app gets (CAContext.m), and the shared memory of each queue it puts in a slot
// is published to the runner. The app's compositor maps that memory, chooses
// the image for the current time as a render server consumer does, and draws it
// where the CASlotProxy is.
//
// pasted draws the paste buttons of an app (UIPasteControl, and the bar above
// the keyboard of an iPad), so that the app cannot disguise them: 21D61
// UIKitServices -[UISSlotRemoteContent initWithContentSize:contentScale:
// localImage:toLayerContext:] (0x196a82364) puts the image in a slot of a
// remote context, and -[UISSlotMachine remoteContentForLayerContextWithId:
// style:tag:] hands the slot to the context of the app. Such an image is
// published as a queue that has one image, which stays the displayed one.
#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#import <CoreVideo/CoreVideo.h>
#import <IOSurface/IOSurfaceRef.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <mach/mach.h>
#include <os/lock.h>
#include "slot_bridge.h"

extern uint64_t ipa_bridge(uint64_t, uint64_t, uint64_t, uint64_t);

BOOL ipa_image_queue(id contents);
static void unsupported(const char *name) {
    ipa_bridge(2, (uintptr_t)name, 0, 0);
}

// The queue's shared memory (CA::Render::Shmem data, _CAShmemImageQueue):
//   +0x10  u32  generation; older images are stale (CAImageQueueGetUnconsumedImageCount 0x18964a8b0)
//   +0x98  two banks of media timing, 0x30 bytes each, selected by +0xf8
//          (CAImageQueueSetMediaTimingClamped 0x1894eb674): host time, rate,
//          media offset, duration, lower and upper clamp (doubles)
//   +0xf8  u32  bank in bit 0; bit 31 while a reader holds it
//   +0x1c0 the images, 0x98 bytes each (CAImageQueueCreate_ 0x1894dae9c sizes
//          the memory 0x1c0 + capacity * 0x98):
//          +0x00 double media time, +0x38 IOSurface ID, +0x3c state,
//          +0x40 generation, +0x44 nonzero while the image is in the queue,
//          +0x64 sequence (CAImageQueueCopyDisplayedIOSurface 0x189649848)
enum : uint32_t {
    kQueued = 0,             // inserted, not yet shown
    kDisplayed = 0x11111111, // the picture on the screen
    kConsumed = 0x22222222,  // replaced or skipped: the producer collects it
    kStale = 0x33333333,     // of an older generation: the producer collects it
};
static const size_t kImages = 0x1c0, kImageSize = 0x98;

static inline uint8_t *image(uint8_t *queue, uint32_t i) { return queue + kImages + (size_t)i * kImageSize; }
static inline _Atomic uint32_t *word(uint8_t *at) { return (_Atomic uint32_t *)at; }
static inline BOOL transition(uint8_t *entry, uint32_t from, uint32_t to) {
    return atomic_compare_exchange_strong(word(entry + 0x3c), &from, to);
}

// ---------------------------------------------------------------- the daemon

static IMP g_local_context, g_set_object, g_delete_slot, g_commit;

// The daemon's other way to show pictures: a context of its own for each AVSampleBufferDisplayLayer of an app, which the
// layer names in a CALayerHost. 21D61 MediaToolbox vq_SetProperty (kFigVideoQueueProperty_MakeCAContextForRemoteHost,
// 0x198ff1970) takes +[CAWindowServer contextWithOptions:], a remote context in a process that is not the render server;
// its layer holds one whose contents are the CAImageQueue itself (vq_setupVideoLayer 0x198ff3a00), in no slot. The queue
// gets one here, and the place of the picture goes to the app like that of a video in WebKit's GPU process.
@interface IPASharedContext : NSObject { @public
    __weak id context;
    uint32_t name, slot;     // the CAContext's ID; the slot that stands for its queue
    const void *queue;
    IPARemotePlane plane;    // as published
} @end
@implementation IPASharedContext @end
static NSMutableArray<IPASharedContext *> *shared; // by @synchronized (IPASharedContext.class)

static id daemonRemoteContext(id self, SEL cmd, NSDictionary *options) {
    id context = ((id (*)(id, SEL, NSDictionary *))g_local_context)(self, sel_registerName("localContextWithOptions:"), options);
    if (!context) return nil;
    IPASharedContext *entry = [IPASharedContext new];
    entry->context = context;
    entry->name = ((uint32_t (*)(id, SEL))objc_msgSend)(context, sel_registerName("contextId"));
    entry->plane.queue = 1;
    ipa_bridge(IPARemotePublish, entry->name, (uintptr_t)&entry->plane, sizeof entry->plane);
    @synchronized (IPASharedContext.class) { [shared addObject:entry]; }
    return context;
}

static IOSurfaceRef surfaceOfImage(CGImageRef picture) {
    const size_t w = CGImageGetWidth(picture), h = CGImageGetHeight(picture);
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)@{
        (__bridge NSString *)kIOSurfaceWidth: @(w), (__bridge NSString *)kIOSurfaceHeight: @(h),
        (__bridge NSString *)kIOSurfaceBytesPerElement: @4, (__bridge NSString *)kIOSurfacePixelFormat: @((uint32_t)'BGRA')});
    if (!surface) return NULL;
    IOSurfaceLock(surface, 0, NULL);
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef context = CGBitmapContextCreate(IOSurfaceGetBaseAddress(surface), w, h, 8, IOSurfaceGetBytesPerRow(surface), space,
                                                 kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
    CGColorSpaceRelease(space);
    if (context) {
        CGContextSetBlendMode(context, kCGBlendModeCopy);
        CGContextDrawImage(context, CGRectMake(0, 0, w, h), picture);
        CGContextRelease(context);
    }
    IOSurfaceUnlock(surface, 0, NULL);
    if (context) return surface;
    CFRelease(surface);
    return NULL;
}

// The memory of a queue with this image, for the reader below (advance). The slot belongs to the context of the app
// from now on, and this process is not told when the app is done with it: the last pictures are kept, more than one
// app shows at a time.
static uint8_t *queueOfPicture(uint32_t slot, CFTypeRef object, uint64_t *size) {
    static struct { uint32_t slot; IOSurfaceRef surface; vm_address_t memory; } kept[256];
    static unsigned next;
    IOSurfaceRef surface = CFGetTypeID(object) == IOSurfaceGetTypeID() ? (IOSurfaceRef)CFRetain(object)
                                                                       : surfaceOfImage((CGImageRef)object);
    vm_address_t memory = 0;
    if (!surface || vm_allocate(mach_task_self(), &memory, vm_page_size, VM_FLAGS_ANYWHERE) != KERN_SUCCESS) {
        if (surface) CFRelease(surface);
        return NULL;
    }
    uint8_t *queue = (uint8_t *)memory, *entry = image(queue, 0);
    const double timing[] = {0, 1, 0, INFINITY, -INFINITY, INFINITY};
    memcpy(queue + 0x98, timing, sizeof timing);
    *(uint32_t *)(entry + 0x38) = IOSurfaceGetID(surface);
    *(uint32_t *)(entry + 0x3c) = kDisplayed;
    *(uint32_t *)(entry + 0x44) = 1;
    static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
    os_unfair_lock_lock(&lock);
    typeof(kept[0]) *place = &kept[next++ % (sizeof kept / sizeof kept[0])];
    if (place->surface) {
        ipa_bridge(IPASlotRemove, place->slot, 0, 0);
        vm_deallocate(mach_task_self(), place->memory, vm_page_size);
        CFRelease(place->surface);
    }
    place->slot = slot;
    place->surface = surface;
    place->memory = memory;
    os_unfair_lock_unlock(&lock);
    *size = kImages + kImageSize;
    return queue;
}

// _CAImageQueue: +0x30 its CA::Render::Shmem, which keeps the size at +0x10 and
// the memory at +0x18 (CA::Render::Shmem::new_shmem(size) 0x1894a3834).
static void publish(uint32_t slot, CFTypeRef object) {
    if (!object) { ipa_bridge(IPASlotRemove, slot, 0, 0); return; }
    uint64_t size = 0;
    mach_vm_address_t data = 0;
    const CFTypeID type = CFGetTypeID(object);
    if (type == CGImageGetTypeID() || type == IOSurfaceGetTypeID()) {
        data = (mach_vm_address_t)queueOfPicture(slot, object, &size);
        if (!data) { unsupported("the image of a render slot"); return; }
    } else {
        if (!ipa_image_queue((__bridge id)object)) {
            static char text[200];
            snprintf(text, sizeof text, "-[CAContext setObject:forSlot:] with a %s, not an image or a CAImageQueue",
                     object_getClassName((__bridge id)object));
            unsupported(text);
            return;
        }
        const uint8_t *shmem = *(const uint8_t *const *)((const uint8_t *)object + 0x30);
        if (!shmem) { unsupported("CAImageQueue without shared memory in a slot"); return; }
        size = *(const uint64_t *)(shmem + 0x10);
        data = *(const uint64_t *)(shmem + 0x18);
    }
    memory_object_size_t entrySize = size;
    mach_port_t entry = MACH_PORT_NULL;
    const kern_return_t kr = mach_make_memory_entry_64(mach_task_self(), &entrySize, data,
                                                       VM_PROT_READ | VM_PROT_WRITE | MAP_MEM_VM_SHARE, &entry, MACH_PORT_NULL);
    if (kr != KERN_SUCCESS || entrySize < size) { unsupported("memory entry of a CAImageQueue"); return; }
    if (ipa_bridge(IPASlotPublish, slot, entry, size) != KERN_SUCCESS) {
        mach_port_deallocate(mach_task_self(), entry);
        unsupported("render slot publication");
    }
}

static void setObjectForSlot(id self, SEL cmd, id object, uint32_t slot) {
    ((void (*)(id, SEL, id, uint32_t))g_set_object)(self, cmd, object, slot);
    publish(slot, (__bridge CFTypeRef)object);
}

// The slot of a queue that is the contents of a layer.
static uint32_t slotOfQueue(IPASharedContext *entry, id contents) {
    const void *queue = (__bridge const void *)contents;
    if (entry->queue != queue) {
        // viewFor caches the mapping by slot. Replacing the memory entry
        // under the same name leaves a visible host sampling the old queue
        // indefinitely, even when the new queue has different dimensions.
        const uint32_t slot = ((uint32_t (*)(id, SEL))objc_msgSend)(entry->context, sel_registerName("createSlot"));
        if (!slot) { unsupported("creating a render slot for a sample buffer layer"); return 0; }
        publish(slot, queue);
        entry->slot = slot;
        entry->queue = queue;
    }
    return entry->slot;
}

static void collectPlane(CALayer *layer, CALayer *root, CGRect clip, float opacity, IPARemotePlane *plane, IPASharedContext *entry);

static void tracePlane(uint32_t name, const IPARemotePlane *plane) {
    if (ipa_bridge(13,0,0,0)) fprintf(stderr,"[ca-share] context=%u slot=%u bounds=%.3f,%.3f %.3fx%.3f root=%.2fx%.2f clip=%.3f,%.3f,%.3f,%.3f\n",
        name,plane->slot,plane->x,plane->y,plane->w,plane->h,plane->width,plane->height,plane->left,plane->top,plane->right,plane->bottom);
}

// FigVideoQueue changes its layers in explicit transactions on its own threads.
static void daemonCommit(id self, SEL cmd) {
    ((void (*)(id, SEL))g_commit)(self, cmd);
    @synchronized (IPASharedContext.class) {
        for (NSUInteger i = shared.count; i--;) @autoreleasepool {
            IPASharedContext *entry = shared[i];
            id context = entry->context;
            CALayer *root = ((id (*)(id, SEL))objc_msgSend)(context, sel_registerName("layer"));
            const uint32_t prior = entry->slot;
            IPARemotePlane plane = {0};
            if (root && !CGRectIsEmpty(root.bounds)) collectPlane(root, root, root.bounds, 1, &plane, entry);
            plane.queue = context != nil;
            if (memcmp(&plane, &entry->plane, sizeof plane)) {
                tracePlane(entry->name, &plane);
                ipa_bridge(IPARemotePublish, entry->name, (uintptr_t)&plane, sizeof plane);
                entry->plane = plane;
            }
            // Publish the new plane before withdrawing its predecessor.
            if (prior && prior != entry->slot)
                ((void (*)(id, SEL, uint32_t))objc_msgSend)(context, sel_registerName("deleteSlot:"), prior);
            if (context) continue;
            if (entry->slot) ipa_bridge(IPASlotRemove, entry->slot, 0, 0);
            [shared removeObjectAtIndex:i];
        }
    }
}

static void deleteSlot(id self, SEL cmd, uint32_t slot) {
    ((void (*)(id, SEL, uint32_t))g_delete_slot)(self, cmd, slot);
    ipa_bridge(IPASlotRemove, slot, 0, 0);
}

void ipa_install_render_slot_daemon(void) {
    Class context = objc_lookUpClass("CAContext");
    if (!context) return; // a process without QuartzCore
    Method remote = class_getClassMethod(context, sel_registerName("remoteContextWithOptions:"));
    Method local = class_getClassMethod(context, sel_registerName("localContextWithOptions:"));
    Method set = class_getInstanceMethod(context, sel_registerName("setObject:forSlot:"));
    Method remove = class_getInstanceMethod(context, sel_registerName("deleteSlot:"));
    Method commit = class_getClassMethod(objc_lookUpClass("CATransaction"), sel_registerName("commit"));
    if (!remote || !local || !set || !remove || !commit) {
        unsupported("CAContext slots in a render-slot daemon");
        return;
    }
    shared = [NSMutableArray array];
    g_local_context = method_getImplementation(local);
    method_setImplementation(remote, (IMP)daemonRemoteContext);
    g_commit = method_setImplementation(commit, (IMP)daemonCommit);
    g_set_object = method_setImplementation(set, (IMP)setObjectForSlot);
    g_delete_slot = method_setImplementation(remove, (IMP)deleteSlot);
}

// ------------------------------------------------------------------- the app


typedef struct SlotView {
    struct SlotView *next;
    uint32_t slot;
    uint8_t *queue;          // the queue's shared memory, mapped here
    uint64_t size;
    uint32_t capacity;
    uint32_t shown;          // the surface of the displayed image, 0 for none
    uint32_t imageSurface, imageSeed;
    CGImageRef image;        // of imageSurface at imageSeed
    unsigned drawn;          // the compositor frame that last drew the slot
    BOOL advanced;
    double rate, shift;      // the local time of its layer (IPARemotePlane)
    CFTypeRef localQueue;
    uint64_t buffer;
    uint32_t queued, seed, queueSerial;
    size_t width, height;
    BOOL direct;
    struct { uint32_t id; IOSurfaceRef surface; } surfaces[12]; // the producer's, imported
    unsigned nextSurface;
} SlotView;

// Each published CAImageQueue is independent. A frame can reference many
// proxies at once (and still retain the previous frame until end_frame).
// Nodes have stable addresses across imports, including during decoding.
static SlotView *views;
static unsigned viewCount, frame, drawSerial;
static BOOL composing;

static void traceSlots(const char *event, uint32_t slot) {
    static int enabled = -1;
    if (enabled < 0) {
        const char *value = getenv("IPA_TRACE_RENDER_SLOTS");
        enabled = value && value[0] == '1' && !value[1];
    }
    if (enabled) fprintf(stderr, "[render-slot] %s frame=%u slot=%u live=%u\n", event, frame, slot, viewCount);
}

// The slots of this process that stand in for the daemon's (ipa_slot_compose).
typedef struct SlotName {
    struct SlotName *next;
    uint32_t local, remote, context; // the CAContext of the window that shows it
    uint32_t surface, seed;          // what the slot holds
    uint32_t queueSerial;
} SlotName;
static SlotName *names;

static Class slotProxyClass;
static ptrdiff_t proxyOffset = -1;

// -[CASlotProxy initWithName:] (0x1894ec1bc): _proxy is a render object of
// type 0x2b with the slot at +0x10.
static uint32_t *proxyName(id contents) {
    if (!slotProxyClass) {
        slotProxyClass = objc_lookUpClass("CASlotProxy");
        Ivar proxy = slotProxyClass ? class_getInstanceVariable(slotProxyClass, "_proxy") : NULL;
        if (proxy) proxyOffset = ivar_getOffset(proxy);
    }
    if (!contents || !slotProxyClass || proxyOffset < 0 || ![contents isKindOfClass:slotProxyClass]) return NULL;
    uint8_t *object = *(uint8_t *const *)((const uint8_t *)(__bridge void *)contents + proxyOffset);
    return object ? (uint32_t *)(object + 0x10) : NULL;
}
static BOOL proxySlot(id contents, uint32_t *slot) {
    const uint32_t *name = proxyName(contents);
    if (!name) return NO;
    *slot = *name;
    for (const SlotName *n = names; n; n = n->next) if (n->local == *slot) *slot = n->remote;
    return *slot != 0;
}

// A service that loads the Metal driver may itself host an AVPlayerLayer.
// 21D61's CAContext.layer contains a CASlotProxy and the other task's
// CALayerHost.contextId names this context (the two IDs and layer trees are
// visible in the independent inline video probe). Keep the media queue in
// the producer; propagate its placement through this level of indirection.
@interface NSObject (IPARenderContext)
- (unsigned)contextId;
- (CALayer *)layer;
- (id)context; // CALayer's
- (BOOL)inheritsTiming; // CALayer's
@end

// The renderer asks an image queue for the picture of its layer's local time, not of the host's (CAShmemImageQueueUpdate
// 0x1894b38a0 maps the time through the layer's CA::Render::Timing list; 0x1894076bc: (t - beginTime) * speed + timeOffset).
// A sample buffer layer depends on it: its queue has no timing of its own (piqca_updateImageQueueTimingFields 0x198d0c048,
// without kFigImageQueueProperty_EnableImageQueueTiming), and figlayersync_setLayerTimingToMoment (0x198a69004) gives the
// layer the time of the video instead. By the host's time every picture is late, and a movie runs as fast as it decodes.
static void layerTime(CALayer *layer, double *rate, double *shift) {
    *rate = 1;
    *shift = 0;
    for (CALayer *p = layer; p; p = p.superlayer) {
        const double speed = p.speed;
        *shift += *rate * (p.timeOffset - p.beginTime * speed);
        *rate *= speed;
        if (![(id)p inheritsTiming]) break;
    }
}

static CGRect planeClip(const IPARemotePlane *p, CGPoint origin);
static CGRect planePicture(const IPARemotePlane *p);

static void collectPlane(CALayer *layer, CALayer *root, CGRect clip, float opacity, IPARemotePlane *plane, IPASharedContext *entry) {
    if (layer.hidden || layer.opacity <= 0) return;
    const CGRect bounds = root.bounds;
    const CGPoint origin = root.frame.origin; // a context places its root as any layer is placed
    CGRect frameRect = [layer convertRect:layer.bounds toLayer:root];
    if (layer.masksToBounds) clip = CGRectIntersection(clip, frameRect);
    if (CGRectIsEmpty(clip)) return;
    opacity *= layer.opacity;
    uint32_t slot;
    id contents = layer.contents;
    BOOL found = proxySlot(contents, &slot) || (entry && ipa_image_queue(contents) && (slot = slotOfQueue(entry, contents)));
    // A remote context can itself host a sample buffer layer. Its queue
    // belongs to the inner context. Map the picture and clip through the
    // host (even one with empty bounds), just as composeRemote would.
    IPARemotePlane child = {0};
    if (!entry && !found && [layer isKindOfClass:objc_lookUpClass("CALayerHost")]) {
        const uint32_t name = [(id)layer contextId];
        if (name) ipa_bridge(IPARemoteCopy, name, (uintptr_t)&child, sizeof child);
        if (child.slot) {
            const CGRect area = planeClip(&child, layer.bounds.origin);
            clip = CGRectIntersection(clip, [layer convertRect:area toLayer:root]);
            if (CGRectIsEmpty(clip)) return;
            const CGRect picture = CGRectOffset(planePicture(&child), area.origin.x, area.origin.y);
            frameRect = [layer convertRect:picture toLayer:root];
            opacity *= child.opacity;
            slot = child.slot;
            found = YES;
        }
    }
    if (found && !CGRectIsEmpty(frameRect)) {
        if (plane->slot) { unsupported("multiple image queues in one remote CAContext"); return; }
        for (CALayer *p=layer; p; p=p.superlayer) {
            const CATransform3D t = p.transform;
            const CATransform3D s = p.sublayerTransform;
            if (!CATransform3DIsAffine(t) || t.m12 || t.m21 || t.m11<=0 || t.m22<=0 || p.mask ||
                (p.masksToBounds && p.cornerRadius) || p.geometryFlipped ||
                !CATransform3DIsAffine(s) || s.m12 || s.m21 || s.m11<=0 || s.m22<=0) {
                unsupported("nonrectangular remote video transform or mask"); return;
            }
            if (p == root) break;
        }
        *plane = (IPARemotePlane){slot, opacity,
            (CGRectGetMinX(frameRect)-bounds.origin.x+origin.x)/bounds.size.width,
            (CGRectGetMinY(frameRect)-bounds.origin.y+origin.y)/bounds.size.height,
            frameRect.size.width/bounds.size.width, frameRect.size.height/bounds.size.height,
            (CGRectGetMinX(clip)-bounds.origin.x+origin.x)/bounds.size.width,
            (CGRectGetMinY(clip)-bounds.origin.y+origin.y)/bounds.size.height,
            (CGRectGetMaxX(clip)-bounds.origin.x+origin.x)/bounds.size.width,
            (CGRectGetMaxY(clip)-bounds.origin.y+origin.y)/bounds.size.height,
            bounds.size.width, bounds.size.height, 1, 0};
        if (child.slot) {
            // The inner context has its own timing root.
            plane->rate = child.rate;
            plane->shift = child.shift;
        } else layerTime(layer, &plane->rate, &plane->shift);
    }
    for (CALayer *child in layer.sublayers) collectPlane(child,root,clip,opacity,plane,entry);
}

void ipa_share_remote_context(id context) {
    const uint32_t name = [context contextId];
    if (!name) { unsupported("remote CAContext without a contextId"); return; }
    __weak id owner = context;
    __block IPARemotePlane prior = {0};
    dispatch_async(dispatch_get_main_queue(), ^{
        // Inspect the model after CA's transaction commit. A steady picture
        // needs no producer timer: the consumer advances the queue itself.
        CFRunLoopObserverRef observer = CFRunLoopObserverCreateWithHandler(NULL,
            kCFRunLoopBeforeWaiting | kCFRunLoopExit, YES, INT_MAX,
            ^(CFRunLoopObserverRef observer, CFRunLoopActivity activity) {
            @autoreleasepool {
            id current = owner;
            CALayer *root = [current layer];
            IPARemotePlane plane = {0};
            if (root && !CGRectIsEmpty(root.bounds)) collectPlane(root,root,root.bounds,1,&plane,nil);
            if (memcmp(&plane,&prior,sizeof plane)) {
                tracePlane(name, &plane);
                ipa_bridge(IPARemotePublish,name,(uintptr_t)&plane,sizeof plane);
                prior = plane;
            }
            if (!current) CFRunLoopObserverInvalidate(observer);
            }
        });
        if (!observer) { unsupported("creating CAContext commit observer"); return; }
        CFRunLoopAddObserver(CFRunLoopGetMain(), observer, kCFRunLoopCommonModes);
        CFRelease(observer);
    });
}

// The video of a CALayerHost in the windows that QuartzCore's renderer draws:
// the first sublayer of the host, with the video's layer in it. The bitmap
// path draws the plane itself and leaves these out (ipa_slot_stand_in).
@interface IPASlotPlane : CALayer
@end
@implementation IPASlotPlane
@end
BOOL ipa_slot_stand_in(CALayer *layer) { return object_getClass(layer) == IPASlotPlane.class; }

typedef struct RemoteView {
    struct RemoteView *next;
    uint32_t context;
    const void *host;        // the CALayerHost, for its identity
    unsigned drawn;
    IPARemotePlane plane;
    CFTypeRef standIn;       // its IPASlotPlane, retained
    uint32_t surface, seed;  // what the stand-in shows
    CFTimeInterval apart;    // since when the two sizes differ, 0 when they agree
} RemoteView;
static RemoteView *remoteViews;

static BOOL resolveRemote(RemoteView *view) {
    IPARemotePlane plane = {0};
    ipa_bridge(IPARemoteCopy, view->context, (uintptr_t)&plane, sizeof plane);
    if (!memcmp(&plane,&view->plane,sizeof plane)) return NO;
    view->plane = plane;
    return YES;
}

static RemoteView *remoteView(CALayer *layer) {
    static Class host;
    if (!host) host = objc_lookUpClass("CALayerHost");
    if (!host || ![layer isKindOfClass:host]) return NULL;
    // WebKit keeps an empty host in
    // every web view, for its processes to follow the view's visibility
    // (WKVisibilityPropagationView).
    const BOOL empty = CGRectIsEmpty(layer.bounds);
    const uint32_t context = [(id)layer contextId];
    if (!context) return NULL;
    const void *model = (__bridge const void *)(layer.modelLayer ?: layer);
    for (RemoteView *item = remoteViews; item; item=item->next)
        if (item->context == context && item->host == model) return empty && !item->plane.queue ? NULL : item;
    if (!composing) return NULL;
    if (empty) {
        // The render server draws a hosted context whatever the bounds of the host are. That of a sample buffer layer keeps
        // the size that the layer had with its first sample (_setContentLayerOnFigVideoQueue: 0x1994f6ee8), which is none
        // when the App gives it a frame later.
        IPARemotePlane plane = {0};
        ipa_bridge(IPARemoteCopy, context, (uintptr_t)&plane, sizeof plane);
        if (!plane.queue) return NULL;
    }
    RemoteView *item = calloc(1,sizeof *item);
    if (!item) { unsupported("allocating a remote layer view"); return NULL; }
    item->context = context;
    item->host = model;
    item->next = remoteViews;
    remoteViews = item;
    resolveRemote(item);
    return item;
}

static SlotView *viewFor(uint32_t slot) {
    for (SlotView *view = views; view; view = view->next)
        if (view->slot == slot) return view;
    uint64_t size = 0;
    const mach_port_t entry = (mach_port_t)ipa_bridge(IPASlotCopy, slot, (uintptr_t)&size, 0);
    if (!entry) return NULL; // a slot of this process, or of no process
    if (size < kImages + kImageSize || (size - kImages) / kImageSize > UINT32_MAX) {
        mach_port_deallocate(mach_task_self(), entry);
        unsupported("render slot size");
        return NULL;
    }
    vm_address_t address = 0;
    const kern_return_t kr = vm_map(mach_task_self(), &address, size, 0, VM_FLAGS_ANYWHERE, entry, 0, FALSE,
                                         VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE);
    mach_port_deallocate(mach_task_self(), entry);
    if (kr != KERN_SUCCESS) { unsupported("mapping a render slot's image queue"); return NULL; }
    SlotView *view = malloc(sizeof *view);
    if (!view) {
        vm_deallocate(mach_task_self(), address, size);
        unsupported("allocating a render slot view");
        return NULL;
    }
    *view = (SlotView){.next = views, .slot = slot, .queue = (uint8_t *)address, .size = size,
                       .capacity = (uint32_t)((size - kImages) / kImageSize), .drawn = frame - 1, .rate = 1};
    views = view;
    ++viewCount;
    traceSlots("import", slot);
    return view;
}

// The media time the queue's images are stamped in, for a host time: the reader
// of the timing banks in CAXPCImageQueueReceiverCreateSampleForTime
// (0x18964cb64..0x18964cbe0).
static double mediaTime(uint8_t *queue, double now, double *speed) {
    _Atomic uint32_t *lock = word(queue + 0xf8);
    atomic_fetch_or(lock, 0x80000000u);
    const uint32_t bank = atomic_load(lock) & 1;
    const double *timing = (const double *)(queue + 0x98 + bank * 0x30);
    const double host = timing[0], rate = timing[1], offset = timing[2], duration = timing[3], lower = timing[4],
                 upper = timing[5];
    atomic_store(lock, bank);
    if (speed) *speed = rate;
    double t = (now - host) * rate + offset;
    if (fabs(duration) < INFINITY) t = fmax(fmin(duration, t), 0);
    if (upper < t) t = upper;
    if (lower > t) t = lower;
    return t;
}

// Shows the image that is due as CAShmemImageQueueCopyImageInfo (0x1894c3850) picks it. Its speed is the queue's times
// the layer's (0x1893d2aac): forward, the latest image whose time has come; backward, the earliest one still ahead; and
// while the clock stands, the nearest one, also of a later time. A layer without a timebase stands at 0, and the pictures
// that an App marks kCMSampleAttachmentKey_DisplayImmediately show there with the times that they have. Bits 7 and 8 of
// the queue's flags name the order instead (forward, backward, nearest), and bit 1 shows the first image early.
// The images that a new one replaces, and the queued ones it passes over, are consumed, and images of an older
// generation stale: CAImageQueueCollect_ (0x1894c6fa4) gives back to the
// producer exactly those two states. Returns the displayed surface.
static uint32_t advance(SlotView *view, double now) {
    uint8_t *queue = view->queue;
    const uint32_t generation = atomic_load(word(queue + 0x10));
    double speed;
    const double t = mediaTime(queue, now * view->rate + view->shift, &speed);
    speed *= view->rate;
    const uint32_t flags = atomic_load(word(queue + 8)), order = flags & 0x180;
    const int way = order == 0x80 ? 1 : order == 0x100 ? -1 : order || speed == 0 ? 0 : speed > 0 ? 1 : -1;
    int next = -1, early = -1;
    double distance = INFINITY, wait = INFINITY;
    uint32_t nextSequence = 0;
    for (uint32_t i = 0; i < view->capacity; ++i) {
        uint8_t *entry = image(queue, i);
        if (!atomic_load(word(entry + 0x44))) continue;
        const uint32_t state = atomic_load(word(entry + 0x3c));
        if (state != kQueued && state != kDisplayed) continue;
        if ((int32_t)(atomic_load(word(entry + 0x40)) - generation) < 0) { transition(entry, kQueued, kStale); continue; }
        // How long ago it was due, in the direction of time.
        const double time = *(const double *)entry, past = way < 0 ? time - t : t - time;
        if (way && !(past >= 0)) {
            if (-past < wait) { wait = -past; early = (int)i; }
            continue;
        }
        // Storage order wraps. As in ipa_image_queue_skip, break ties
        // by insertion sequence and retire the older equal-time images.
        const uint32_t sequence = atomic_load(word(entry + 0x64));
        if (next >= 0 && (fabs(past) > distance || (fabs(past) == distance && (int32_t)(sequence - nextSequence) <= 0))) continue;
        next = (int)i;
        distance = fabs(past);
        nextSequence = sequence;
    }
    if (next < 0 && flags & 2 && early >= 0) {
        next = early;
        nextSequence = atomic_load(word(image(queue, (uint32_t)early) + 0x64));
    }
    if (next >= 0 && transition(image(queue, (uint32_t)next), kQueued, kDisplayed)) {
        const double nextTime = *(const double *)image(queue, (uint32_t)next);
        for (uint32_t i = 0; i < view->capacity; ++i) {
            if ((int)i == next) continue;
            uint8_t *entry = image(queue, i);
            if (!atomic_load(word(entry + 0x44))) continue;
            if (transition(entry, kDisplayed, kConsumed) || !way || atomic_load(word(entry + 0x3c)) != kQueued) continue;
            const double time = *(const double *)entry;
            if ((way > 0 ? time < nextTime : time > nextTime) ||
                (time == nextTime && (int32_t)(atomic_load(word(entry + 0x64)) - nextSequence) < 0))
                transition(entry, kQueued, kConsumed);
        }
    }
    uint32_t shown = 0, sequence = 0;
    for (uint32_t i = 0; i < view->capacity; ++i) {
        uint8_t *entry = image(queue, i);
        if (!atomic_load(word(entry + 0x44)) || atomic_load(word(entry + 0x3c)) != kDisplayed) continue;
        const uint32_t s = atomic_load(word(entry + 0x64));
        if (!shown || (int32_t)(s - sequence) >= 0) { shown = atomic_load(word(entry + 0x38)); sequence = s; }
    }
    return shown;
}

// A layer of this process shows a CAImageQueue itself (EAGLContext puts the
// drawables of a CAEAGLLayer there). QuartzCore's renderer consumes its images
// in a frame; like the render server, this compositor looks for the next one.
//
// CAImageQueueCreate_ registers the type without a lock (21D61 0x1894daef0),
// so when the first queues of a process are made at once, which two videos in
// one page do, some of them have another type ID than CAImageQueueGetTypeID
// says. The class it was registered with is the same one. That is asked only for
// a number that CoreFoundation gave out (CFRuntime.c __CFMaxRuntimeTypes): the
// type ID of an IOSurface is the address of its class, and
// _CFRuntimeGetClassWithTypeID reads far outside its table for that.
BOOL ipa_image_queue(id contents) {
    static CFTypeID (*typeID)(void);
    static const void *(*classOf)(CFTypeID);
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        typeID = dlsym(RTLD_DEFAULT, "CAImageQueueGetTypeID");
        classOf = dlsym(RTLD_DEFAULT, "_CFRuntimeGetClassWithTypeID");
    });
    if (!contents || !typeID || !classOf) return NO;
    const CFTypeID type = CFGetTypeID((__bridge CFTypeRef)contents), known = typeID();
    return type == known || (known && type <= 65535 && classOf(type) == classOf(known));
}
BOOL ipa_image_queue_due(id contents) {
    // _CAImageQueue: +0x28 its capacity (CAImageQueueGetUnconsumedImageCount 0x18964a8b8)
    const uint8_t *object = (const uint8_t *)(__bridge const void *)contents;
    const uint8_t *shmem = *(const uint8_t *const *)(object + 0x30);
    if (!shmem) return NO;
    uint8_t *queue = *(uint8_t *const *)(shmem + 0x18);
    const uint32_t capacity = *(const uint32_t *)(object + 0x28), generation = atomic_load(word(queue + 0x10));
    const double t = mediaTime(queue, CACurrentMediaTime(), NULL);
    for (uint32_t i = 0; i < capacity; ++i) {
        uint8_t *entry = image(queue, i);
        if (atomic_load(word(entry + 0x44)) && atomic_load(word(entry + 0x3c)) == kQueued &&
            (int32_t)(atomic_load(word(entry + 0x40)) - generation) >= 0 && *(const double *)entry <= t) return YES;
    }
    return NO;
}

// The render server takes the newest image at each refresh of the display, however busy the App's threads are, and the
// queued ones before it are consumed. This compositor draws on the App's main thread; while that one is busy, the images
// that no frame will show any more go back here. Without it a thread that draws several OpenGL ES pictures waits its
// whole second for each (native_window_begin_iosurface 0x1895bae34). The newest image stays, the next frame shows it, and
// the last one displayed, which that frame may still read. An image displayed before that one is stale
// (CA::Render::ImageQueue::did_display 0x1894407c8 after the swap; in the App the next frame would say so).
// The queue belongs to a CAEAGLLayer that must live during the call: the layer keeps the native window, whose callback
// (layer_collectable_signal 0x1895ba548) wakes the waiting thread.
void ipa_image_queue_skip(id contents) {
    // _CAImageQueue: +0x10 its lock, +0x28 its capacity
    uint8_t *object = (uint8_t *)(__bridge void *)contents;
    const os_unfair_lock_t lock = (os_unfair_lock_t)(object + 0x10);
    os_unfair_lock_lock(lock);
    const uint8_t *shmem = *(const uint8_t *const *)(object + 0x30);
    uint8_t *queue = shmem ? *(uint8_t *const *)(shmem + 0x18) : NULL;
    const uint32_t capacity = queue ? *(const uint32_t *)(object + 0x28) : 0;
    const uint32_t generation = queue ? atomic_load(word(queue + 0x10)) : 0;
    const double t = queue ? mediaTime(queue, CACurrentMediaTime(), NULL) : 0;
    uint8_t *newest = NULL, *last = NULL;
    BOOL freed = NO;
    for (uint32_t i = 0; i < capacity; ++i) {
        uint8_t *entry = image(queue, i);
        if (!atomic_load(word(entry + 0x44))) continue;
        const uint32_t state = atomic_load(word(entry + 0x3c));
        if (state == kDisplayed) {
            uint8_t *before = entry;
            if (!last) { last = entry; continue; }
            if ((int32_t)(atomic_load(word(entry + 0x64)) - atomic_load(word(last + 0x64))) > 0) { before = last; last = entry; }
            freed |= transition(before, kDisplayed, kStale);
            continue;
        }
        if (state != kQueued) continue;
        if ((int32_t)(atomic_load(word(entry + 0x40)) - generation) < 0) { freed |= transition(entry, kQueued, kStale); continue; }
        const double time = *(const double *)entry;
        if (time > t) continue;
        uint8_t *older = entry;
        if (!newest) { newest = entry; continue; }
        const double other = *(const double *)newest;
        if (time > other || (time == other && (int32_t)(atomic_load(word(entry + 0x64)) - atomic_load(word(newest + 0x64))) > 0)) {
            older = newest;
            newest = entry;
        }
        freed |= transition(older, kQueued, kConsumed);
    }
    os_unfair_lock_unlock(lock);
    // What the render server's message does (_XImageQueueCollectable 0x1894b5c1c, invoke_collectable_callback
    // 0x1894b5db8): +0x60 the callback, +0x68 its argument (CAImageQueueSetCollectableCallback 0x1894db1a8).
    void (*callback)(const void *, void *) = *(void (**)(const void *, void *))(object + 0x60);
    if (freed && callback) callback(object, *(void **)(object + 0x68));
}

// A slot no longer on the screen: as when the render server stops showing a
// queue, its displayed image goes back to the producer. Not the image of a
// queue of one (queueOfPicture): the slot shows it again.
static void retire(SlotView *view) {
    if (view->localQueue) CFRelease(view->localQueue);
    for (uint32_t i = 0; view->capacity > 1 && i < view->capacity; ++i) transition(image(view->queue, i), kDisplayed, kConsumed);
    if (view->image) CGImageRelease(view->image);
    for (unsigned i = 0; i < sizeof view->surfaces / sizeof view->surfaces[0]; ++i)
        if (view->surfaces[i].surface) CFRelease(view->surfaces[i].surface);
    vm_deallocate(mach_task_self(), (vm_address_t)view->queue, view->size);
}

// The render server receives the producer's surfaces as send rights; the
// compositor asks the runner for the one an image names (IPASlotSurface) and
// keeps the last few, which the producer's pool reuses.
static IOSurfaceRef surfaceFor(SlotView *view, uint32_t id) {
    const unsigned count = sizeof view->surfaces / sizeof view->surfaces[0];
    for (unsigned i = 0; i < count; ++i)
        if (view->surfaces[i].id == id && view->surfaces[i].surface) return view->surfaces[i].surface;
    const mach_port_t port = (mach_port_t)ipa_bridge(IPASlotSurface, view->slot, id, 0);
    if (!port) return NULL;
    IOSurfaceRef surface = IOSurfaceLookupFromMachPort(port);
    mach_port_deallocate(mach_task_self(), port);
    if (!surface) return NULL;
    const unsigned at = view->nextSurface++ % count;
    if (view->surfaces[at].surface) CFRelease(view->surfaces[at].surface);
    view->surfaces[at].id = id;
    view->surfaces[at].surface = surface;
    return surface;
}

static void removeStandIn(RemoteView *remote);

// A CGImage of a surface: VideoToolbox converts the decoder's YCbCr pictures
// (VTCreateCGImageFromCVPixelBuffer), as for any CVPixelBuffer.
static CGImageRef pictureOf(IOSurfaceRef surface) {
    static OSStatus (*createImage)(CVPixelBufferRef, CFDictionaryRef, CGImageRef *);
    static CVReturn (*wrap)(CFAllocatorRef, IOSurfaceRef, CFDictionaryRef, CVPixelBufferRef *);
    if (!createImage) {
        dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_LAZY);
        createImage = dlsym(RTLD_DEFAULT, "VTCreateCGImageFromCVPixelBuffer");
        wrap = dlsym(RTLD_DEFAULT, "CVPixelBufferCreateWithIOSurface");
        if (!createImage || !wrap) { unsupported("VTCreateCGImageFromCVPixelBuffer"); return NULL; }
    }
    CVPixelBufferRef buffer = NULL;
    if (wrap(NULL, surface, NULL, &buffer) != kCVReturnSuccess || !buffer) return NULL;
    CGImageRef decoded = NULL;
    createImage(buffer, NULL, &decoded);
    CFRelease(buffer);
    if (!decoded) return NULL;
    // VideoToolbox's image reads the surface when drawn; the producer reuses
    // the surface once the image is consumed, and the compositor's
    // renderInContext: does not draw surface-backed images. Copy the frame.
    const size_t w = CGImageGetWidth(decoded), h = CGImageGetHeight(decoded);
    CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
    CGContextRef context = CGBitmapContextCreate(NULL, w, h, 8, w * 4, space,
                                                 kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGColorSpaceRelease(space);
    CGImageRef picture = NULL;
    if (context) {
        CGContextSetBlendMode(context, kCGBlendModeCopy);
        CGContextDrawImage(context, CGRectMake(0, 0, w, h), decoded);
        picture = CGBitmapContextCreateImage(context);
        CGContextRelease(context);
    }
    CGImageRelease(decoded);
    return picture;
}

// Whether a layer shows a slot that another process published.
BOOL ipa_slot_layer(CALayer *layer) {
    uint32_t slot;
    return (proxySlot(layer.contents, &slot) && viewFor(slot)) || remoteView(layer);
}

// Whether something shows there. A host whose context has no image queue is
// remembered for this frame: ipa_slots_tick sees when it gets one.
BOOL ipa_slot_shown(CALayer *layer, id contents) {
    uint32_t slot;
    if (proxySlot(contents, &slot)) return viewFor(slot) != NULL;
    RemoteView *remote = remoteView(layer);
    if (!remote) return NO;
    if (composing) {
        if (remote->drawn != frame) resolveRemote(remote);
        remote->drawn = frame;
        // The other process took its video down: the host layer stays, its last picture does not.
        if (!remote->plane.slot) removeStandIn(remote);
    }
    return remote->plane.slot != 0;
}

// The picture of the slot a layer shows, NULL when there is none yet. It stays
// valid until the next ipa_slots_tick or ipa_slots_end_frame.
static CGImageRef slotImageLocked(SlotView *view) {
    if (composing) {
        view->drawn = frame;
        ++drawSerial;
    }
    if (!view->advanced) { view->shown = advance(view, CACurrentMediaTime()); view->advanced = YES; }
    if (!view->shown) return NULL;
    IOSurfaceRef surface = surfaceFor(view, view->shown);
    if (!surface) return NULL;
    const uint32_t seed = IOSurfaceGetSeed(surface);
    if (!view->image || view->imageSurface != view->shown || view->imageSeed != seed) {
        CGImageRef picture = pictureOf(surface);
        if (picture) {
            if (view->image) CGImageRelease(view->image);
            view->image = picture;
            view->imageSurface = view->shown;
            view->imageSeed = seed;
        }
    }
    return view->image;
}

static CGImageRef slotImage(SlotView *view) {
    if (!view) return NULL;
    // A UIKit snapshot can read the displayed surface outside present().
    @synchronized ((__bridge id)view->localQueue) { return slotImageLocked(view); }
}

// Where only the main thread advances the queues: not while ipa_slot_updates' blocks can run.
static void followLayer(SlotView *view, const RemoteView *remote) {
    view->rate = remote->plane.rate;
    view->shift = remote->plane.shift;
}

CGImageRef ipa_slot_image(CALayer *layer) {
    uint32_t slot;
    if (proxySlot(layer.contents, &slot)) return slotImage(viewFor(slot));
    RemoteView *remote = remoteView(layer);
    if (!remote) return NULL;
    if (composing) {
        // A CALayerHost layout commit can arrive after the last display
        // tick. Sample the published geometry with the first image of the
        // frame, not just on timer wakeup. All consumers of this context
        // in the same frame must use that same image placement.
        if (remote->drawn != frame) resolveRemote(remote);
        remote->drawn = frame;
        ++drawSerial;
    }
    SlotView *view = remote->plane.slot ? viewFor(remote->plane.slot) : NULL;
    if (view && composing) followLayer(view, remote);
    return slotImage(view);
}

// When a layer is committed, QuartzCore replaces a CASlotProxy in its contents
// with the object that its slot holds then (CA::Render::Context::set_object
// 0x1893ebb1c, Proxy::copy_object, Context::copy_slot 0x1894db518): on a device
// in the render server, whose table has the slots of all processes, and the
// object is the image queue itself. Mirror a live queue in the window's
// context: only the choice of IOSurface changes between commits. One-shot
// pictures and unsupported queue formats still use the surface directly.
extern BOOL ipa_queue_surface(CFTypeRef queue, IOSurfaceRef surface, uint64_t *buffer);
// 'x420', 'xf20': what the software decoder makes of ten bit HEVC (HDR10, HLG).
static BOOL videoFormat(OSType f) { return f == '420v' || f == '420f' || f == 'x420' || f == 'xf20' || f == 'BGRA'; }
static BOOL mirrorPicture(SlotView *view, IOSurfaceRef surface) {
    if (!surface || view->capacity == 1 || view->direct) return NO;
    const OSType format = IOSurfaceGetPixelFormat(surface);
    if (!videoFormat(format)) return NO;
    const size_t width = IOSurfaceGetWidth(surface), height = IOSurfaceGetHeight(surface);
    if (view->localQueue && (width != view->width || height != view->height)) return NO;
    const uint32_t seed = IOSurfaceGetSeed(surface);
    if (view->queued == view->shown && view->seed == seed) return YES;
    if (!view->localQueue) {
        // 21D61 FPSupport_EnsureCAImageQueue 0x1989fbf34, CAImageQueueCreate 0x1894eab44.
        static CFTypeRef (*create)(size_t,size_t,size_t);
        static dispatch_once_t once;
        dispatch_once(&once, ^{ create = dlsym(RTLD_DEFAULT,"CAImageQueueCreate"); });
        if (!create) return NO;
        view->width = width;
        view->height = height;
        view->localQueue = create(width,height,8);
        if (view->localQueue) ++view->queueSerial;
    }
    if (!view->localQueue || !ipa_queue_surface(view->localQueue,surface,&view->buffer)) return NO;
    view->queued = view->shown;
    view->seed = seed;
    return YES;
}

// Called on the main thread after end_frame. The window thread's updates
// finish before settle allows tick, a new scan or retirement of these views.
BOOL ipa_slot_updates(NSMutableArray *updates) {
    for (SlotView *view = views; view; view = view->next) {
        if (view->capacity == 1) continue;
        // All live producers on this display must be sampled together.
        // Otherwise a main-thread tick could recycle a surface mid-draw.
        if (!view->localQueue || view->direct || !view->queued || view->queued != view->shown) return NO;
        [updates addObject:^BOOL(BOOL *changed){
            @synchronized ((__bridge id)view->localQueue) {
                const uint32_t shown = advance(view,CACurrentMediaTime());
                if (shown == view->shown) return YES;
                view->shown = shown;
                // Do not redraw a replaced buffer after advance returned
                // it to the producer. Rebind on the main thread instead.
                if (!shown || !mirrorPicture(view,surfaceFor(view,shown))) {
                    view->direct = YES;
                    return NO;
                }
                *changed = YES;
                return YES;
            }
        }];
    }
    return YES;
}

static BOOL composedSurface(SlotView *view, IOSurfaceRef *surface) {
    if (!view->advanced) { view->shown = advance(view, CACurrentMediaTime()); view->advanced = YES; }
    *surface = view->shown ? surfaceFor(view, view->shown) : NULL;
    view->drawn = frame;
    // The formats of QuartzCore's textures (four_cc_to_mtl_format, and the
    // planes of a triplanar surface) that Metal.m has.
    const OSType format = *surface ? IOSurfaceGetPixelFormat(*surface) : 0;
    if (!*surface || videoFormat(format) || format == 'v0a8') return YES;
    static OSType told; // IPA_TRACE_GPU_WINDOWS
    if (format != told && getenv("IPA_TRACE_GPU_WINDOWS")) fprintf(stderr,"[gpu-windows] video surface format %08x\n",(unsigned)(told = format));
    return NO;
}

// A host in a web page and the root of its context have one size. WebKit changes both, each
// in its process, in transactions with one fence (LayerHostingContext
// setFencePort:), and the render server shows neither before both are there.
// Without its fences the sizes tell: while they differ the windows keep their
// picture, for a tenth of a second at most.
static BOOL waiting;
BOOL ipa_slots_waiting(void) { return waiting; }
static BOOL sizesAgree(CALayer *host, RemoteView *remote) {
    if (remote->plane.queue) return YES; // planeClip
    const CGSize size = host.bounds.size;
    if (fabs(size.width - remote->plane.width) < 1 && fabs(size.height - remote->plane.height) < 1) {
        remote->apart = 0;
        return YES;
    }
    const CFTimeInterval now = CACurrentMediaTime();
    if (!remote->apart) remote->apart = now;
    return now - remote->apart >= 0.1;
}

// The root of the context is drawn in the coordinates of the host, in its own size: a sample buffer layer gives its context
// many times the points that it has, and its content layer scales the host down (AVFCore 0x1994fa304).
static CGRect planeClip(const IPARemotePlane *p, CGPoint origin) {
    return CGRectMake(origin.x + p->left * p->width, origin.y + p->top * p->height, (p->right - p->left) * p->width, (p->bottom - p->top) * p->height);
}
static CGRect planePicture(const IPARemotePlane *p) { // in planeClip
    return CGRectMake((p->x - p->left) * p->width, (p->y - p->top) * p->height, p->w * p->width, p->h * p->height);
}

static void setFrame(CALayer *layer, CGRect rect) { if (!CGRectEqualToRect(layer.frame, rect)) layer.frame = rect; }

// The context that a CALayerHost names is in another process, and of its
// layers only the video's place is known here (collectPlane).
static BOOL composeRemote(CALayer *host, RemoteView *remote) {
    SlotView *view = viewFor(remote->plane.slot);
    if (!view) {
        // The producer can withdraw the new slot between RemoteCopy and
        // SlotCopy. end_frame will retire the old slot, so its stand-in
        // must leave the tree too. Retry even if the same name reappears.
        removeStandIn(remote);
        remote->plane = (IPARemotePlane){0};
        return YES;
    }
    followLayer(view, remote);
    IOSurfaceRef surface;
    if (!composedSurface(view, &surface)) return NO;
    if (!sizesAgree(host, remote)) { waiting = YES; return YES; }
    const uint32_t seed = surface ? IOSurfaceGetSeed(surface) : 0;
    const IPARemotePlane p = remote->plane;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    CALayer *plane = (__bridge CALayer *)remote->standIn;
    if (!plane) {
        plane = [IPASlotPlane layer];
        plane.masksToBounds = YES;
        [plane addSublayer:[CALayer layer]];
        remote->standIn = CFBridgingRetain(plane);
        remote->surface = 0;
    }
    if (plane.superlayer != host) [host insertSublayer:plane atIndex:0];
    CALayer *video = plane.sublayers.firstObject;
    setFrame(plane, planeClip(&p, host.bounds.origin));
    setFrame(video, planePicture(&p));
    if (video.opacity != p.opacity) video.opacity = p.opacity;
    const BOOL mirrored = mirrorPicture(view,surface);
    if (!mirrored && surface) view->direct = YES;
    id contents = mirrored ? (__bridge id)view->localQueue : (__bridge id)surface;
    if (video.contents != contents || (!mirrored && (remote->surface != view->shown || remote->seed != seed))) {
        video.contents = contents;
        ((void (*)(id, SEL))objc_msgSend)(video, sel_registerName("setContentsChanged"));
        remote->surface = view->shown;
        remote->seed = seed;
    }
    [CATransaction commit];
    return YES;
}

static void removeStandIn(RemoteView *remote) {
    if (!remote->standIn) return;
    CALayer *plane = CFBridgingRelease(remote->standIn);
    remote->standIn = NULL;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    [plane removeFromSuperlayer];
    [CATransaction commit];
}

BOOL ipa_slot_compose(CALayer *layer) {
    uint32_t slot;
    if (!proxySlot(layer.contents, &slot)) {
        RemoteView *remote = remoteView(layer);
        return !remote || composeRemote(layer, remote);
    }
    SlotView *view = viewFor(slot);
    id context = [(id)layer context];
    if (!view || !context) return YES;
    IOSurfaceRef surface;
    if (!composedSurface(view, &surface)) return NO;
    const uint32_t owner = [context contextId], seed = surface ? IOSurfaceGetSeed(surface) : 0;
    SlotName *name = names;
    while (name && (name->remote != slot || name->context != owner)) name = name->next;
    if (!name) {
        name = calloc(1, sizeof *name);
        const uint32_t local = name ? ((uint32_t (*)(id, SEL))objc_msgSend)(context, sel_registerName("createSlot")) : 0;
        if (!local) { free(name); unsupported("creating a render slot for a video"); return NO; }
        *name = (SlotName){.next = names, .local = local, .remote = slot, .context = owner};
        names = name;
    }
    uint32_t *shown = proxyName(layer.contents);
    const BOOL mirrored = mirrorPicture(view,surface);
    if (!mirrored && surface) view->direct = YES;
    const uint32_t serial = mirrored ? view->queueSerial : 0;
    if (*shown == name->local && name->queueSerial == serial &&
        (mirrored || (name->surface == view->shown && name->seed == seed))) return YES;
    *shown = name->local;
    name->queueSerial = serial;
    name->surface = view->shown;
    name->seed = seed;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    // MediaToolbox's FigVideoLayer has the scale 0, which a queue ignores and
    // with which a surface is black.
    if (layer.contentsScale <= 0) layer.contentsScale = 1;
    id contents = mirrored ? (__bridge id)view->localQueue : (__bridge id)surface;
    ((void (*)(id, SEL, id, uint32_t))objc_msgSend)(context, sel_registerName("setObject:forSlot:"), contents, name->local);
    ((void (*)(id, SEL))objc_msgSend)(layer, sel_registerName("setContentsChanged"));
    [CATransaction commit];
    return YES;
}

// A video that left the screen keeps its names, so its layer finds the slot
// when it is shown again, but not its last picture.
static void emptyNames(uint32_t slot) {
    for (SlotName *name = names; name; name = name->next) {
        if (name->remote != slot || !name->surface) continue;
        name->queueSerial = 0;
        name->surface = 0;
        for (id context in ((NSArray *(*)(id, SEL))objc_msgSend)(NSClassFromString(@"CAContext"), sel_registerName("allContexts"))) {
            if ([context contextId] != name->context) continue;
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            ((void (*)(id, SEL, id, uint32_t))objc_msgSend)(context, sel_registerName("setObject:forSlot:"), nil, name->local);
            [CATransaction commit];
        }
    }
}

void ipa_copy_slot(CALayer *source, CALayer *copy) {
    CGImageRef picture = ipa_slot_image(source);
    RemoteView *remote = remoteView(source);
    static int diagnostic = -1;
    if (diagnostic < 0) diagnostic = (int)ipa_bridge(13,0,0,0);
    if (diagnostic) {
        const IPARemotePlane q = remote ? remote->plane : (IPARemotePlane){0};
        fprintf(stderr,"[ca-video] frame=%u context=%u slot=%u source=%zux%zu plane=%.3f,%.3f %.3fx%.3f clip=%.3f,%.3f,%.3f,%.3f\n",
                frame,remote ? remote->context : 0,q.slot,picture ? CGImageGetWidth(picture) : 0,
                picture ? CGImageGetHeight(picture) : 0,q.x,q.y,q.w,q.h,q.left,q.top,q.right,q.bottom);
        for (CALayer *p = source; p; p = p.superlayer) {
            CGRect b = p.bounds;
            fprintf(stderr,"[ca-video-layer] frame=%u layer=%s origin=%.2f,%.2f size=%.2fx%.2f position=%.2f,%.2f scale=%.3f,%.3f sub=%.3f,%.3f clip=%d\n",
                    frame,object_getClassName(p),b.origin.x,b.origin.y,b.size.width,b.size.height,p.position.x,p.position.y,
                    p.transform.m11,p.transform.m22,p.sublayerTransform.m11,p.sublayerTransform.m22,(int)p.masksToBounds);
        }
    }
    if (!remote) { copy.contents = (__bridge id)picture; return; }
    if (!picture) return;
    const IPARemotePlane p = remote->plane;
    CALayer *clip = [CALayer layer];
    clip.frame = planeClip(&p, source.bounds.origin);
    clip.masksToBounds = YES;
    CALayer *video = [CALayer layer];
    video.frame = planePicture(&p);
    video.opacity = p.opacity;
    video.contents = (__bridge id)picture;
    [clip addSublayer:video];
    [copy addSublayer:clip];
}

// Around each frame the compositor draws: slots it did not draw are off the
// screen.
unsigned ipa_slots_draw_serial(void) { return drawSerial; }
void ipa_slots_begin_frame(void) { ++frame; composing = YES; waiting = NO; }
void ipa_slots_cancel_frame(void) { composing = NO; }
void ipa_slots_end_frame(void) {
    if (!composing) return;
    composing = NO;
    for (RemoteView **link=&remoteViews; *link;) {
        RemoteView *item=*link;
        if (item->drawn==frame) { link=&item->next; continue; }
        *link=item->next;
        removeStandIn(item);
        free(item);
    }
    for (SlotView **link = &views; *link;) {
        SlotView *view = *link;
        if (view->drawn == frame) { link = &view->next; continue; }
        *link = view->next;
        --viewCount;
        traceSlots("retire", view->slot);
        emptyNames(view->slot);
        retire(view);
        free(view);
    }
}

// IPA_TRACE_SLOT_QUEUES=1: once a second, the images of every queue on the screen (state:time).
static void traceQueues(double now) {
    static int enabled = -1;
    static double next;
    if (enabled < 0) enabled = getenv("IPA_TRACE_SLOT_QUEUES") != NULL;
    if (!enabled || now < next) return;
    next = now + 1;
    for (SlotView *view = views; view; view = view->next) {
        char line[1600];
        int at = 0;
        for (uint32_t i = 0; i < view->capacity && at < 1500; ++i) {
            uint8_t *entry = image(view->queue, i);
            if (atomic_load(word(entry + 0x44)))
                at += snprintf(line + at, sizeof line - (size_t)at, " %u:%.3f/%u", atomic_load(word(entry + 0x3c)),
                               *(const double *)entry, atomic_load(word(entry + 0x40)));
        }
        line[at] = 0;
        fprintf(stderr, "[slot-queue] at %.3f slot=%u capacity=%u generation=%u t=%.3f shown=%u%s:%s\n", now, view->slot, view->capacity,
                atomic_load(word(view->queue + 0x10)), mediaTime(view->queue, now * view->rate + view->shift, NULL), view->shown, view->direct ? " direct" : "", line);
    }
}

// At the display's rate while slots are on the screen (ipa_slots_count): YES
// when one shows a different image.
unsigned ipa_slots_count(void) { return viewCount + (remoteViews != NULL); }
BOOL ipa_slots_tick(BOOL sampling) {
    const CFTimeInterval now = CACurrentMediaTime();
    traceQueues(now);
    BOOL changed = NO;
    for (RemoteView *view=remoteViews; view; view=view->next)
        changed |= resolveRemote(view);
    if (sampling) return changed;
    for (const RemoteView *remote = remoteViews; remote; remote = remote->next)
        for (SlotView *view = views; view; view = view->next)
            if (view->slot == remote->plane.slot) followLayer(view, remote);
    for (SlotView *view = views; view; view = view->next) {
        const uint32_t shown = advance(view, now);
        view->advanced = YES;
        if (shown != view->shown) {
            // Retry a failed mirror on the next picture, after settle.
            // Its size may have changed. A proxy that missed the direct
            // frame must bind the new queue too (queueSerial).
            if (view->direct) {
                if (view->localQueue) CFRelease(view->localQueue);
                view->localQueue = NULL;
                view->buffer = view->queued = 0;
                view->direct = NO;
            }
            view->shown = shown;
            changed = YES;
        }
    }
    return changed;
}
