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
#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#import <CoreVideo/CoreVideo.h>
#import <IOSurface/IOSurfaceRef.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <math.h>
#include <stdatomic.h>
#include <mach/mach.h>
#include "slot_bridge.h"

extern uint64_t ipa_bridge(uint64_t, uint64_t, uint64_t, uint64_t);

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

static IMP g_local_context, g_set_object, g_delete_slot;
static CFTypeID (*imageQueueTypeID)(void);

static id daemonRemoteContext(id self, SEL cmd, NSDictionary *options) {
    return ((id (*)(id, SEL, NSDictionary *))g_local_context)(self, sel_registerName("localContextWithOptions:"), options);
}

// _CAImageQueue: +0x30 its CA::Render::Shmem, which keeps the size at +0x10 and
// the memory at +0x18 (CA::Render::Shmem::new_shmem(size) 0x1894a3834).
static void publish(uint32_t slot, CFTypeRef object) {
    if (!object) { ipa_bridge(IPASlotRemove, slot, 0, 0); return; }
    if (!imageQueueTypeID || CFGetTypeID(object) != imageQueueTypeID()) {
        unsupported("-[CAContext setObject:forSlot:] with an object other than a CAImageQueue");
        return;
    }
    const uint8_t *shmem = *(const uint8_t *const *)((const uint8_t *)object + 0x30);
    if (!shmem) { unsupported("CAImageQueue without shared memory in a slot"); return; }
    const uint64_t size = *(const uint64_t *)(shmem + 0x10);
    const mach_vm_address_t data = *(const uint64_t *)(shmem + 0x18);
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
    imageQueueTypeID = dlsym(RTLD_DEFAULT, "CAImageQueueGetTypeID");
    if (!remote || !local || !set || !remove || !imageQueueTypeID) {
        unsupported("CAContext slots in a render-slot daemon");
        return;
    }
    g_local_context = method_getImplementation(local);
    method_setImplementation(remote, (IMP)daemonRemoteContext);
    g_set_object = method_setImplementation(set, (IMP)setObjectForSlot);
    g_delete_slot = method_setImplementation(remove, (IMP)deleteSlot);
}

// ------------------------------------------------------------------- the app


typedef struct {
    uint32_t slot;
    uint8_t *queue;          // the queue's shared memory, mapped here
    uint64_t size;
    uint32_t capacity;
    uint32_t shown;          // the surface of the displayed image, 0 for none
    uint32_t imageSurface, imageSeed;
    CGImageRef image;        // of imageSurface at imageSeed
    unsigned drawn;          // the compositor frame that last drew the slot
    BOOL advanced;
    struct { uint32_t id; IOSurfaceRef surface; } surfaces[12]; // the producer's, imported
    unsigned nextSurface;
} SlotView;

static SlotView views[16];
static unsigned viewCount, frame;
static BOOL composing;

static Class slotProxyClass;
static ptrdiff_t proxyOffset = -1;

// -[CASlotProxy initWithName:] (0x1894ec1bc): _proxy is a render object of
// type 0x2b with the slot at +0x10.
static BOOL proxySlot(id contents, uint32_t *slot) {
    if (!slotProxyClass) {
        slotProxyClass = objc_lookUpClass("CASlotProxy");
        Ivar proxy = slotProxyClass ? class_getInstanceVariable(slotProxyClass, "_proxy") : NULL;
        if (proxy) proxyOffset = ivar_getOffset(proxy);
    }
    if (!contents || !slotProxyClass || proxyOffset < 0 || ![contents isKindOfClass:slotProxyClass]) return NO;
    const uint8_t *object = *(const uint8_t *const *)((const uint8_t *)(__bridge void *)contents + proxyOffset);
    if (!object) return NO;
    *slot = *(const uint32_t *)(object + 0x10);
    return *slot != 0;
}

static SlotView *viewFor(uint32_t slot) {
    for (unsigned i = 0; i < viewCount; ++i)
        if (views[i].slot == slot) return &views[i];
    uint64_t size = 0;
    const mach_port_t entry = (mach_port_t)ipa_bridge(IPASlotCopy, slot, (uintptr_t)&size, 0);
    if (!entry) return NULL; // a slot of this process, or of no process
    if (size < kImages + kImageSize || viewCount == sizeof views / sizeof views[0]) {
        mach_port_deallocate(mach_task_self(), entry);
        unsupported(viewCount == sizeof views / sizeof views[0] ? "more than 16 render slots on the screen" : "render slot size");
        return NULL;
    }
    vm_address_t address = 0;
    const kern_return_t kr = vm_map(mach_task_self(), &address, size, 0, VM_FLAGS_ANYWHERE, entry, 0, FALSE,
                                         VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE);
    mach_port_deallocate(mach_task_self(), entry);
    if (kr != KERN_SUCCESS) { unsupported("mapping a render slot's image queue"); return NULL; }
    SlotView *view = &views[viewCount++];
    *view = (SlotView){.slot = slot, .queue = (uint8_t *)address, .size = size,
                       .capacity = (uint32_t)((size - kImages) / kImageSize), .drawn = frame};
    return view;
}

// The media time the queue's images are stamped in, for a host time: the reader
// of the timing banks in CAXPCImageQueueReceiverCreateSampleForTime
// (0x18964cb64..0x18964cbe0).
static double mediaTime(uint8_t *queue, double now) {
    _Atomic uint32_t *lock = word(queue + 0xf8);
    atomic_fetch_or(lock, 0x80000000u);
    const uint32_t bank = atomic_load(lock) & 1;
    const double *timing = (const double *)(queue + 0x98 + bank * 0x30);
    const double host = timing[0], rate = timing[1], offset = timing[2], duration = timing[3], lower = timing[4],
                 upper = timing[5];
    atomic_store(lock, bank);
    double t = (now - host) * rate + offset;
    if (fabs(duration) < INFINITY) t = fmax(fmin(duration, t), 0);
    if (upper < t) t = upper;
    if (lower > t) t = lower;
    return t;
}

// Shows the latest queued image whose time has come. The images it replaces,
// and the queued ones it passes over, are consumed, and images of an older
// generation stale: CAImageQueueCollect_ (0x1894c6fa4) gives back to the
// producer exactly those two states. Returns the displayed surface.
static uint32_t advance(SlotView *view, double now) {
    uint8_t *queue = view->queue;
    const uint32_t generation = atomic_load(word(queue + 0x10));
    const double t = mediaTime(queue, now);
    int next = -1;
    double nextTime = -INFINITY;
    for (uint32_t i = 0; i < view->capacity; ++i) {
        uint8_t *entry = image(queue, i);
        if (!atomic_load(word(entry + 0x44)) || atomic_load(word(entry + 0x3c)) != kQueued) continue;
        if ((int32_t)(atomic_load(word(entry + 0x40)) - generation) < 0) { transition(entry, kQueued, kStale); continue; }
        const double time = *(const double *)entry;
        if (time <= t && time >= nextTime) { next = (int)i; nextTime = time; }
    }
    if (next >= 0 && transition(image(queue, (uint32_t)next), kQueued, kDisplayed)) {
        for (uint32_t i = 0; i < view->capacity; ++i) {
            if ((int)i == next) continue;
            uint8_t *entry = image(queue, i);
            if (!atomic_load(word(entry + 0x44))) continue;
            if (!transition(entry, kDisplayed, kConsumed) && *(const double *)entry < nextTime)
                transition(entry, kQueued, kConsumed);
        }
    }
    uint32_t shown = 0, sequence = 0;
    for (uint32_t i = 0; i < view->capacity; ++i) {
        uint8_t *entry = image(queue, i);
        if (!atomic_load(word(entry + 0x44)) || atomic_load(word(entry + 0x3c)) != kDisplayed) continue;
        const uint32_t s = atomic_load(word(entry + 0x64));
        if (!shown || s >= sequence) { shown = atomic_load(word(entry + 0x38)); sequence = s; }
    }
    return shown;
}

// A slot no longer on the screen: as when the render server stops showing a
// queue, its displayed image goes back to the producer.
static void retire(SlotView *view) {
    for (uint32_t i = 0; i < view->capacity; ++i) transition(image(view->queue, i), kDisplayed, kConsumed);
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
    return proxySlot(layer.contents, &slot) && viewFor(slot);
}

// The picture of the slot a layer shows, NULL when there is none yet. It stays
// valid until the next ipa_slots_tick or ipa_slots_end_frame.
CGImageRef ipa_slot_image(CALayer *layer) {
    uint32_t slot;
    SlotView *view = proxySlot(layer.contents, &slot) ? viewFor(slot) : NULL;
    if (!view) return NULL;
    if (composing) view->drawn = frame;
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

// Around each frame the compositor draws: slots it did not draw are off the
// screen.
void ipa_slots_begin_frame(void) { ++frame; composing = YES; }
void ipa_slots_end_frame(void) {
    if (!composing) return;
    composing = NO;
    for (unsigned i = 0; i < viewCount;) {
        if (views[i].drawn == frame) { ++i; continue; }
        retire(&views[i]);
        views[i] = views[--viewCount];
    }
}

// At the display's rate while slots are on the screen (ipa_slots_count): YES
// when one shows a different image.
unsigned ipa_slots_count(void) { return viewCount; }
BOOL ipa_slots_tick(void) {
    const CFTimeInterval now = CACurrentMediaTime();
    BOOL changed = NO;
    for (unsigned i = 0; i < viewCount; ++i) {
        const uint32_t shown = advance(&views[i], now);
        views[i].advanced = YES;
        if (shown != views[i].shown) { views[i].shown = shown; changed = YES; }
    }
    return changed;
}