// Render-server boundary for Core Animation contexts.
//
// 21D61 QuartzCore +[CAContext remoteContextWithOptions:] (0x1894bb138)
// connects to CARenderServer (backboardd) through CA::Context::connect_remote;
// UIKit creates one for every window and stops with "Failed to create remote
// render context" when it gets nil. There is no render server here: layer
// trees are composited in-process (renderInContext for ordinary layers,
// CAMetalLayer drawables through D3D12). The replacement returns the real
// +[CAContext localContextWithOptions:] (0x1896b8e7c) with the same options,
// so the window keeps a genuine CAContext and layer tree.
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <os/lock.h>
#import <CoreFoundation/CoreFoundation.h>
#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIWindow.h>
#import <UIKit/UIScreen.h>
#include <dlfcn.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <mach-o/dyld.h>
#include <objc/message.h>
#include <math.h>
#include <stdatomic.h>
#include "metal_bridge.h"
#include "pointer_bridge.h"
#include "slot_bridge.h"
#include "backdrop_matrix.h"

extern uint64_t ipa_bridge(uint64_t, uint64_t, uint64_t, uint64_t);
extern void ipa_observe_pointer(void);
extern void ipa_install_pickers(void); // Picker.m
extern void ipa_install_web_pages(void); // WebPage.m
extern void ipa_trace_present(BOOL entering);
extern uint64_t ipa_trace_present_id(void);
extern void ipa_trace_present_stage(unsigned stage, uint64_t presentID, unsigned outcome);
extern void ipa_pointer_window_committed(UIWindow *window);
extern BOOL ipa_select_metal_base(CAMetalLayer *layer);
extern void ipa_replace_metal_base(CAMetalLayer *layer);
extern id ipa_drawable_image(CAMetalLayer *layer);
extern BOOL ipa_present_overlay_texture(CAMetalLayer *layer, const IPAMetalOverlayBitmap *bitmap);
extern BOOL ipa_can_present_overlay_texture(CAMetalLayer *layer, BOOL *empty);
extern BOOL ipa_present_overlay_layers(NSArray *layers, IPAFilteredOverlayLayer *planes);
extern CAMetalLayer *ipa_screen_base(void);
extern CAMetalLayer *ipa_window_display(void);
extern BOOL ipa_queue_drawable(CAMetalLayer *layer, NSMutableArray *updates);
extern CFTimeInterval ipa_windows_extra(void);
extern CFTimeInterval ipa_animation_lookahead(CFTimeInterval interval);
extern BOOL ipa_windows_sampling(void);
extern void ipa_windows_stop_replay(void);
extern void ipa_windows_background(BOOL hidden);
extern BOOL ipa_drawable_free(CAMetalLayer *layer, CFTimeInterval wait);
extern CFTimeInterval ipa_frame_duration(CFTimeInterval duration);
extern CFTimeInterval ipa_main_step(void);
extern BOOL ipa_windows_settle(BOOL *taken);
extern void ipa_windows_unread(void (^work)(void));
extern int ipa_render_windows(NSArray<UIWindow *> *windows, CAMetalLayer *display, CGSize pixels, CFTimeInterval shownAt, BOOL immediately,
                              NSArray *owners, NSArray *updates, BOOL replay, CFTimeInterval interval, CFTimeInterval *next);
extern void ipa_fill_screen_base(CAMetalLayer *layer, CGSize pixels);
extern BOOL ipa_slot_layer(CALayer *layer);
extern BOOL ipa_slot_shown(CALayer *layer, id contents);
extern BOOL ipa_slot_compose(CALayer *layer);
extern BOOL ipa_slot_stand_in(CALayer *layer);
extern CGImageRef ipa_slot_image(CALayer *layer);
extern void ipa_copy_slot(CALayer *source, CALayer *copy);
extern void ipa_share_remote_context(id context);
extern void ipa_slots_begin_frame(void);
extern unsigned ipa_slots_draw_serial(void);
extern void ipa_slots_cancel_frame(void);
extern void ipa_slots_end_frame(void);
extern unsigned ipa_slots_count(void);
extern BOOL ipa_slots_waiting(void);
extern BOOL ipa_slots_tick(BOOL sampling);
extern BOOL ipa_slot_updates(NSMutableArray *updates);
extern BOOL ipa_image_queue(id contents);
extern BOOL ipa_image_queue_due(id contents);
extern void ipa_image_queue_skip(id contents);

@interface UIWindow (IPAVisibleWindows)
+ (NSArray<UIWindow *> *)allWindowsIncludingInternalWindows:(BOOL)internal onlyVisibleWindows:(BOOL)visible;
@end
@interface NSObject (IPASceneSize)
- (id)_FBSScene;
- (id)settings;
- (long)interfaceOrientation;
@end

static IMP g_local_context;
static IMP g_layer_commit;
static IMP g_copy_render_layer;
static IMP originalHierarchyDrawing;
static CGContextRef (*currentGraphicsContext)(void);
static __weak UIWindow *base; // the window that covers the frame: the bitmap has its coordinates
static BOOL dirty, rendering;
static BOOL selectedFirstDrawable;
static BOOL composed; // the base is the picture of the windows (WindowRenderer.m)
static CGContextRef bitmap;
static NSArray<CALayer *> *overlayRoots;
static BOOL overlayDirty;
static BOOL modelDirty = YES;
static __weak CAMetalLayer *cachedOverlayDrawable;
static NSHashTable<CALayer *> *changedLayers;
static NSArray *cachedPlaneItems;
// 0 ordinary, 1 backdrop, 2 masked texture, 3 plain texture. A texture
// without a mask clears the host slot's RGBA bytes even if its CALayer
// later returns to exactly the same rounded shape.
static uint8_t cachedPlaneKinds[128];
static CGRect cachedPlaneBounds;
static CGFloat cachedPlaneScale;

static Class windowClass;
static char shown; // the order in which windows became visible

static void unsupported(const char *name) {
    ipa_bridge(2, (uintptr_t)name, 0, 0);
}

// 21D61 QuartzCore 0x1893e0bf4..0x1893e0cd0 sends
// _copyRenderLayer:layerFlags:commitFlags: (^v36@0:8^v16I24^I28) then
// _didCommitLayer: with the same transaction. A committed child also
// causes callbacks for its ancestors. In the isolated hidden_updates
// probe an ancestor carrying only propagation has the pair 4011/200000.
// CALayer _copyRenderLayer:layerFlags:commitFlags: in 21D61, 0x1893e0eb0
// skips copying the layer's own properties when bit 3 is clear. Both
// 4011 and 4004011 reach 0x1893e2bd4 with zero, with 200000 then added
// at 0x1893e2c10. Only match on a known path from an invisible subtree.
// Keep the full original commit and the window's input notification.
static NSHashTable<CALayer *> *hiddenAncestors;
static __weak CALayer *propagatedLayer;
static void *propagatedTransaction;
// Opt-in diagnosis of what actually schedules bitmap work. Log a bounded
// subset of non-propagation commits, never contents, labels or user input.
static BOOL traceCommits;
static unsigned commitFrame, commitRows, commitChanges, commitPropagation;
// Main-thread fallback work only, under IPA_TRACE_CA_COMMITS. Total includes
// layer traversal and composition. Filters and overlay pieces are subsets.
typedef struct {
    unsigned pieces, effects, windows;
    CFTimeInterval clear, tree, front, overlay, filter, down, kernel, mask, blend;
} SoftwareTiming;
static SoftwareTiming softwareTime;
static NSHashTable<CALayer *> *softwareChanges;
// A single clipped subtree of a single software window. Damage tracking is
// conservative: losing a layer, an unrelated commit or a missing transaction
// pair must never amount to "no changes".
static BOOL checkDamage, useDamage, damageInvalid;
static __weak CALayer *damageRoot, *damageClip, *propagationSource;
static void *propagationState;
static CGRect damageRect, damageBounds;
static CGFloat damageScale;
static NSHashTable<CALayer *> *damageLayers;
static void invalidateDamage(void) {
    damageInvalid = YES;
    damageClip = nil;
}
static inline BOOL measureSoftware(void) {
    return traceCommits && commitFrame && commitFrame <= 4096;
}
static inline CFTimeInterval softwareStart(void) {
    return measureSoftware() ? CACurrentMediaTime() : 0;
}
static inline void softwareMark(CFTimeInterval *start, CFTimeInterval *part) {
    if (!*start) return;
    const CFTimeInterval now = CACurrentMediaTime();
    *part += now - *start;
    *start = now;
}
static BOOL propagationOnly(CALayer *layer, unsigned flags, unsigned output) {
    return output == 0x200000 && (flags == 0x4011 ||
        (flags == 0x4004011 && object_getClass(layer) == CALayer.class));
}
static void traceCopy(CALayer *layer, unsigned flags, unsigned output) {
    if (commitFrame < 4096 && !propagationOnly(layer, flags, output)) [softwareChanges addObject:layer];
    if (flags == 0x4011 && output == 0x200000) { ++commitPropagation; return; }
    ++commitChanges;
    if (commitRows >= 4096 || commitChanges > 16) return;
    unsigned depth = 0;
    BOOL hidden = NO;
    CALayer *top = layer;
    for (; top.superlayer && depth < 96 && ![(id)top.delegate isKindOfClass:windowClass]; ++depth) {
        top = top.superlayer;
        hidden |= top.hidden || top.opacity == 0;
    }
    if (![(id)top.delegate isKindOfClass:windowClass]) return;
    ++commitRows;
    const CGRect f = [layer convertRect:layer.bounds toLayer:top];
    fprintf(stderr,"[ca-commit] frame=%u flags=%x out=%x depth=%u ancestor_hidden=%u hidden=%u "
                   "clip=%u rect=%.1f,%.1f,%.1f,%.1f layer=%s delegate=%s\n",
            commitFrame,flags,output,depth,(unsigned)hidden,(unsigned)(layer.hidden || layer.opacity == 0),
            (unsigned)layer.masksToBounds,f.origin.x,f.origin.y,f.size.width,f.size.height,
            object_getClassName(layer),layer.delegate ? object_getClassName(layer.delegate) : "-");
}
static void *copyRenderLayer(CALayer *layer, SEL cmd, void *state, unsigned flags, unsigned *output) {
    void *result = ((void *(*)(id,SEL,void *,unsigned,unsigned *))g_copy_render_layer)(layer,cmd,state,flags,output);
    if (traceCommits && [NSThread isMainThread] && !rendering) traceCopy(layer, flags, output ? *output : 0);
    if (useDamage && output && result && state && propagationOnly(layer,flags,*output) &&
        [NSThread isMainThread] && !rendering) {
        propagationSource = layer;
        propagationState = state;
    }
    if (output && result && propagationOnly(layer,flags,*output) && [NSThread isMainThread] &&
        [hiddenAncestors containsObject:layer]) {
        propagatedLayer = layer;
        propagatedTransaction = state;
    }
    return result;
}

// renderInContext: clips a masksToBounds layer's descendants to its
// bounds. Only prune *strict* descendants: moving either clip must clear
// the previous pixels. Never infer invisibility from a child's own frame
// (its children can overflow), nor from a drawable or special layer.
// Start with adjacent, untransformed clips in the parent's coordinates.
static BOOL outsideParentClip(CALayer *inner, CALayer *outer) {
    if (!outer.masksToBounds || object_getClass(inner) != CALayer.class ||
        object_getClass(outer) != CALayer.class ||
        !CATransform3DIsIdentity(inner.transform) ||
        !CATransform3DIsIdentity(outer.sublayerTransform) ||
        inner.geometryFlipped || outer.geometryFlipped) return NO;
    const CGRect a = inner.frame, b = outer.bounds;
    if (!(a.size.width > 0 && a.size.height > 0 && b.size.width > 0 && b.size.height > 0) ||
        !isfinite(CGRectGetMaxX(a)) || !isfinite(CGRectGetMaxY(a)) ||
        !isfinite(CGRectGetMaxX(b)) || !isfinite(CGRectGetMaxY(b))) return NO;
    // Leave edge coverage and subpixel rounding to QuartzCore.
    if (!(CGRectGetMaxX(a)+2 < b.origin.x || CGRectGetMaxY(a)+2 < b.origin.y ||
          CGRectGetMaxX(b)+2 < a.origin.x || CGRectGetMaxY(b)+2 < a.origin.y)) return NO;
    for (CALayer *p = inner; p; p = p.superlayer) {
        if (p.mask || p.shadowOpacity || p.filters.count || p.backgroundFilters.count ||
            p.compositingFilter || p.shouldRasterize || p.animationKeys.count ||
            !CATransform3DIsIdentity(p.transform) || !CATransform3DIsIdentity(p.sublayerTransform))
            return NO;
        if (p == outer) return YES;
    }
    return NO;
}

// Every thread has a transaction of its own, and what it commits shows without
// the main thread: a CAEAGLLayer whose first storage a thread makes, pictures
// that a thread sets as contents. The windows are drawn on the main thread
// here. One block takes all layers that were committed until it runs.
static void layerCommitted(CALayer *layer, BOOL propagated, BOOL pure);
static void committedElsewhere(CALayer *layer) {
    static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
    static NSHashTable<CALayer *> *waiting;
    os_unfair_lock_lock(&lock);
    const BOOL first = !waiting;
    if (first) waiting = [NSHashTable hashTableWithOptions:NSPointerFunctionsStrongMemory | NSPointerFunctionsObjectPointerPersonality];
    [waiting addObject:layer];
    os_unfair_lock_unlock(&lock);
    if (!first) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        os_unfair_lock_lock(&lock);
        NSHashTable<CALayer *> *layers = waiting;
        waiting = nil;
        os_unfair_lock_unlock(&lock);
        for (CALayer *each in layers) layerCommitted(each, NO, NO);
    });
}

// 21D61 -[CALayer(CALayerPrivate) _didCommitLayer:] at 0x1893e4390.
// Preserve the original commit and schedule a repaint only for the layer tree
// of a window. The run loop observer coalesces multiple dirty layers.
static void didCommitLayer(CALayer *layer, SEL cmd, void *state) {
    ((void (*)(id, SEL, void *))g_layer_commit)(layer, cmd, state);
    if (![NSThread isMainThread]) { committedElsewhere(layer); return; }
    if (rendering) return;
    const BOOL pure = useDamage && propagationState && propagationState == state && propagationSource == layer;
    if (propagationState) { propagationState = NULL; propagationSource = nil; }
    const BOOL propagated = propagatedTransaction && propagatedTransaction == state && propagatedLayer == layer;
    if (propagatedTransaction) {
        propagatedLayer = nil;
        propagatedTransaction = NULL;
    }
    layerCommitted(layer, propagated, pure);
}
static void layerCommitted(CALayer *layer, BOOL propagated, BOOL pure) {
    // A drawable may have queued a new frame independently. Preserve that
    // dirty bit and its overlay, without invalidating unchanged UIKit planes.
    const BOOL canSkip = !dirty || (cachedPlaneItems && !modelDirty);
    if (propagated && canSkip) {
        if ([(id)layer.delegate isKindOfClass:windowClass]) ipa_pointer_window_committed((UIWindow *)layer.delegate);
        return;
    }
    BOOL overlayChange = NO;
    for (CALayer *p = layer; p; p = p.superlayer) {
        // An invisible ancestor excludes this subtree from the local
        // compositor. Keep QuartzCore's original commit above. A change to
        // the ancestor itself must still erase its pixels, and revealing it
        // will redraw its descendants from their then-current model values.
        if (canSkip && p != layer && hiddenAncestors &&
            (p.hidden || p.opacity == 0 ||
             (!overlayRoots.count && p == layer.superlayer && p.masksToBounds && object_getClass(layer) == CALayer.class &&
              !layer.sublayers.count && !layer.contents && !ipa_slots_count() &&
              outsideParentClip(p, p.superlayer)))) {
            for (CALayer *ancestor = layer.superlayer; ancestor; ancestor = ancestor.superlayer)
                [hiddenAncestors addObject:ancestor];
            return;
        }
        if ([overlayRoots containsObject:p]) overlayChange = YES;
        if ([(id)p.delegate isKindOfClass:windowClass]) {
            if (p == layer) ipa_pointer_window_committed((UIWindow *)p.delegate);
            dirty = YES;
            if (cachedPlaneItems) [changedLayers addObject:layer];
            if (useDamage && !pure && !damageInvalid) {
                if (damageLayers.count >= 64) invalidateDamage();
                else [damageLayers addObject:layer];
            }
            break;
        }
        // Once a repaint is pending, finding a window further up would
        // only set dirty again. Check the layer itself first: a window
        // commit still publishes the touch mapping, even in this case.
        if (p == layer && !canSkip && dirty && !cachedPlaneItems && !overlayRoots && !overlayChange && !useDamage) return;
    }
    if (overlayChange) overlayDirty = modelDirty = YES;
    // Moving/clipping a container also changes its overlay descendants.
    if (dirty && !overlayDirty)
        for (CALayer *overlay in overlayRoots)
            for (CALayer *p = overlay.superlayer; p; p = p.superlayer)
                if (p == layer) { overlayDirty = modelDirty = YES; return; }
}

// From the back to the front: by level, and in a level the window shown last is in front.
NSArray<UIWindow *> *ipa_visible_windows(void) {
    NSArray *windows = [windowClass allWindowsIncludingInternalWindows:YES onlyVisibleWindows:YES];
    return [windows sortedArrayWithOptions:NSSortStable usingComparator:^NSComparisonResult(UIWindow *a, UIWindow *b) {
        if (a.windowLevel != b.windowLevel) return a.windowLevel < b.windowLevel ? NSOrderedAscending : NSOrderedDescending;
        const NSInteger first = [objc_getAssociatedObject(a,&shown) integerValue], second = [objc_getAssociatedObject(b,&shown) integerValue];
        return first < second ? NSOrderedAscending : first > second ? NSOrderedDescending : NSOrderedSame;
    }];
}

void ipa_overlay_frame_changed(CALayer *layer) {
    for (CALayer *p = layer; p; p = p.superlayer) {
        if (p.hidden || p.opacity <= 0) return;
        if ([(id)p.delegate isKindOfClass:windowClass]) {
            dirty = overlayDirty = YES;
            return;
        }
    }
}

static NSArray<CALayer *> *orderedChildren(CALayer *layer) {
    NSArray *children = layer.sublayers;
    if (children.count < 2) return children;
    // Insertion order already breaks ties. Keep a snapshot for callers
    // that walk the result while drawing, just as the stable sort does.
    children = [children copy];
    CGFloat previous = -INFINITY;
    for (CALayer *child in children) {
        const CGFloat z = child.zPosition;
        if (!(z >= previous)) { // Also leave unordered values to the original sort.
            return [children sortedArrayWithOptions:NSSortStable usingComparator:^NSComparisonResult(CALayer *a, CALayer *b) {
                const CGFloat left = a.zPosition, right = b.zPosition;
                return left < right ? NSOrderedAscending : left > right ? NSOrderedDescending : NSOrderedSame;
            }];
        }
        previous = z;
    }
    return children;
}

// Only actual CAMetalLayer instances inherit our drawable implementation.
// A CALayer can advertise a compatible interface via -isKindOfClass: while
// presenting its own images through contents, without a drawable state.
static BOOL isDrawableLayer(CALayer *layer) {
    return [object_getClass(layer) isSubclassOfClass:CAMetalLayer.class];
}

static CALayer *visibleMetal(CALayer *layer) {
    if (layer.hidden || layer.opacity <= 0) return nil;
    if (isDrawableLayer(layer)) return layer;
    for (CALayer *child in orderedChildren(layer)) {
        CALayer *found = visibleMetal(child);
        if (found) return found;
    }
    return nil;
}
// The window present() draws first. Before the first present (inside launch,
// when windows become visible) the window the next present will choose:
// a touch then waits in UIKit's event queue for the app, as on a device.
UIWindow *ipa_base_window(void) {
    if (base) return base;
    NSArray<UIWindow *> *windows = ipa_visible_windows();
    for (UIWindow *w in windows)
        if (visibleMetal(w.layer)) return w;
    return windows.firstObject;
}

// The image queues of the CAEAGLLayers found by composable, each with its layer (not retained).
typedef struct { const void *layer; __strong id queue; } GLQueue;
enum { kGLQueues = 8 };
typedef struct { unsigned count; GLQueue items[kGLQueues]; } GLQueues;
static GLQueues glFound;

// Whether QuartzCore's renderer can draw the window with the drawables and
// other content in it: no drawable is the window's whole picture (then the
// drawable is presented itself and the rest are planes above it). A video of
// another process shows through a slot or a stand-in layer (RenderSlots.m).
static BOOL coversWindow(CAMetalLayer *layer, CALayer *root);
static BOOL notComposed(CALayer *layer, const char *reason) { // IPA_TRACE_GPU_WINDOWS
    static int trace = -1;
    if (trace < 0) trace = getenv("IPA_TRACE_GPU_WINDOWS") != NULL;
    if (!trace) return NO;
    CGRect b = layer.bounds;
    fprintf(stderr,"[gpu-windows] not composed: %s, %s of %s %gx%g",reason,class_getName(object_getClass(layer)),
            layer.delegate ? class_getName(object_getClass(layer.delegate)) : "-",b.size.width,b.size.height);
    for (CALayer *p = layer.superlayer; p; p = p.superlayer) fprintf(stderr," < %s",class_getName(object_getClass(p.delegate ? (id)p.delegate : (id)p)));
    fprintf(stderr,"\n");
    return NO;
}
// One owner for the walk, not three retain/release pairs at every
// level. Keep each layer itself alive across calls into the tree.
typedef struct {
    __strong CALayer *root;
    __strong NSMutableArray<CALayer *> *drawables;
    __strong NSMutableArray *queues;
} WindowScan;
static BOOL composable(CALayer *layer, WindowScan *scan) {
    if (layer.hidden || layer.opacity <= 0) return YES;
    // An ordinary CALayer can show a slot proxy or an image queue only
    // through contents. A host, drawable or stand-in is a subclass and
    // still needs its own checks even with empty contents.
    const BOOL plain = object_getClass(layer) == CALayer.class;
    if (!plain && isDrawableLayer(layer)) {
        if (coversWindow((CAMetalLayer *)layer,scan->root)) return notComposed(layer,"a drawable over the whole window");
        if (!scan->drawables) scan->drawables = [NSMutableArray array];
        [scan->drawables addObject:layer];
    } else if (!plain && ipa_slot_stand_in(layer)) {
        return YES;
    } else {
        id contents = plain ? layer.contents : nil;
        // Resolving a remote host can detach its stand-in. Preserve the
        // fresh contents read after that operation for all subclasses.
        if (plain ? (contents && ipa_slot_shown(layer,contents)) : ipa_slot_shown(layer,layer.contents)) {
            contents = nil;
            if (!ipa_slot_compose(layer)) return notComposed(layer,"a slot without a surface");
        } else if (!plain) contents = layer.contents;
        if (contents && ipa_image_queue(contents)) {
            if (!scan->queues) scan->queues = [NSMutableArray array];
            [scan->queues addObject:contents];
            static Class glLayer;
            if (!glLayer) glLayer = objc_lookUpClass("CAEAGLLayer");
            if ([layer isKindOfClass:glLayer]) {
                CALayer *owner = layer.modelLayer ?: layer;
                if (!scan->drawables) scan->drawables = [NSMutableArray array];
                [scan->drawables addObject:owner];
                if (glFound.count < kGLQueues)
                    glFound.items[glFound.count++] = (GLQueue){(__bridge const void *)owner,contents};
            }
        }
    }
    // Leaves normally return nil. Avoid setting up fast enumeration
    // for them, after all work on the layer itself is done.
    NSArray *children = layer.sublayers;
    if (!children) return YES;
    for (CALayer *child in children) if (!composable(child,scan)) return NO;
    return YES;
}

// A layer whose picture this compositor supplies itself instead of
// renderInContext: a drawable, or a slot that another process fills with a
// video (RenderSlots.m).
static CALayer *visibleExternal(CALayer *layer) {
    if (layer.hidden || layer.opacity <= 0) return nil;
    if (isDrawableLayer(layer) || ipa_slot_layer(layer)) return layer;
    for (CALayer *child in orderedChildren(layer)) {
        CALayer *found = visibleExternal(child);
        if (found) return found;
    }
    return nil;
}

// CALayer compositing order is zPosition, then sublayer insertion order.
// Include sublayers of the drawable and the siblings above each ancestor.
static NSArray<CALayer *> *layersAbove(CALayer *metal, CALayer *root) {
    NSMutableArray *layers = [NSMutableArray array];
    CALayer *branch = nil;
    for (CALayer *p = metal; p; branch = p, p = p.superlayer) {
        NSArray *ordered = orderedChildren(p);
        BOOL above = branch == nil;
        for (CALayer *child in ordered) {
            if (above && !child.hidden && child.opacity > 0) [layers addObject:child];
            if (child == branch) above = YES;
        }
        if (p == root) break;
    }
    return layers;
}

static CGAffineTransform toRoot(CALayer *layer, CALayer *root) {
    if (layer == root) return CGAffineTransformIdentity;
    CALayer *top = layer;
    while (top != root && top.superlayer && ![(id)top.delegate isKindOfClass:windowClass]) top=top.superlayer;
    UIWindow *other = top==root ? nil : (id)top.delegate;
    CALayer *to = [other isKindOfClass:windowClass] ? top : root;
    CGPoint a = [layer convertPoint:CGPointZero toLayer:to];
    CGPoint b = [layer convertPoint:CGPointMake(1,0) toLayer:to];
    CGPoint c = [layer convertPoint:CGPointMake(0,1) toLayer:to];
    if (to != root) {
        UIWindow *window = (id)root.delegate;
        a = [other convertPoint:a toWindow:window]; b = [other convertPoint:b toWindow:window]; c = [other convertPoint:c toWindow:window];
    }
    return CGAffineTransformMake(b.x-a.x,b.y-a.y,c.x-a.x,c.y-a.y,a.x,a.y);
}

static CGRect subtreeExtent(CALayer *layer) {
    CGRect extent = layer.bounds;
    if (!layer.masksToBounds) {
        for (CALayer *child in layer.sublayers) {
            if (!child.hidden && child.opacity > 0)
                extent = CGRectUnion(extent,[layer convertRect:subtreeExtent(child) fromLayer:child]);
        }
    }
    return extent;
}

// Build a detached model tree only along branches containing drawables.
// QuartzCore renders regular subtrees (including UIKit text and custom
// drawing), then applies group opacity, clipping and transforms to the result.
static CALayer *compositingLayer(CALayer *source, CGFloat scale) {
    CALayer *copy = [CALayer layer];
    copy.bounds = source.bounds;
    copy.anchorPoint = source.anchorPoint;
    copy.position = source.position;
    copy.zPosition = source.zPosition;
    copy.transform = source.transform;
    if (!visibleExternal(source)) {
        CGRect bounds = subtreeExtent(source);
        CGFloat wp = ceil(bounds.size.width * scale), hp = ceil(bounds.size.height * scale);
        if (wp <= 0 || hp <= 0) return copy;
        if (!isfinite(wp) || !isfinite(hp) || wp > 16384 || hp > 16384) unsupported("UIKit subtree bitmap dimensions");
        CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
        CGContextRef context = CGBitmapContextCreate(NULL,wp,hp,8,(size_t)wp*4,space,kCGImageAlphaPremultipliedLast);
        CGColorSpaceRelease(space);
        if (!context) unsupported("UIKit subtree bitmap allocation");
        CGContextTranslateCTM(context,0,hp);
        CGContextScaleCTM(context,scale,-scale);
        CGContextTranslateCTM(context,-bounds.origin.x,-bounds.origin.y);
        [source renderInContext:context];
        CALayer *image = [CALayer layer];
        image.frame = bounds;
        image.contents = CFBridgingRelease(CGBitmapContextCreateImage(context));
        [copy addSublayer:image];
        CGContextRelease(context);
        return copy;
    }
    copy.opacity = source.opacity;
    copy.sublayerTransform = source.sublayerTransform;
    copy.masksToBounds = source.masksToBounds;
    copy.cornerRadius = source.cornerRadius;
    copy.maskedCorners = source.maskedCorners;
    copy.cornerCurve = source.cornerCurve;
    copy.backgroundColor = source.backgroundColor;
    copy.borderColor = source.borderColor;
    copy.borderWidth = source.borderWidth;
    copy.shadowColor = source.shadowColor;
    copy.shadowOffset = source.shadowOffset;
    copy.shadowOpacity = source.shadowOpacity;
    copy.shadowRadius = source.shadowRadius;
    copy.shadowPath = source.shadowPath;
    if (isDrawableLayer(source)) copy.contents = ipa_drawable_image((CAMetalLayer *)source.modelLayer);
    else if (ipa_slot_layer(source)) ipa_copy_slot(source,copy);
    else copy.contents = source.contents;
    // A slot's content is sized by the render server: FigVideoLayer leaves
    // contentsScale 0, which would make the copied image infinitely large.
    copy.contentsScale = source.contentsScale > 0 || !ipa_slot_layer(source) ? source.contentsScale : 1;
    copy.contentsGravity = source.contentsGravity;
    copy.contentsRect = source.contentsRect;
    copy.contentsCenter = source.contentsCenter;
    if (source.mask) copy.mask = compositingLayer(source.mask,scale);
    for (CALayer *child in source.sublayers)
        if (!child.hidden && child.opacity > 0 && !ipa_slot_stand_in(child)) [copy addSublayer:compositingLayer(child,scale)];
    return copy;
}

// Drawing a full window costs hundreds of milliseconds in one thread, nearly
// all of it in CoreGraphics' pixel loops. Between beginBands and endBands
// `bitmap` is a context that records: QuartzCore, UIKit and the App draw once,
// on this thread, into a CGDisplayList. Then several threads replay it, each
// for its own rows. An undivided replay gives the bytes of direct drawing.
// CoreGraphics resamples only the part of an image inside the context, so
// each band draws a few rows more on both sides than it keeps. What remains
// (samples/native/banded_draw.m) is one step in gradients and masks and a few
// in antialiased slanted edges.
// 21D61 CoreGraphics: CGDisplayListCreateWithRect 0x18996e574 (x0 auxiliary
// information or NULL, d0-d3 rectangle), CGDisplayListContextCreate
// 0x18994c00c (x0 list), CGDisplayListDrawInContext 0x18994d4fc (list, context).
typedef const void *DisplayList;
static DisplayList (*displayListCreate)(CFDictionaryRef, CGRect);
static CGContextRef (*displayListContext)(DisplayList);
static void (*displayListDraw)(DisplayList, CGContextRef);
typedef struct { CGContextRef target; DisplayList list; CFTimeInterval start; } Bands;
static int checkBands = -1;

static CGContextRef sameMemory(CGContextRef target) {
    return CGBitmapContextCreate(CGBitmapContextGetData(target),CGBitmapContextGetWidth(target),CGBitmapContextGetHeight(target),
        CGBitmapContextGetBitsPerComponent(target),CGBitmapContextGetBytesPerRow(target),
        CGBitmapContextGetColorSpace(target),CGBitmapContextGetBitmapInfo(target));
}
static void cancelBands(Bands *bands) { // also while an exception unwinds
    if (!bands->target) return;
    CGContextRelease(bitmap);
    CFRelease(bands->list);
    bitmap = bands->target;
    *bands = (Bands){0};
}
static void beginBands(Bands *bands) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        displayListCreate = dlsym(RTLD_DEFAULT,"CGDisplayListCreateWithRect");
        displayListContext = dlsym(RTLD_DEFAULT,"CGDisplayListContextCreate");
        displayListDraw = dlsym(RTLD_DEFAULT,"CGDisplayListDrawInContext");
        const char *check = getenv("IPA_CHECK_BANDS");
        checkBands = check ? atoi(check) : 0;
    });
    const size_t w = CGBitmapContextGetWidth(bitmap), h = CGBitmapContextGetHeight(bitmap);
    if (bands->target || !displayListCreate || !displayListContext || !displayListDraw || w*h < 512*512) return;
    DisplayList list = displayListCreate(NULL,CGRectMake(0,0,w,h));
    CGContextRef context = list ? displayListContext(list) : NULL;
    if (!context) { if (list) CFRelease(list); return; }
    // CoreGraphics skips a list whose bounds miss the context. One layer very far
    // away (UIKit puts the dots of a narrow UIPageControl at x = -2^66) makes
    // bounds whose other edge is lost in rounding: record only inside the window.
    CGContextClipToRect(context,CGRectMake(0,0,w,h));
    CGContextConcatCTM(context,CGContextGetCTM(bitmap));
    *bands = (Bands){bitmap,list,checkBands ? CACurrentMediaTime() : 0};
    bitmap = context;
}
static void replayBands(CGContextRef target, DisplayList list) {
    enum { most = 12, margin = 8 };
    static struct { uint8_t *rows; size_t size; } strips[most]; // the main thread draws
    const size_t w = CGBitmapContextGetWidth(target), h = CGBitmapContextGetHeight(target);
    const size_t row = CGBitmapContextGetBytesPerRow(target), count = MIN((size_t)most,h/64+1);
    uint8_t *data = CGBitmapContextGetData(target);
    dispatch_queue_t queue = dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE,0);
    size_t (^top)(size_t) = ^(size_t i) { const size_t low = h*i/count; return low < margin ? (size_t)0 : low-margin; };
    dispatch_apply(count,queue,^(size_t i) {
        @autoreleasepool {
            const size_t first = top(i), end = MIN(h,h*(i+1)/count+margin), size = (end-first)*row;
            if (strips[i].size < size) {
                free(strips[i].rows);
                strips[i].rows = malloc(size);
                strips[i].size = strips[i].rows ? size : 0;
            }
            if (!strips[i].rows) { unsupported("window band memory"); return; }
            memcpy(strips[i].rows,data+first*row,size); // what is drawn over
            CGContextRef context = CGBitmapContextCreate(strips[i].rows,w,end-first,CGBitmapContextGetBitsPerComponent(target),
                row,CGBitmapContextGetColorSpace(target),CGBitmapContextGetBitmapInfo(target));
            if (!context) { unsupported("window band context"); return; }
            CGContextTranslateCTM(context,0,-(CGFloat)(h-end));
            displayListDraw(list,context);
            CGContextRelease(context);
        }
    });
    dispatch_apply(count,queue,^(size_t i) {
        const size_t low = h*i/count;
        if (strips[i].rows) memcpy(data+low*row,strips[i].rows+(low-top(i))*row,(h*(i+1)/count-low)*row);
    });
}
static void endBands(Bands *bands) {
    if (!bands->target) return;
    CGContextRef target = bands->target;
    DisplayList list = bands->list;
    const CFTimeInterval start = bands->start;
    bands->target = NULL;
    CGContextRelease(bitmap); // completes the list
    bitmap = target;
    const CFTimeInterval recorded = checkBands ? CACurrentMediaTime() : 0;
    if (checkBands != 1) {
        replayBands(target,list);
        if (checkBands == 2) // only the times
            fprintf(stderr,"[ca-bands] %zux%zu at=%.0f record_us=%.0f bands_us=%.0f\n",CGBitmapContextGetWidth(target),
                    CGBitmapContextGetHeight(target),start*1e3,(recorded-start)*1e6,(CACurrentMediaTime()-recorded)*1e6);
    } else { // IPA_CHECK_BANDS=1: compare with an undivided replay, never in ordinary runs
        const size_t length = CGBitmapContextGetHeight(target)*CGBitmapContextGetBytesPerRow(target);
        uint8_t *pixels = CGBitmapContextGetData(target);
        NSData *before = [NSData dataWithBytes:pixels length:length];
        CFTimeInterval divided = CACurrentMediaTime();
        replayBands(target,list);
        divided = CACurrentMediaTime()-divided;
        NSData *result = [NSData dataWithBytes:pixels length:length];
        memcpy(pixels,before.bytes,length);
        CFTimeInterval whole = CACurrentMediaTime();
        CGContextRef context = sameMemory(target);
        displayListDraw(list,context);
        CGContextRelease(context);
        whole = CACurrentMediaTime()-whole;
        const uint8_t *other = result.bytes;
        size_t different = 0, above2 = 0, above8 = 0; int most = 0;
        for (size_t i=0; i<length; ++i) {
            const int d = abs(pixels[i]-other[i]);
            different += d!=0; above2 += d>2; above8 += d>8;
            if (d>most) most = d;
        }
        memcpy(pixels,other,length);
        fprintf(stderr,"[ca-bands] %zux%zu record_us=%.0f bands_us=%.0f whole_us=%.0f bytes=%zu different=%zu above2=%zu above8=%zu most=%d\n",
                CGBitmapContextGetWidth(target),CGBitmapContextGetHeight(target),(recorded-start)*1e6,divided*1e6,whole*1e6,
                length,different,above2,above8,most);
    }
    CFRelease(list);
}

static void renderTree(CALayer *layer) {
    if (!visibleExternal(layer)) { [layer renderInContext:bitmap]; return; }
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    [compositingLayer(layer,base.screen.scale) renderInContext:bitmap];
    [CATransaction commit];
}

// UIView.h promises NO when any of the visible content is missing. The local
// CAContext has no remote render server for UIKitCore's CARenderServerSnapshot.
// Keep UIKit's implementation for render-server effects and other kinds of
// external content that this in-process compositor cannot reproduce.
//
// A layer class is judged by its nearest ancestor defined in QuartzCore:
// subclasses from other images (UIKit's UIWindowLayer, WebKit's
// WKCompositingLayer) draw through contents and -drawInContext:, which
// renderInContext reproduces. QuartzCore's own special layers (backdrop,
// portal, layer host, transform, replicator, emitter...) and their subclasses
// are rendered by the render server alone.
static BOOL compositorDrawsClass(Class c) {
    static const char *quartzCore;
    if (!quartzCore) quartzCore = class_getImageName(CALayer.class);
    for (; c; c = class_getSuperclass(c)) {
        const char *image = class_getImageName(c);
        if (image && quartzCore && !strcmp(image, quartzCore)) break;
    }
    return c == CALayer.class || c == CAShapeLayer.class || c == CAGradientLayer.class || c == CATextLayer.class;
}

static BOOL snapshotLayersAvailable(CALayer *layer, BOOL updates) {
    if (layer.hidden || layer.opacity == 0) return YES;
    if (layer.animationKeys.count || layer.filters.count || layer.backgroundFilters.count ||
        layer.compositingFilter || layer.geometryFlipped ||
        !CATransform3DIsAffine(layer.transform) || !CATransform3DIsAffine(layer.sublayerTransform))
        return NO;
    if (isDrawableLayer(layer)) {
        if (!ipa_drawable_image((CAMetalLayer *)layer.modelLayer)) return NO;
    } else if ([layer isKindOfClass:CATransformLayer.class]) {
        // CATransformLayer.h: it draws none of its own properties and does not
        // flatten its sublayers. Without any of those properties, with group
        // opacity 1, 2D transforms (checked above) and coplanar sublayers, the
        // flattened tree renderInContext draws is the same picture.
        if (layer.opacity != 1 || layer.backgroundColor || layer.borderWidth > 0 || layer.contents ||
            layer.mask || layer.masksToBounds || layer.shadowOpacity > 0) return NO;
        for (CALayer *child in layer.sublayers)
            if (child.zPosition != 0) return NO;
    } else {
        if (!compositorDrawsClass(layer.class)) return NO;
        if (ipa_slot_layer(layer) && !ipa_slot_image(layer)) return NO;
        if (updates) [layer displayIfNeeded];
    }
    if (layer.mask && !snapshotLayersAvailable(layer.mask,updates)) return NO;
    for (CALayer *child in layer.sublayers)
        if (!snapshotLayersAvailable(child,updates)) return NO;
    return YES;
}

static BOOL drawHierarchy(UIView *view, SEL selector, CGRect destination, BOOL updates) {
    CGContextRef context = currentGraphicsContext();
    if (context && [NSThread isMainThread] && view.window && !CGRectIsEmpty(destination)) {
        if (updates) [view layoutIfNeeded];
        CALayer *layer = updates ? view.layer : view.layer.presentationLayer;
        CGRect bounds = layer.bounds;
        if (layer && !CGRectIsEmpty(bounds) && snapshotLayersAvailable(layer,updates)) {
            CGContextSaveGState(context);
            CGContextClipToRect(context,destination);
            CGContextTranslateCTM(context,destination.origin.x,destination.origin.y);
            CGContextScaleCTM(context,destination.size.width/bounds.size.width,destination.size.height/bounds.size.height);
            CGContextTranslateCTM(context,-bounds.origin.x,-bounds.origin.y);
            [CATransaction begin];
            [CATransaction setDisableActions:YES];
            CALayer *tree = visibleExternal(layer) ? compositingLayer(layer,view.window.screen.scale) : layer;
            [tree renderInContext:context];
            [CATransaction commit];
            CGContextRestoreGState(context);
            return YES;
        }
    }
    return ((BOOL (*)(id, SEL, CGRect, BOOL))originalHierarchyDrawing)(view,selector,destination,updates);
}

// 21D61 WebKit -[WKWebView _snapshotRectAfterScreenUpdates:rectInViewCoordinates:
// intoImageOfWidth:completionHandler:] (0x19cf7cc4c). After deferring during a
// resize (0x19cf7cc9c) and handing custom content views their own snapshot
// (0x19cf7cd68), a window with a display name that is not hidden
// (0x19cf7cdc8..0x19cf7cdf0) is snapshotted by the render server:
// CARenderServerRenderDisplayLayerWithTransformAndTimeOffset renders self.layer,
// scaled by imageWidth / rect width and translated by -rect.origin, into a new
// sRGB IOSurface of ceil(image size) (0x19cf7cf7c..0x19cf7d0e4), and the
// completion handler receives that surface as a CGImage, or NULL when the
// surface cannot be created. Here no render server holds the window: its layer
// tree is composited in this process, so the same layer is rendered with the
// same transform by the in-process compositor. A tree with content that
// compositor cannot reproduce yields NULL, which WebKit reports as an error.
static IMP originalWebSnapshot;
static Ivar webCustomContentView;

static void snapshotWebRect(UIView *web, SEL selector, BOOL updates, CGRect rect, CGFloat imageWidth,
                            void (^completion)(CGImageRef)) {
    SEL defer = sel_registerName("_shouldDeferGeometryUpdates");
    SEL contentView = sel_registerName("_currentContentView");
    SEL custom = sel_registerName("web_requiresCustomSnapshotting");
    SEL configuration = sel_registerName("displayConfiguration");
    UIScreen *screen = web.window.screen;
    id customView = object_getIvar(web, webCustomContentView);
    if (![NSThread isMainThread] || ((BOOL (*)(id, SEL))objc_msgSend)(web, defer) ||
        ((BOOL (*)(id, SEL))objc_msgSend)([customView class], custom) ||
        ![screen respondsToSelector:configuration] ||
        ![((id (*)(id, SEL))objc_msgSend)(screen, configuration) name] || web.window.hidden) {
        ((void (*)(id, SEL, BOOL, CGRect, CGFloat, id))originalWebSnapshot)(web,selector,updates,rect,imageWidth,completion);
        return;
    }
    UIView *content = ((UIView *(*)(id, SEL))objc_msgSend)(web, contentView);
    const CGRect contentRect = [web convertRect:rect toView:content];
    const CGFloat imageHeight = imageWidth / contentRect.size.width * contentRect.size.height;
    // WebCore::expandedIntSize(FloatSize) rounds each float dimension up.
    const float fw = ceilf((float)imageWidth), fh = ceilf((float)imageHeight);
    CALayer *layer = web.layer;
    if (updates) [CATransaction flush];
    if (!(fw > 0 && fh > 0 && fw <= 16384 && fh <= 16384) || !snapshotLayersAvailable(layer,updates)) {
        completion(NULL);
        return;
    }
    const size_t width = (size_t)fw, height = (size_t)fh;
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    // IOSurface 'BGRA': premultiplied alpha first, 32-bit little endian.
    CGContextRef context = CGBitmapContextCreate(NULL,width,height,8,width*4,space,
        kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
    CGColorSpaceRelease(space);
    if (!context) { completion(NULL); return; }
    // The surface's first row is its top; the render server draws layers in
    // their own top-left coordinate space.
    const CGFloat scale = imageWidth / rect.size.width;
    CGContextTranslateCTM(context,0,height);
    CGContextScaleCTM(context,scale,-scale);
    CGContextTranslateCTM(context,-rect.origin.x,-rect.origin.y);
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    CALayer *tree = visibleExternal(layer) ? compositingLayer(layer,screen.scale) : layer;
    [tree renderInContext:context];
    [CATransaction commit];
    CGImageRef image = CGBitmapContextCreateImage(context);
    CGContextRelease(context);
    completion(image);
    if (image) CGImageRelease(image);
}

static void installWebSnapshot(void) {
    static BOOL installed;
    Class web = objc_lookUpClass("WKWebView");
    if (installed || !web) return;
    installed = YES;
    Method snapshot = class_getInstanceMethod(web,
        sel_registerName("_snapshotRectAfterScreenUpdates:rectInViewCoordinates:intoImageOfWidth:completionHandler:"));
    webCustomContentView = class_getInstanceVariable(web, "_customContentView");
    if (!snapshot || !webCustomContentView ||
        ![web instancesRespondToSelector:sel_registerName("_shouldDeferGeometryUpdates")] ||
        ![web instancesRespondToSelector:sel_registerName("_currentContentView")]) {
        unsupported("-[WKWebView _snapshotRectAfterScreenUpdates:rectInViewCoordinates:intoImageOfWidth:completionHandler:]");
        return;
    }
    originalWebSnapshot = method_setImplementation(snapshot,(IMP)snapshotWebRect);
}

// WebKit may be loaded after the first window, by dlopen.
static void imageAdded(const struct mach_header *header, intptr_t slide) {
    Dl_info info;
    if (!dladdr(header,&info) || !info.dli_fname) return;
    const size_t n = strlen(info.dli_fname);
    if (n >= 7 && !strcmp(info.dli_fname + n - 7, "/WebKit"))
        dispatch_async(dispatch_get_main_queue(), ^{ installWebSnapshot(); });
}

// A plane of a container's own drawing (background, border, contents)
// without its sublayers, when a drawable inside it is a plane of its own.
@interface IPAOwnContentLayer : CALayer
@property (nonatomic, weak) CALayer *source;
@end
@implementation IPAOwnContentLayer
@end

static NSMapTable<CALayer *, IPAOwnContentLayer *> *ownContents;
static IPAOwnContentLayer *ownContent(CALayer *layer) {
    if (!ownContents) ownContents = [NSMapTable weakToStrongObjectsMapTable];
    IPAOwnContentLayer *own = [ownContents objectForKey:layer];
    if (!own) {
        own = [IPAOwnContentLayer new];
        own.source = layer;
        [ownContents setObject:own forKey:layer];
    }
    return own;
}
static CALayer *sourceLayer(CALayer *item) {
    return [item isKindOfClass:IPAOwnContentLayer.class] ? ((IPAOwnContentLayer *)item).source : item;
}

// CALayer.h: maskedCorners selects Min/Max X and Y in layer coordinates.
// QuartzCore 21D61 renderInContext: rounds all four corners of a solid
// background even for a single-bit mask. Build the circular clip before
// transforming into the window, also for clipped child and drawable planes.
static CGPathRef cornerPath(CGRect bounds, CGFloat radius, CACornerMask mask, const CGAffineTransform *t) {
    if (radius <= 0 || !(mask & 15)) return CGPathCreateWithRect(bounds,t);
    if ((mask & 15) == 15) return CGPathCreateWithRoundedRect(bounds,radius,radius,t);
    const CGFloat x = CGRectGetMinX(bounds), y = CGRectGetMinY(bounds);
    const CGFloat X = CGRectGetMaxX(bounds), Y = CGRectGetMaxY(bounds);
    CGMutablePathRef p = CGPathCreateMutable();
    CGPathMoveToPoint(p,NULL,CGRectGetMidX(bounds),y);
    if (mask & kCALayerMaxXMinYCorner) CGPathAddArcToPoint(p,NULL,X,y,X,Y,radius);
    else CGPathAddLineToPoint(p,NULL,X,y);
    if (mask & kCALayerMaxXMaxYCorner) CGPathAddArcToPoint(p,NULL,X,Y,x,Y,radius);
    else CGPathAddLineToPoint(p,NULL,X,Y);
    if (mask & kCALayerMinXMaxYCorner) CGPathAddArcToPoint(p,NULL,x,Y,x,y,radius);
    else CGPathAddLineToPoint(p,NULL,x,Y);
    if (mask & kCALayerMinXMinYCorner) CGPathAddArcToPoint(p,NULL,x,y,X,y,radius);
    else CGPathAddLineToPoint(p,NULL,x,y);
    CGPathCloseSubpath(p);
    if (!t) return p;
    CGPathRef result = CGPathCreateCopyByTransformingPath(p,t);
    CGPathRelease(p);
    return result;
}

// The container alone, as QuartzCore draws it below its sublayers.
static void renderOwnContent(CALayer *source) {
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    CALayer *copy = [CALayer layer];
    copy.bounds = source.bounds;
    copy.masksToBounds = source.masksToBounds;
    copy.cornerRadius = source.cornerRadius;
    copy.maskedCorners = source.maskedCorners;
    copy.cornerCurve = source.cornerCurve;
    copy.backgroundColor = source.backgroundColor;
    copy.borderColor = source.borderColor;
    copy.borderWidth = source.borderWidth;
    if (ipa_slot_layer(source)) ipa_copy_slot(source,copy);
    else copy.contents = source.contents;
    // A slot's content is sized by the render server: FigVideoLayer leaves
    // contentsScale 0, which would make the copied image infinitely large.
    copy.contentsScale = source.contentsScale > 0 || !ipa_slot_layer(source) ? source.contentsScale : 1;
    copy.contentsGravity = source.contentsGravity;
    copy.contentsRect = source.contentsRect;
    copy.contentsCenter = source.contentsCenter;
    copy.geometryFlipped = source.geometryFlipped;
    if (copy.cornerRadius > 0 && (copy.maskedCorners & 15) != 15 && !copy.contents &&
        !copy.borderWidth && !copy.geometryFlipped && [copy.cornerCurve isEqual:kCACornerCurveCircular]) {
        const CGRect b = copy.bounds;
        CGPathRef path = cornerPath(b,MIN(copy.cornerRadius,MIN(b.size.width,b.size.height)*0.5),copy.maskedCorners,NULL);
        CGContextAddPath(bitmap,path);
        CGContextClip(bitmap);
        CGPathRelease(path);
        copy.cornerRadius = 0;
    }
    [copy renderInContext:bitmap];
    [CATransaction commit];
}

static void renderOverlay(CALayer *item, CALayer *root) {
    CALayer *layer = sourceLayer(item);
    if (!layer) return;
    CGContextSaveGState(bitmap);
    for (CALayer *p = layer; p; p = p.superlayer) {
        if (!CATransform3DIsAffine(p.transform) || (p != layer && !CATransform3DIsAffine(p.sublayerTransform)))
            unsupported("perspective UIKit overlay container");
        if (p != layer) {
            if (p.mask || p.opacity < 1) unsupported("masked or translucent UIKit overlay ancestor");
            if (p.masksToBounds) {
                CGAffineTransform t = toRoot(p,root);
                CGFloat radius = fmin(p.cornerRadius,fmin(p.bounds.size.width,p.bounds.size.height)*0.5);
                CGPathRef path = cornerPath(p.bounds,radius,p.maskedCorners,&t);
                CGContextAddPath(bitmap,path);
                CGContextClip(bitmap);
                CGPathRelease(path);
            }
        }
        if (p == root || [(id)p.delegate isKindOfClass:windowClass]) break;
    }
    CGContextConcatCTM(bitmap,toRoot(layer,root));
    if (item != layer) renderOwnContent(layer);
    else renderTree(layer);
    CGContextRestoreGState(bitmap);
}

// A window in front of `to`, in its coordinates.
static void renderWindow(UIWindow *w, UIWindow *to) {
    CALayer *layer = w.layer;
    if (layer.opacity <= 0) return;
    if (!CATransform3DIsAffine(layer.transform)) { unsupported("perspective UIWindow"); return; }
    const CGPoint a = [w convertPoint:CGPointZero toWindow:to], b = [w convertPoint:CGPointMake(1,0) toWindow:to],
                  c = [w convertPoint:CGPointMake(0,1) toWindow:to];
    CGContextSaveGState(bitmap);
    CGContextConcatCTM(bitmap, CGAffineTransformMake(b.x-a.x,b.y-a.y,c.x-a.x,c.y-a.y,a.x,a.y));
    renderTree(layer);
    CGContextRestoreGState(bitmap);
}

// Recognize a plain full-frame drawable through transparent containers. Any
// clipping, decoration, sibling content or transform keeps the QuartzCore
// path. This is a layer-geometry optimization, independent of the application.
static BOOL emptyLayerTree(CALayer *layer) {
    if (layer.hidden || layer.opacity <= 0) return YES;
    // Unknown subclasses may draw without a contents image (e.g. CAShapeLayer).
    if (layer.class != CALayer.class && layer.class != objc_lookUpClass("UIWindowLayer")) return NO;
    if (layer.contents || layer.borderWidth || layer.shadowOpacity || layer.filters.count ||
        layer.backgroundFilters.count || layer.compositingFilter ||
        (layer.backgroundColor && CGColorGetAlpha(layer.backgroundColor) > 0)) return NO;
    for (CALayer *child in layer.sublayers) if (!emptyLayerTree(child)) return NO;
    return YES;
}

static CAMetalLayer *plainFullFrameDrawable(CALayer *layer, CALayer *root) {
    if (layer.hidden || layer.opacity != 1 || layer.mask || layer.cornerRadius || layer.borderWidth ||
        layer.shadowOpacity || layer.filters.count || layer.backgroundFilters.count || layer.compositingFilter ||
        layer.geometryFlipped || !CATransform3DIsIdentity(layer.sublayerTransform) ||
        !CATransform3DIsAffine(layer.transform) ||
        (layer.backgroundColor && CGColorGetAlpha(layer.backgroundColor) > 0)) return nil;
    CGAffineTransform t = toRoot(layer,root);
    if (fabs(t.a-1)>1e-6 || fabs(t.d-1)>1e-6 || fabs(t.b)>1e-6 || fabs(t.c)>1e-6) return nil;
    CGRect frame = CGRectApplyAffineTransform(layer.bounds,t);
    if (!CGRectEqualToRect(frame,root.bounds)) return nil;
    CAMetalLayer *found = isDrawableLayer(layer) ? (id)layer : nil;
    if (found) {
        if (![layer.contentsGravity isEqualToString:kCAGravityResize] ||
            !CGRectEqualToRect(layer.contentsRect,CGRectMake(0,0,1,1)) ||
            !CGRectEqualToRect(layer.contentsCenter,CGRectMake(0,0,1,1))) return nil;
    } else if (layer.contents || layer.class != CALayer.class) return nil;
    for (CALayer *child in layer.sublayers) {
        if (emptyLayerTree(child)) continue;
        if (found) return nil;
        found = plainFullFrameDrawable(child,root);
        if (!found) return nil;
    }
    return found;
}

// Split only branches with plain rectangular geometry. Ordinary subtrees are
// still rendered by QuartzCore, at their exact position between Metal planes.
// Effects spanning a Metal branch retain the reference compositor.
static BOOL isBackdrop(CALayer *layer) {
    static Class cls;
    if (!cls) cls = objc_lookUpClass("CABackdropLayer");
    return cls && [layer isKindOfClass:cls];
}

// UIKit puts the backdrop below the tint, content and controls. A mask on
// any enclosing view applies to both the backdrop and its ordinary content.
static CALayer *leadingBackdrop(CALayer *layer) {
    if (isBackdrop(layer)) return layer.filters.count ? layer : nil;
    if (layer.contents || layer.borderWidth || layer.shadowOpacity ||
        (layer.backgroundColor && CGColorGetAlpha(layer.backgroundColor)>0)) return nil;
    for (CALayer *child in orderedChildren(layer)) {
        if (!emptyLayerTree(child)) return leadingBackdrop(child);
    }
    return nil;
}

static BOOL hasBackdrop(CALayer *layer) {
    if (layer.hidden || layer.opacity <= 0) return NO;
    if (isBackdrop(layer) && layer.filters.count) return YES;
    for (CALayer *child in layer.sublayers) if (hasBackdrop(child)) return YES;
    return NO;
}

// The coverage of `effect`: white where it shows, through the clips, masks
// and opacities of its ancestors. A backdrop covers its bounds (its corner
// radius rounds them); a drawable's picture covers `fill`, in its own
// coordinates, which its bounds clip only with masksToBounds.
static void renderCoverage(CALayer *effect, CALayer *root, CGFloat scale, const CGRect *fill) {
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    CALayer *child = nil;
    CGColorSpaceRef gray = CGColorSpaceCreateDeviceGray();
    CGFloat components[] = {1,1};
    CGColorRef white = CGColorCreate(gray,components);
    CGColorSpaceRelease(gray);
    for (CALayer *p = effect; p; p = p.superlayer) {
        CALayer *copy = [CALayer layer];
        copy.bounds = p.bounds; copy.anchorPoint = p.anchorPoint; copy.position = p.position;
        copy.transform = p.transform; copy.sublayerTransform = p.sublayerTransform;
        copy.masksToBounds = p.masksToBounds; copy.cornerRadius = p.cornerRadius;
        copy.maskedCorners = p.maskedCorners; copy.cornerCurve = p.cornerCurve; copy.opacity = p.opacity;
        if (p.mask) copy.mask = compositingLayer(p.mask,scale);
        if (child) [copy addSublayer:child];
        else if (fill) {
            CALayer *picture = [CALayer layer];
            picture.frame = *fill;
            picture.backgroundColor = white;
            [copy addSublayer:picture];
        } else copy.backgroundColor = white;
        child = copy;
        if (p == root) break;
        if ([(id)p.delegate isKindOfClass:windowClass]) {
            CGContextConcatCTM(bitmap,toRoot(p,root));
            break;
        }
    }
    CGColorRelease(white);
    [child renderInContext:bitmap];
    [CATransaction commit];
}

// The last bitmap of one plane. Its memory is used again, because new memory
// of the size of the screen costs more than the drawing.
@interface IPAPlaneBitmap : NSObject {
@public
    CGContextRef context;
    NSArray *key;
    NSData *placement;
    BOOL drawsSlot;
}
@end
@implementation IPAPlaneBitmap
- (void)dealloc { if (context) CGContextRelease(context); }
@end
static NSMapTable<CALayer *, IPAPlaneBitmap *> *planeBitmaps;

static CGContextRef planeContext(CALayer *layer, size_t width, size_t height) {
    if (!planeBitmaps) planeBitmaps = [NSMapTable weakToStrongObjectsMapTable];
    IPAPlaneBitmap *plane = [planeBitmaps objectForKey:layer];
    if (!plane) [planeBitmaps setObject:plane = [IPAPlaneBitmap new] forKey:layer];
    plane->key = nil;
    plane->placement = nil;
    if (plane->context && CGBitmapContextGetWidth(plane->context) == width && CGBitmapContextGetHeight(plane->context) == height) {
        CGContextClearRect(plane->context,CGRectMake(0,0,width,height));
        return plane->context;
    }
    if (plane->context) CGContextRelease(plane->context);
    CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
    plane->context = CGBitmapContextCreate(NULL,width,height,8,width*4,space,kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGColorSpaceRelease(space);
    return plane->context;
}

static NSString *numbers(CGFloat a, CGFloat b, CGFloat c, CGFloat d) {
    return [NSString stringWithFormat:@"%.3f %.3f %.3f %.3f",a,b,c,d];
}
static NSArray *colorKey(CGColorRef color) { return @[@(color ? CGColorGetAlpha(color) : 0)]; }

// Everything that gives the coverage of an effect its shape, relative to the
// effect: equal keys have the same bitmap, wherever the effect is on the
// screen. nil when a mask draws more than one path. A coverage without any
// shape, the whole of the effect at one opacity, has `uniform` set.
// `outline` is the path of a single mask without any other shape, in the
// coordinates of the window.
static NSArray *coverageKey(CALayer *effect, CALayer *root, CGRect frame, CGFloat scale, CGFloat *uniform, CGPathRef *outline) {
    CAShapeLayer *only = nil;
    CGAffineTransform place = CGAffineTransformIdentity;
    unsigned shapes = 0;
    const CGAffineTransform inverse = CGAffineTransformInvert(toRoot(effect,root));
    NSMutableArray *key = [NSMutableArray arrayWithObjects:@(frame.size.width*scale),@(frame.size.height*scale),nil];
    const CGPoint origin = CGPointApplyAffineTransform(frame.origin,inverse);
    BOOL shaped = NO;
    CGFloat opacity = 1;
    void (^add)(CALayer *, CGAffineTransform) = ^(CALayer *p, CGAffineTransform t) {
        [key addObject:[NSString stringWithFormat:@"%.3f %.3f %.3f %.3f %.3f %.3f %@ %.3f %lu %@ %.4f %d",t.a,t.b,t.c,t.d,t.tx,t.ty,
                        numbers(p.bounds.origin.x,p.bounds.origin.y,p.bounds.size.width,p.bounds.size.height),p.cornerRadius,(unsigned long)p.maskedCorners,p.cornerCurve,p.opacity,p.masksToBounds]];
    };
    for (CALayer *p = effect; p; p = p.superlayer) {
        const CGAffineTransform t = toRoot(p,root), relative = CGAffineTransformConcat(t,inverse);
        opacity *= p.opacity;
        if (p.mask) {
            CALayer *mask = p.mask;
            if (![mask isKindOfClass:CAShapeLayer.class] || mask.sublayers.count || mask.mask || mask.contents) return nil;
            CAShapeLayer *shape = (id)mask;
            if (shape.shadowOpacity || shape.borderWidth || shape.lineDashPattern) return nil;
            add(mask,CGAffineTransformConcat(CGAffineTransformMakeTranslation(mask.position.x,mask.position.y),relative));
            [key addObject:@[numbers(mask.anchorPoint.x,mask.anchorPoint.y,0,0),@(mask.transform.m11),@(mask.transform.m12),@(mask.transform.m21),
                             @(mask.transform.m22),@(mask.transform.m41),@(mask.transform.m42),
                             colorKey(shape.fillColor),colorKey(shape.strokeColor),colorKey(shape.backgroundColor),
                             @(shape.lineWidth),shape.fillRule ?: @"",@(shape.strokeStart),@(shape.strokeEnd)]];
            CGPathRef path = shape.path ? CGPathCreateCopy(shape.path) : NULL;
            [key addObject:path ? CFBridgingRelease(path) : NSNull.null];
            shaped = YES;
            ++shapes;
            if (path && shape.fillColor && !shape.strokeColor && !shape.backgroundColor && !mask.masksToBounds && !mask.cornerRadius &&
                CATransform3DIsAffine(mask.transform)) {
                only = shape;
                const CGRect b = mask.bounds;
                place = CGAffineTransformMakeTranslation(-b.origin.x-mask.anchorPoint.x*b.size.width,-b.origin.y-mask.anchorPoint.y*b.size.height);
                place = CGAffineTransformConcat(place,CATransform3DGetAffineTransform(mask.transform));
                place = CGAffineTransformConcat(place,CGAffineTransformMakeTranslation(mask.position.x,mask.position.y));
                place = CGAffineTransformConcat(place,t);
            }
        }
        if (p != effect && p.masksToBounds) {
            const BOOL outside = p.cornerRadius || t.b || t.c || !CGRectContainsRect(CGRectInset(CGRectApplyAffineTransform(p.bounds,t),-0.01,-0.01),frame);
            if (outside) { add(p,relative); shaped = YES; ++shapes; }
        } else if (p == effect) {
            if (p.cornerRadius || t.b || t.c) { add(p,CGAffineTransformIdentity); shaped = YES; ++shapes; }
        }
        if (p == root || [(id)p.delegate isKindOfClass:windowClass]) break;
    }
    *uniform = shaped ? -1 : opacity;
    *outline = NULL;
    if (shapes == 1 && only) {
        *outline = CGPathCreateCopyByTransformingPath(only.path,&place);
        *uniform = opacity * only.opacity * CGColorGetAlpha(only.fillColor);
        if ([only.fillRule isEqualToString:kCAFillRuleEvenOdd]) *uniform = -2 - *uniform;
    }
    [key addObject:[NSString stringWithFormat:@"%.2f %.2f %.4f",origin.x*scale,origin.y*scale,opacity]];
    return key;
}

// The part of a drawable that the window shows, in the window's points, and
// the same part of the drawable relative to its size. CALayer.h
// contentsGravity: resize stretches the picture over the bounds, resizeAspect
// fits it and resizeAspectFill fills them, both centered. Contents are not
// clipped by their own bounds unless masksToBounds; rectangular clips of
// the ancestors and the window apply. NO for what planes cannot show.
static BOOL drawablePlacement(CAMetalLayer *layer, CALayer *root, CGRect *visible, CGRect *crop, BOOL *shaped,
                              CGRect *contentRect) {
    *visible = *crop = CGRectZero;
    *shaped = layer.masksToBounds && layer.cornerRadius > 0;
    if (!CGRectEqualToRect(layer.contentsRect,CGRectMake(0,0,1,1)) ||
        !CGRectEqualToRect(layer.contentsCenter,CGRectMake(0,0,1,1))) return NO;
    const CGAffineTransform t = toRoot(layer,root);
    if (fabs(t.b)>1e-6 || fabs(t.c)>1e-6 || t.a <= 0 || t.d <= 0) return NO;
    const CGRect bounds = CGRectApplyAffineTransform(layer.bounds,t);
    CGRect content = bounds;
    NSString *gravity = layer.contentsGravity;
    if ([gravity isEqualToString:kCAGravityResizeAspect] || [gravity isEqualToString:kCAGravityResizeAspectFill]) {
        const CGSize size = layer.drawableSize;
        if (size.width <= 0 || size.height <= 0) return NO;
        const CGFloat sx = bounds.size.width/size.width, sy = bounds.size.height/size.height;
        const CGFloat s = [gravity isEqualToString:kCAGravityResizeAspect] ? fmin(sx,sy) : fmax(sx,sy);
        content = CGRectMake(CGRectGetMidX(bounds)-size.width*s/2,CGRectGetMidY(bounds)-size.height*s/2,size.width*s,size.height*s);
    } else if (![gravity isEqualToString:kCAGravityResize]) return NO;
    if (CGRectIsEmpty(content)) return YES;
    CGRect clip = root.bounds;
    if (layer.masksToBounds) clip = CGRectIntersection(clip,bounds);
    for (CALayer *p = layer.superlayer; p; p = p.superlayer) {
        if (p.mask || p.opacity != 1 || !CATransform3DIsAffine(p.transform)) return NO;
        if (p.masksToBounds) {
            if (p.cornerRadius) *shaped = YES; // a coverage bitmap rounds the plane
            const CGAffineTransform pt = toRoot(p,root);
            if (fabs(pt.b)>1e-6 || fabs(pt.c)>1e-6) return NO;
            clip = CGRectIntersection(clip,CGRectApplyAffineTransform(p.bounds,pt));
        }
        if (p == root || [(id)p.delegate isKindOfClass:windowClass]) break;
    }
    const CGRect shown = CGRectIntersection(content,clip);
    if (CGRectIsEmpty(shown)) return YES;
    if (contentRect) *contentRect = content;
    *visible = shown;
    *crop = CGRectMake((shown.origin.x-content.origin.x)/content.size.width,(shown.origin.y-content.origin.y)/content.size.height,
                       shown.size.width/content.size.width,shown.size.height/content.size.height);
    return YES;
}

// The drawable maps onto the whole window (within a point, and less than 1%
// of it cropped): it is the window's base picture. So is one of that extent
// in a placement that planes cannot show. A smaller one in such a placement,
// a label in a view that fades in, is a part of the window like any other.
static BOOL coversWindow(CAMetalLayer *layer, CALayer *root) {
    CGRect visible, crop; BOOL shaped;
    const CGRect b = root.bounds;
    if (!drawablePlacement(layer,root,&visible,&crop,&shaped,NULL))
        return CGRectContainsRect(CGRectApplyAffineTransform(layer.bounds,toRoot(layer,root)),CGRectInset(b,1,1));
    return fabs(CGRectGetMinX(visible)-CGRectGetMinX(b)) < 1 && fabs(CGRectGetMinY(visible)-CGRectGetMinY(b)) < 1 &&
           fabs(CGRectGetMaxX(visible)-CGRectGetMaxX(b)) < 1 && fabs(CGRectGetMaxY(visible)-CGRectGetMaxY(b)) < 1 &&
           crop.size.width > 0.99 && crop.size.height > 0.99;
}

// QuartzCore 21D61 puts a CAImageQueue in CAMetalLayer.contents even
// before nextDrawable. Check the queue without collecting its images.
// GetUnconsumedImageCount (0x18964a8b0) accepts two optional double*
// outputs. GetDisplayedPixelCount (0x18964a9c0) returns a uint32_t.
static BOOL emptyDrawableContents(id contents) {
    if (!contents) return YES;
    static uint64_t (*pending)(CFTypeRef,double *,double *);
    static uint32_t (*displayed)(CFTypeRef);
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        pending = dlsym(RTLD_DEFAULT,"CAImageQueueGetUnconsumedImageCount");
        displayed = dlsym(RTLD_DEFAULT,"CAImageQueueGetDisplayedPixelCount");
    });
    CFTypeRef queue = (__bridge CFTypeRef)contents;
    return pending && displayed && ipa_image_queue(contents) &&
           pending(queue,NULL,NULL) == 0 && displayed(queue) == 0;
}

static CALayer *declinedAt; // diagnostics: the layer that kept a frame from the planes, and where
static int declinedLine;
static BOOL appendOverlayPlanes(CALayer *layer, CALayer *root, NSMutableArray *items) {
    if (emptyLayerTree(layer)) return YES;
    if (!visibleMetal(layer)) {
        CALayer *effect = leadingBackdrop(layer);
        // Split a container when its own drawing or another child must be
        // drawn before a backdrop, or when sibling effect views sample each
        // other's output. Its own background, border and contents are then a
        // plane below the children (a tab bar's tint under its blur).
        if (!isBackdrop(layer) && !layer.mask && layer.opacity==1 && !layer.shadowOpacity && !layer.filters.count &&
            !layer.backgroundFilters.count && !layer.compositingFilter &&
            (layer.class==CALayer.class || [(id)layer.delegate isKindOfClass:windowClass])) {
            NSUInteger effects=0;
            for (CALayer *child in layer.sublayers) if (hasBackdrop(child)) ++effects;
            if (effects>1 || (effects && !effect)) {
                if (layer.contents || layer.borderWidth || (layer.backgroundColor && CGColorGetAlpha(layer.backgroundColor)>0))
                    [items addObject:ownContent(layer)];
                for (CALayer *child in orderedChildren(layer)) if (!appendOverlayPlanes(child,root,items)) { if (!declinedAt) { declinedAt = layer; declinedLine = __LINE__; } return NO; }
                return items.count <= 128;
            }
        }
        if (effect) [items addObject:effect];
        if (layer != effect) [items addObject:layer];
        return YES;
    }
    // A branch with a drawable: its containers are split. Their own drawing
    // is a plane below their sublayers. A rounded clip applies to each plane
    // (renderOverlay's clip, a drawable's coverage bitmap); a group opacity,
    // a mask or a filter would have to apply to the planes together.
    if (layer.hidden || layer.opacity != 1 || layer.mask || layer.shadowOpacity || layer.filters.count ||
        layer.backgroundFilters.count || layer.compositingFilter || layer.geometryFlipped ||
        !CATransform3DIsIdentity(layer.sublayerTransform) ||
        !CATransform3DIsAffine(layer.transform)) { if (!declinedAt) { declinedAt = layer; declinedLine = __LINE__; } return NO; }
    CGAffineTransform t = toRoot(layer,root);
    if (fabs(t.a-1)>1e-6 || fabs(t.d-1)>1e-6 || fabs(t.b)>1e-6 || fabs(t.c)>1e-6) { if (!declinedAt) { declinedAt = layer; declinedLine = __LINE__; } return NO; }
    if (isDrawableLayer(layer)) {
        // Its picture is the last drawable (QuartzCore keeps that in contents).
        if (layer.borderWidth || (layer.backgroundColor && CGColorGetAlpha(layer.backgroundColor)>0)) { if (!declinedAt) { declinedAt = layer; declinedLine = __LINE__; } return NO; }
        // A drawable outside the window or its clips contributes no pixels.
        // Its children can still extend into the window when it does not clip them.
        CGRect visible, crop; BOOL shaped;
        if (!drawablePlacement((CAMetalLayer *)layer,root,&visible,&crop,&shaped,NULL)) { if (!declinedAt) { declinedAt = layer; declinedLine = __LINE__; } return NO; }
        if (!CGRectIsEmpty(visible)) {
            BOOL empty = NO;
            if (ipa_can_present_overlay_texture((id)layer,&empty)) {
                [items addObject:layer];
            } else if (!empty || !emptyDrawableContents(layer.contents)) {
                if (!declinedAt) { declinedAt = layer; declinedLine = __LINE__; }
                return NO;
            }
            // Before the first presentation only the drawable itself is
            // absent. Its children below still inherit placement and clips.
        }
    } else {
        if (layer.class != CALayer.class && ![(id)layer.delegate isKindOfClass:windowClass]) { if (!declinedAt) { declinedAt = layer; declinedLine = __LINE__; } return NO; }
        if (layer.contents || layer.borderWidth || (layer.backgroundColor && CGColorGetAlpha(layer.backgroundColor)>0))
            [items addObject:ownContent(layer)];
    }
    for (CALayer *child in orderedChildren(layer)) if (!appendOverlayPlanes(child,root,items)) { if (!declinedAt) { declinedAt = layer; declinedLine = __LINE__; } return NO; }
    return items.count <= 128;
}

static BOOL needsRaster(CALayer *item) {
    // A container's own drawing changes with the container, not its sublayers.
    if (item != sourceLayer(item)) {
        for (CALayer *p=sourceLayer(item); p; p=p.superlayer) if ([changedLayers containsObject:p]) return YES;
        return NO;
    }
    for (CALayer *p=item; p; p=p.superlayer) if ([changedLayers containsObject:p]) return YES;
    for (CALayer *changed in changedLayers)
        for (CALayer *p=changed; p; p=p.superlayer) if (p==item) return YES;
    return NO;
}

// An ordinary bitmap belongs to a layer, not the position of its texture
// in the GPU overlay list. An ancestor also commits when a sibling changes.
// Capture exactly what renderOverlay reads outside this subtree so that a
// reorder can republish the previous bitmap in a different texture slot.
// No rounded string comparisons: subpixel shifts change edge samples.
static NSData *rasterPlacement(CALayer *layer, CALayer *root, CGRect frame, CGFloat scale) {
    if (sourceLayer(layer) != layer || !CATransform3DIsAffine(layer.transform)) return nil;
    NSMutableData *key = [NSMutableData dataWithBytes:&frame length:sizeof frame];
    [key appendBytes:&scale length:sizeof scale];
    CGAffineTransform t = toRoot(layer,root);
    [key appendBytes:&t length:sizeof t];
    if (layer == root || [(id)layer.delegate isKindOfClass:windowClass]) return key;
    for (CALayer *p = layer.superlayer; p; p = p.superlayer) {
        if (p.mask || p.opacity < 1 || !CATransform3DIsAffine(p.transform) ||
            !CATransform3DIsAffine(p.sublayerTransform)) return nil;
        if (p.masksToBounds) {
            t = toRoot(p,root);
            CGRect bounds = p.bounds;
            CGFloat radius = p.cornerRadius;
            CACornerMask corners = p.maskedCorners;
            [key appendBytes:&t length:sizeof t];
            [key appendBytes:&bounds length:sizeof bounds];
            [key appendBytes:&radius length:sizeof radius];
            [key appendBytes:&corners length:sizeof corners];
        }
        if (p == root || [(id)p.delegate isKindOfClass:windowClass]) return key;
    }
    return nil;
}

static BOOL subtreeChanged(CALayer *layer) {
    if ([changedLayers containsObject:layer]) return YES;
    for (CALayer *changed in changedLayers)
        for (CALayer *p=changed.superlayer; p; p=p.superlayer) if (p==layer) return YES;
    return NO;
}

// renderOwnContent paints a fresh CALayer without sublayers. For the
// contents-free case its entire input is the placement above plus these
// properties. A descendant commit alone cannot change that picture.
// Retain the immutable colors (including their color spaces) and compare
// raw geometry; never reuse a slot, mutable image or pattern fill here.
static NSArray *ownPaintKey(CALayer *layer) {
    if (!layer || layer.contents || ipa_slot_layer(layer)) return nil;
    CGColorRef fill = layer.backgroundColor, border = layer.borderColor;
    if ((fill && CGColorGetPattern(fill)) || (border && CGColorGetPattern(border))) return nil;
    const CGRect bounds = layer.bounds;
    return @[[NSData dataWithBytes:&bounds length:sizeof bounds],
             @(layer.masksToBounds), @(layer.cornerRadius), @(layer.maskedCorners),
             layer.cornerCurve ?: @"", @(layer.geometryFlipped), @(layer.borderWidth),
             (__bridge id)fill ?: NSNull.null, (__bridge id)border ?: NSNull.null];
}

static CGRect overlayPlaneFrame(CALayer *item, CALayer *root, CGRect bounds, CGFloat scale) {
    CALayer *layer = sourceLayer(item);
    if (!layer) return CGRectZero;
    const BOOL metal = isDrawableLayer(layer);
    if (metal) {
        CGRect visible, crop; BOOL shaped;
        drawablePlacement((CAMetalLayer *)layer,root,&visible,&crop,&shaped,NULL);
        return CGRectIntersection(bounds,visible);
    }
    // Own drawing without sublayers: within the bounds, unless contents
    // overflow them.
    const BOOL own = item != layer && (layer.masksToBounds || !layer.contents);
    const BOOL bounded = own || (!layer.shadowOpacity && !layer.filters.count &&
        (layer.masksToBounds || (layer.class == CALayer.class && !layer.sublayers.count)));
    if (!metal && !bounded && !(isBackdrop(layer) && layer.filters.count)) return bounds;
    CGRect extent = CGRectApplyAffineTransform(layer.bounds,toRoot(layer,root));
    CGRect frame = CGRectIntersection(bounds,extent);
    // A Metal plane and the coverage of an effect move without being drawn again.
    if (CGRectIsEmpty(frame) || ((metal || isBackdrop(layer)) && CGRectContainsRect(bounds,extent))) return frame;
    CGRect pixels = CGRectIntegral(CGRectApplyAffineTransform(frame,CGAffineTransformMakeScale(scale,scale)));
    return CGRectApplyAffineTransform(pixels,CGAffineTransformMakeScale(1/scale,1/scale));
}

static BOOL filterEnabled(id filter) {
    return ![filter respondsToSelector:@selector(isEnabled)] || ((BOOL (*)(id, SEL))objc_msgSend)(filter, @selector(isEnabled));
}

static float filterFloat(id filter, NSString *key, float fallback) {
    id value = [filter valueForKey:key];
    return [value respondsToSelector:@selector(floatValue)] ? [value floatValue] : fallback;
}

// CAFilter parameter changes commit the filter object without necessarily
// calling -[CALayer _didCommitLayer:]. The local renderer has no render-server
// transaction consumer, so notify its owning layers after the original setter.
// Both ends are weak. A removed filter never keeps a layer alive or dirties it.
static NSMapTable *filterOwners;
static IMP originalFilterSetValue, originalFilterSetEnabled, originalFilterSetDefaults;
static void trackBackdropFilters(CALayer *layer) {
    if (!filterOwners) filterOwners = [NSMapTable weakToStrongObjectsMapTable];
    for (id filter in layer.filters) {
        NSHashTable *owners = [filterOwners objectForKey:filter];
        if (!owners) {
            owners = [NSHashTable weakObjectsHashTable];
            [filterOwners setObject:owners forKey:filter];
        }
        [owners addObject:layer];
    }
}
static void filterDidChange(id filter) {
    if (![NSThread isMainThread]) {
        dispatch_async(dispatch_get_main_queue(), ^{ filterDidChange(filter); });
        return;
    }
    for (CALayer *layer in [[filterOwners objectForKey:filter] allObjects]) {
        if ([layer.filters indexOfObjectIdenticalTo:filter] == NSNotFound) continue;
        for (CALayer *p=layer; p; p=p.superlayer) {
            if ([(id)p.delegate isKindOfClass:windowClass]) {
                dirty = overlayDirty = modelDirty = YES;
                if (useDamage) invalidateDamage();
                [changedLayers addObject:layer];
                break;
            }
        }
    }
}
static void filterSetValue(id self, SEL selector, id value, NSString *key) {
    ((void (*)(id,SEL,id,id))originalFilterSetValue)(self,selector,value,key);
    filterDidChange(self);
}
static void filterSetEnabled(id self, SEL selector, BOOL enabled) {
    ((void (*)(id,SEL,BOOL))originalFilterSetEnabled)(self,selector,enabled);
    filterDidChange(self);
}
static void filterSetDefaults(id self, SEL selector) {
    // 21D61 CAFilter::setDefaults directly clears AttrList and the render cache.
    // It bypasses setValue:forKey: and does not notify this local compositor.
    // Preserve its parameter reset and enabled state before invalidating owners.
    ((void (*)(id,SEL))originalFilterSetDefaults)(self,selector);
    filterDidChange(self);
}
static void observeFilterParameters(void) {
    Class cls = objc_lookUpClass("CAFilter");
    const SEL value = @selector(setValue:forKey:), enabled = @selector(setEnabled:);
    Method method = class_getInstanceMethod(cls,value);
    if (method) {
        originalFilterSetValue = method_getImplementation(method);
        // Add to CAFilter itself when inherited, leaving NSObject untouched.
        class_replaceMethod(cls,value,(IMP)filterSetValue,method_getTypeEncoding(method));
    }
    method = class_getInstanceMethod(cls,enabled);
    if (method) {
        originalFilterSetEnabled = method_getImplementation(method);
        class_replaceMethod(cls,enabled,(IMP)filterSetEnabled,method_getTypeEncoding(method));
    }
    const SEL defaults = NSSelectorFromString(@"setDefaults");
    method = class_getInstanceMethod(cls,defaults);
    if (method) {
        originalFilterSetDefaults = method_getImplementation(method);
        class_replaceMethod(cls,defaults,(IMP)filterSetDefaults,method_getTypeEncoding(method));
    }
}

// luminanceCurveMap: the four inputValues are the control values of a cubic
// Bezier over the luminance; 21D61 CA::OGL::curve_horner_coeffecients turns
// them into the Horner coefficients of the GLSL luminanceCurve, highest first.
// Without four values the curve is the identity.
static void luminanceCurve(id filter, float k[4]) {
    NSArray *values = [filter valueForKey:@"inputValues"];
    k[0] = 0; k[1] = 0; k[2] = 1; k[3] = 0;
    if (![values isKindOfClass:NSArray.class] || values.count < 4) return;
    float v[4];
    for (int i = 0; i < 4; ++i) v[i] = [values[i] floatValue];
    k[0] = 3*(v[1] - v[2]) + v[3] - v[0]; k[1] = 3*(v[0] - 2*v[1] + v[2]); k[2] = 3*(v[1] - v[0]); k[3] = v[0];
}

// The clips of a drawable that the GPU plane cannot apply as a rectangle:
// its own bounds and those of its ancestors, rounded by their corner radius
// (as renderOverlay clips them). White where the drawable shows.
static void eachDrawableClip(CAMetalLayer *layer, CALayer *root, void (^clip)(CGRect, CGFloat, CACornerMask, CGAffineTransform)) {
    for (CALayer *p = layer; p; p = p.superlayer) {
        if (p.masksToBounds)
            clip(p.bounds,fmin(p.cornerRadius,fmin(p.bounds.size.width,p.bounds.size.height)*0.5),p.maskedCorners,toRoot(p,root));
        if (p == root || [(id)p.delegate isKindOfClass:windowClass]) break;
    }
}
static NSArray *drawableCoverageKey(CAMetalLayer *layer, CALayer *root, CGRect frame, CGRect content, CGFloat scale) {
    NSMutableArray *key = [NSMutableArray arrayWithObjects:@(scale),numbers(frame.origin.x,frame.origin.y,frame.size.width,frame.size.height),
                           numbers(content.origin.x,content.origin.y,content.size.width,content.size.height),nil];
    eachDrawableClip(layer,root,^(CGRect bounds, CGFloat radius, CACornerMask mask, CGAffineTransform t) {
        [key addObject:@[[NSValue valueWithCGRect:bounds],@(radius),@(mask),[NSValue valueWithCGAffineTransform:t]]];
    });
    return key;
}
static void drawableCoverage(CAMetalLayer *layer, CALayer *root, CGRect frame, CGRect content, CGContextRef context) {
    const size_t pw = CGBitmapContextGetWidth(context), ph = CGBitmapContextGetHeight(context);
    CGContextSaveGState(context);
    CGContextTranslateCTM(context,0,ph); CGContextScaleCTM(context,pw/frame.size.width,-(CGFloat)ph/frame.size.height);
    CGContextTranslateCTM(context,-frame.origin.x,-frame.origin.y);
    eachDrawableClip(layer,root,^(CGRect bounds, CGFloat radius, CACornerMask mask, CGAffineTransform t) {
        CGPathRef path = cornerPath(bounds,radius,mask,&t);
        CGContextAddPath(context,path);
        CGContextClip(context);
        CGPathRelease(path);
    });
    CGContextSetGrayFillColor(context,1,1);
    CGContextFillRect(context,content);
    CGContextRestoreGState(context);
}

// Diagnostics (IPA_LAYER_TRACE): why a frame left the GPU planes, once per change.
static void planesDeclined(const char *why, CALayer *layer) {
    static int enabled = -1;
    if (enabled < 0) enabled = (int)ipa_bridge(13, 0, 0, 0);
    if (!enabled && !traceCommits) return;
    static NSString *last;
    NSString *now = [NSString stringWithFormat:@"%s %s%s%s", why, layer ? class_getName(layer.class) : "",
                     layer.delegate ? " / " : "", layer.delegate ? class_getName([(id)layer.delegate class]) : ""];
    if ([last isEqualToString:now]) return;
    last = now;
    fprintf(stderr, "[layers] planes declined: %s (CAContext.m:%d)\n", now.UTF8String, declinedLine);
}

// Only enabled diagnostics carry a nonzero ID. The host ring supplies time;
// the shim does no diagnostic clock reads, allocation, or per-plane logging.
typedef struct {
    uint64_t presentID;
    unsigned exitStage;
} PresentTraceScope;
static void presentTraceBegin(PresentTraceScope *scope, unsigned enterStage, unsigned exitStage) {
    if (!scope->presentID) return;
    scope->exitStage = exitStage;
    ipa_trace_present_stage(enterStage,scope->presentID,IPAPresentTraceInterrupted);
}
static void presentTraceEnd(PresentTraceScope *scope, unsigned outcome) {
    if (!scope->presentID || !scope->exitStage) return;
    const unsigned stage = scope->exitStage;
    scope->exitStage = 0;
    ipa_trace_present_stage(stage,scope->presentID,outcome);
}

// Opt-in commit diagnosis only. Count submitted bitmap bytes, not the
// number of layers in the tree. Never log bitmap contents or view text.
static void tracePlaneUploads(NSArray *items, const IPAFilteredOverlayLayer *planes) {
    if (!traceCommits || !commitFrame || commitFrame > 4096) return;
    uint64_t own = 0, image = 0, branch = 0, mask = 0;
    unsigned uploads = 0;
    static unsigned rows;
    for (NSUInteger i = 0; i < items.count; ++i) {
        const IPAMetalOverlayBitmap *b = &planes[i].plane.bitmap;
        if (!b->bytes) continue;
        ++uploads;
        const uint64_t bytes = (uint64_t)b->width*b->height*4;
        CALayer *item = items[i], *layer = sourceLayer(item);
        if (planes[i].backdrop) mask += bytes;
        else if (layer == item) branch += bytes;
        else if (layer.contents) image += bytes;
        else own += bytes;
        if (bytes >= 1024*1024 && rows < 512) {
            ++rows;
            fprintf(stderr,"[ca-raster] frame=%u slot=%lu own=%d contents=%d changed=%d clip=%d "
                           "w=%u h=%u layer=%s delegate=%s object=%s cgimage=%d\n",
                    commitFrame-1,(unsigned long)i,layer != item,layer.contents != nil,
                    (int)[changedLayers containsObject:layer],(int)layer.masksToBounds,b->width,b->height,
                    object_getClassName(layer),layer.delegate ? object_getClassName(layer.delegate) : "-",
                    layer.contents ? object_getClassName(layer.contents) : "-",
                    layer.contents && CFGetTypeID((__bridge CFTypeRef)layer.contents) == CGImageGetTypeID());
        }
    }
    fprintf(stderr,"[ca-upload] frame=%u planes=%lu uploads=%u own=%llu image=%llu branch=%llu mask=%llu\n",
            commitFrame-1,(unsigned long)items.count,uploads,own,image,branch,mask);
}

static BOOL presentOverlayPlanes(NSArray *roots, CALayer *root, uint64_t presentID) {
    PresentTraceScope trace = {presentID,0};
    presentTraceBegin(&trace,IPAPointerTracePlanePrepareEnter,IPAPointerTracePlanePrepareExit);
    @try {
    NSMutableArray *candidates = [NSMutableArray array];
    // roots includes the windows above the drawable, back to front. An
    // ordinary window is another plane over the already filtered result.
    // toRoot maps its own coordinate system into the drawable's window.
    for (CALayer *layer in roots) {
        if ([(id)layer.delegate isKindOfClass:windowClass] && !CATransform3DIsAffine(layer.transform)) {
            presentTraceEnd(&trace,IPAPresentTraceUnsupported); return NO;
        }
        declinedAt = nil;
        if (!appendOverlayPlanes(layer,root,candidates)) {
            planesDeclined("layer tree",declinedAt ?: layer);
            presentTraceEnd(&trace,IPAPresentTraceUnsupported); return NO;
        }
    }
    if (!candidates.count || candidates.count>128) {
        planesDeclined("plane count",nil);
        presentTraceEnd(&trace,IPAPresentTraceUnsupported); return NO;
    }
    const CGRect bounds = base.bounds;
    const CGFloat scale = base.screen.scale;
    const size_t w = llround(bounds.size.width*scale), h = llround(bounds.size.height*scale);
    if (!w || !h || w>16384 || h>16384) {
        presentTraceEnd(&trace,IPAPresentTraceInvalidDimensions); return NO;
    }
    CGRect frames[128];
    NSMutableArray *items = [NSMutableArray arrayWithCapacity:candidates.count];
    for (CALayer *layer in candidates) {
        CGRect frame = overlayPlaneFrame(layer,root,bounds,scale);
        if (CGRectIsEmpty(frame)) continue;
        frames[items.count] = frame;
        [items addObject:layer];
    }
    // Bitmap slots follow visible plane order. Removing or reinserting a
    // plane must invalidate the slots of the siblings that move with it.
    if (!items.count) {
        presentTraceEnd(&trace,IPAPresentTraceComplete);
        presentTraceBegin(&trace,IPAPointerTracePlanePublishEnter,IPAPointerTracePlanePublishExit);
        ipa_bridge(10,0,0,0);
        presentTraceEnd(&trace,IPAPresentTraceSubmitted);
        cachedPlaneItems = nil;
        cachedOverlayDrawable = nil;
        [changedLayers removeAllObjects];
        return YES;
    }
    const BOOL reset = !cachedPlaneItems || (modelDirty && !changedLayers.count) ||
                       !CGRectEqualToRect(cachedPlaneBounds,bounds) || cachedPlaneScale != scale;
    const BOOL rebuild = reset || ![cachedPlaneItems isEqualToArray:items];
    presentTraceEnd(&trace,IPAPresentTraceComplete);
    presentTraceBegin(&trace,IPAPointerTracePlaneBitmapEnter,IPAPointerTracePlaneBitmapExit);
    IPAFilteredOverlayLayer planes[128] = {};
    uint8_t kinds[128] = {};
    IPABackdropMatrixDescription matrixDescriptions[128] = {};
    // Validate the complete sequence before rasterizing or publishing any
    // plane. The software and GPU paths use the same parameter description.
    for (NSUInteger i=0; i<items.count; ++i) {
        CALayer *layer = items[i];
        if (!(isBackdrop(layer) && layer.filters.count)) continue;
        trackBackdropFilters(layer);
        const char *reason;
        const int result = ipa_describe_backdrop_matrix(layer.filters, &matrixDescriptions[i], &reason);
        if (result < 0) {
            planesDeclined(reason,layer);
            presentTraceEnd(&trace,IPAPresentTraceUnsupported);
            unsupported(reason);
            return NO;
        }
        planes[i].color_matrix_mode = result;
    }
    NSMutableArray *textures = [NSMutableArray array];
    rendering = YES;
    if (rebuild) for (CALayer *layer in planeBitmaps.keyEnumerator.allObjects)
        if ([items indexOfObjectIdenticalTo:layer] == NSNotFound) [planeBitmaps removeObjectForKey:layer];
    for (NSUInteger i=0; i<items.count; ++i) {
        CALayer *layer = items[i];
        const BOOL metal = isDrawableLayer(layer);
        const BOOL effect = isBackdrop(layer) && layer.filters.count;
        // A cached bitmap does not own its producer's queue. Rasterize just
        // the planes that drew slots again, including an empty queue that
        // can acquire its first image without a CALayer commit.
        IPAPlaneBitmap *prior = ipa_slots_count() ? [planeBitmaps objectForKey:layer] : nil;
        const BOOL dynamic = prior && prior->drawsSlot;
        // The host retains the prefix when resizing the overlay list
        // (bridge.cpp, IPAMetalFilteredOverlayLayers). Only the very same
        // layer in the same slot can omit a bitmap when its neighbours move.
        const BOOL sameLayer = !reset && i < cachedPlaneItems.count && cachedPlaneItems[i] == layer;
        kinds[i] = effect ? 1 : 0;
        const unsigned before = ipa_slots_draw_serial();
        CGRect frame = frames[i];
        [textures addObject:metal ? layer : NSNull.null];
        IPAMetalOverlayLayer *plane = &planes[i].plane;
        plane->x = (frame.origin.x-bounds.origin.x)/bounds.size.width;
        plane->y = (frame.origin.y-bounds.origin.y)/bounds.size.height;
        plane->width = frame.size.width/bounds.size.width;
        plane->height = frame.size.height/bounds.size.height;
        if (metal) {
            // The GPU samples only the shown part of the drawable.
            CGRect visible, crop; BOOL shaped;
            CGRect content;
            drawablePlacement((CAMetalLayer *)layer,root,&visible,&crop,&shaped,&content);
            if (!CGRectEqualToRect(frame,visible) && !CGRectIsEmpty(visible)) {
                crop.origin.x += (frame.origin.x-visible.origin.x)/visible.size.width*crop.size.width;
                crop.origin.y += (frame.origin.y-visible.origin.y)/visible.size.height*crop.size.height;
                crop.size.width *= frame.size.width/visible.size.width;
                crop.size.height *= frame.size.height/visible.size.height;
            }
            planes[i].crop[0] = crop.origin.x; planes[i].crop[1] = crop.origin.y;
            planes[i].crop[2] = crop.size.width; planes[i].crop[3] = crop.size.height;
            kinds[i] = shaped ? 2 : 3;
            if (!shaped) continue;
            // A rounded clip: the plane shows the drawable through a coverage
            // bitmap of the clips, at the window's scale.
            planes[i].backdrop = 2;
            const size_t cw = ceil(frame.size.width*scale), ch = ceil(frame.size.height*scale);
            NSArray *key = drawableCoverageKey((CAMetalLayer *)layer,root,frame,content,scale);
            IPAPlaneBitmap *kept = [planeBitmaps objectForKey:layer];
            CGContextRef context;
            if (!dynamic && kept && kept->context && [kept->key isEqual:key]) {
                if (sameLayer && cachedPlaneKinds[i] == kinds[i]) continue;
                context = kept->context;
            } else {
                if (!cw || !ch || !(context = planeContext(layer,cw,ch))) {
                    rendering = NO;
                    presentTraceEnd(&trace,!cw || !ch ? IPAPresentTraceInvalidDimensions : IPAPresentTraceAllocationFailed);
                    return NO;
                }
                drawableCoverage((CAMetalLayer *)layer,root,frame,content,context);
                ((IPAPlaneBitmap *)[planeBitmaps objectForKey:layer])->key = key;
                ((IPAPlaneBitmap *)[planeBitmaps objectForKey:layer])->drawsSlot = before != ipa_slots_draw_serial();
            }
            plane->bitmap = (IPAMetalOverlayBitmap){(uintptr_t)CGBitmapContextGetData(context),
                                                    (uint32_t)CGBitmapContextGetWidth(context),(uint32_t)CGBitmapContextGetHeight(context)};
            continue;
        }
        if (effect) {
            planes[i].backdrop = 1; planes[i].saturation = 1;
            planes[i].curve[2] = 1;
            if (planes[i].color_matrix_mode) {
                const IPABackdropMatrixDescription *matrix = &matrixDescriptions[i];
                memcpy(planes[i].color_matrix,matrix->rows,sizeof(matrix->rows));
                if (planes[i].color_matrix_mode == 2) memcpy(planes[i].curve,matrix->alpha,sizeof(matrix->alpha));
                planes[i].sigma_x = matrix->radius/bounds.size.width;
                planes[i].sigma_y = matrix->radius/bounds.size.height;
            } else {
            // The plane applies the curve before saturation and brightness,
            // which commute; a curve after either keeps the bitmap path.
            BOOL colored = NO;
            for (id filter in layer.filters) {
                if (!filterEnabled(filter)) continue;
                NSString *type = [filter valueForKey:@"type"];
                if ([type isEqual:@"gaussianBlur"]) {
                    CGFloat radius = [[filter valueForKey:@"inputRadius"] doubleValue];
                    planes[i].sigma_x = radius/bounds.size.width;
                    planes[i].sigma_y = radius/bounds.size.height;
                } else if ([type isEqual:@"colorSaturate"]) {
                    planes[i].saturation *= filterFloat(filter,@"inputAmount",1);
                    colored = YES;
                } else if ([type isEqual:@"colorBrightness"]) {
                    planes[i].brightness += filterFloat(filter,@"inputAmount",0);
                    colored = YES;
                } else if ([type isEqual:@"luminanceCurveMap"] && !colored && !planes[i].curve_amount) {
                    luminanceCurve(filter,planes[i].curve);
                    planes[i].curve_amount = filterFloat(filter,@"inputAmount",1);
                } else {
                    planesDeclined("backdrop filter",layer); rendering = NO;
                    presentTraceEnd(&trace,IPAPresentTraceUnsupported); return NO;
                }
            }
            }
        }
        size_t pw=llround(frame.size.width*scale), ph=llround(frame.size.height*scale);
        CGContextRef context = NULL;
        if (effect) {
            // The host composites UIKit above the scaled drawable. Keep
            // rounded edges at the same screen resolution as the text.
            const CGFloat coverageScale = scale;
            pw = ceil(frame.size.width*coverageScale); ph = ceil(frame.size.height*coverageScale);
            CGFloat uniform = -1;
            CGPathRef outline = NULL;
            NSArray *key = coverageKey(layer,root,frame,coverageScale,&uniform,&outline);
            IPAPlaneBitmap *kept = [planeBitmaps objectForKey:layer];
            if (!dynamic && key && kept && kept->context && [kept->key isEqual:key]) {
                if (outline) CGPathRelease(outline);
                if (sameLayer && cachedPlaneKinds[i] == kinds[i]) continue;
                context = kept->context;
                pw = CGBitmapContextGetWidth(context); ph = CGBitmapContextGetHeight(context);
            } else {
                if (uniform >= 0 && !outline) pw = ph = 1;
                if (!pw || !ph || !(context = planeContext(layer,pw,ph))) {
                    if (outline) CGPathRelease(outline);
                    rendering = NO;
                    presentTraceEnd(&trace,!pw || !ph ? IPAPresentTraceInvalidDimensions : IPAPresentTraceAllocationFailed);
                    return NO;
                }
                CGContextSaveGState(context);
                if (outline) {
                    const BOOL evenOdd = uniform < 0;
                    CGContextTranslateCTM(context,0,ph); CGContextScaleCTM(context,pw/frame.size.width,-(CGFloat)ph/frame.size.height);
                    CGContextTranslateCTM(context,-frame.origin.x,-frame.origin.y);
                    CGContextSetGrayFillColor(context,1,evenOdd ? -2-uniform : uniform);
                    CGContextAddPath(context,outline);
                    if (evenOdd) CGContextEOFillPath(context); else CGContextFillPath(context);
                    CGPathRelease(outline);
                } else if (uniform >= 0) {
                    CGContextSetGrayFillColor(context,1,uniform);
                    CGContextFillRect(context,CGRectMake(0,0,1,1));
                } else {
                    CGContextRef previous = bitmap; bitmap = context;
                    CGContextTranslateCTM(context,0,ph); CGContextScaleCTM(context,pw/frame.size.width,-(CGFloat)ph/frame.size.height);
                    CGContextTranslateCTM(context,-frame.origin.x,-frame.origin.y);
                    renderCoverage(layer,root,coverageScale,NULL);
                    bitmap = previous;
                }
                CGContextRestoreGState(context);
                ((IPAPlaneBitmap *)[planeBitmaps objectForKey:layer])->key = key;
                ((IPAPlaneBitmap *)[planeBitmaps objectForKey:layer])->drawsSlot = before != ipa_slots_draw_serial();
            }
        } else {
            const BOOL sameSlot = sameLayer && cachedPlaneKinds[i] == kinds[i];
            if (!rebuild && sameSlot && !dynamic && !needsRaster(layer)) continue;
            CALayer *source = sourceLayer(layer);
            const BOOL own = source != layer;
            const BOOL cacheable = !dynamic && !ipa_slots_count();
            NSArray *paint = cacheable && own ? ownPaintKey(source) : nil;
            NSData *placement = cacheable && (!own || paint) ? rasterPlacement(source,root,frame,scale) : nil;
            IPAPlaneBitmap *kept = placement ? [planeBitmaps objectForKey:layer] : nil;
            if (kept && kept->context && !kept->drawsSlot && !reset && changedLayers.count &&
                [cachedPlaneItems indexOfObjectIdenticalTo:layer] != NSNotFound &&
                [kept->placement isEqualToData:placement] &&
                (own ? [kept->key isEqual:paint] : !subtreeChanged(layer))) {
                if (!sameSlot) {
                    plane->bitmap = (IPAMetalOverlayBitmap){(uintptr_t)CGBitmapContextGetData(kept->context),
                                                            (uint32_t)pw,(uint32_t)ph};
                }
                continue;
            }
            if (!pw || !ph || !(context = planeContext(layer,pw,ph))) {
                rendering = NO;
                presentTraceEnd(&trace,!pw || !ph ? IPAPresentTraceInvalidDimensions : IPAPresentTraceAllocationFailed);
                return NO;
            }
            CGContextSaveGState(context);
            CGContextRef previous = bitmap; bitmap = context;
            CGContextTranslateCTM(context,0,ph); CGContextScaleCTM(context,scale,-scale);
            CGContextTranslateCTM(context,-frame.origin.x,-frame.origin.y);
            Bands bands __attribute__((cleanup(cancelBands))) = {0};
            beginBands(&bands);
            renderOverlay(layer,root);
            endBands(&bands);
            IPAPlaneBitmap *drawn = [planeBitmaps objectForKey:layer];
            drawn->drawsSlot = before != ipa_slots_draw_serial();
            drawn->placement = placement;
            drawn->key = paint;
            bitmap = previous;
            CGContextRestoreGState(context);
        }
        plane->bitmap = (IPAMetalOverlayBitmap){(uintptr_t)CGBitmapContextGetData(context),(uint32_t)pw,(uint32_t)ph};
    }
    presentTraceEnd(&trace,IPAPresentTraceComplete);
    presentTraceBegin(&trace,IPAPointerTracePlanePublishEnter,IPAPointerTracePlanePublishExit);
    if (traceCommits) tracePlaneUploads(items,planes);
    const BOOL success = ipa_present_overlay_layers(textures,planes);
    presentTraceEnd(&trace,success ? IPAPresentTraceAccepted : IPAPresentTraceDeclined);
    if (!success) planesDeclined("drawable texture",nil);
    if (success) {
        memcpy(cachedPlaneKinds,kinds,items.count);
        cachedPlaneItems = [items copy]; cachedPlaneBounds = bounds; cachedPlaneScale = scale;
        modelDirty = NO; cachedOverlayDrawable = nil; [changedLayers removeAllObjects];
    }
    rendering = NO;
    return success;
    } @finally {
        presentTraceEnd(&trace,IPAPresentTraceInterrupted);
    }
}

// Software windows. renderInContext leaves a CABackdropLayer to the render
// server and draws nothing for it; the render server filters the picture
// already composited below it. Such a tree is drawn in painter order, split
// at each backdrop as for overlay planes, and each backdrop filters the pixels
// already in the bitmap. The filters follow the 21D61 QuartzCore render server:
// luminanceCurveMap is its GLSL luminanceCurve with the four inputValues as a
// cubic Bezier (CA::OGL::curve_horner_coeffecients), colorSaturate a Rec. 709
// saturation matrix (the 0.2126/0.7152/0.0722 constants of QuartzCore),
// colorBrightness a bias, gaussianBlur's inputRadius the standard deviation
// (as for overlay planes) with inputNormalizeEdges.
typedef struct { float r, g, b, a; } IPAPixel;

// Rows that do not depend on each other, in several threads when there is
// enough work. `work` is the number of pixel steps of all rows together.
static void eachRow(size_t rows, size_t work, void (^body)(size_t first, size_t end)) {
    const size_t parts = MIN(MIN((size_t)12,work/16384+1),rows);
    if (parts < 2) { if (rows) body(0,rows); return; }
    dispatch_apply(parts,dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE,0),^(size_t i) {
        body(rows*i/parts,rows*(i+1)/parts);
    });
}

static BOOL softwareBackdrop(CALayer *effect) {
    trackBackdropFilters(effect);
    IPABackdropMatrixDescription matrix;
    const char *reason;
    const int result = ipa_describe_backdrop_matrix(effect.filters, &matrix, &reason);
    if (result < 0) { unsupported(reason); return NO; }
    if (result) return YES;
    static NSSet *known;
    if (!known) known = [NSSet setWithObjects:@"gaussianBlur", @"colorSaturate", @"colorBrightness", @"luminanceCurveMap", nil];
    for (id filter in effect.filters) if (filterEnabled(filter) && ![known containsObject:[filter valueForKey:@"type"]]) return NO;
    return YES;
}

static void colorFilter(id filter, IPAPixel *pixels, size_t count) {
    NSString *type = [filter valueForKey:@"type"];
    if ([type isEqual:@"colorSaturate"]) {
        const float s = filterFloat(filter, @"inputAmount", 1), w[3] = {0.2126f, 0.7152f, 0.0722f};
        for (size_t i = 0; i < count; ++i) {
            IPAPixel p = pixels[i];
            const float y = w[0]*p.r + w[1]*p.g + w[2]*p.b;
            pixels[i].r = y + (p.r - y)*s; pixels[i].g = y + (p.g - y)*s; pixels[i].b = y + (p.b - y)*s;
        }
    } else if ([type isEqual:@"colorBrightness"]) {
        const float b = filterFloat(filter, @"inputAmount", 0);
        for (size_t i = 0; i < count; ++i) { pixels[i].r += b*pixels[i].a; pixels[i].g += b*pixels[i].a; pixels[i].b += b*pixels[i].a; }
    } else if ([type isEqual:@"luminanceCurveMap"]) {
        float k[4];
        luminanceCurve(filter, k);
        const float pa = k[0], pb = k[1], pc = k[2], pd = k[3];
        const float amount = filterFloat(filter, @"inputAmount", 1);
        for (size_t i = 0; i < count; ++i) {
            IPAPixel p = pixels[i];
            float x = 0.2125f*p.r + 0.7154f*p.g + 0.0721f*p.b;
            x = fminf(fmaxf(((pa*x + pb)*x + pc)*x + pd, 0), 1);
            pixels[i].r = p.r + (x - p.r)*amount; pixels[i].g = p.g + (x - p.g)*amount; pixels[i].b = p.b + (x - p.b)*amount;
        }
    }
}

static void blurPass(const IPAPixel *in, IPAPixel *out, size_t n, size_t lines, size_t step, size_t stride,
                     const float *kernel, int radius, BOOL normalize) {
    float full = 0;
    for (int k = -radius; k <= radius; ++k) full += kernel[k + radius];
    eachRow(lines, n*lines*(size_t)(2*radius + 1), ^(size_t first, size_t end) {
    for (size_t line = first; line < end; ++line) {
        const IPAPixel *src = in + line*stride;
        IPAPixel *dst = out + line*stride;
        for (size_t i = 0; i < n; ++i) {
            float r = 0, g = 0, b = 0, a = 0, sum = 0;
            for (int k = -radius; k <= radius; ++k) {
                const long j = (long)i + k;
                if (j < 0 || j >= (long)n) continue;
                const float w = kernel[k + radius];
                const IPAPixel p = src[j*step];
                r += w*p.r; g += w*p.g; b += w*p.b; a += w*p.a; sum += w;
            }
            const float d = normalize ? sum : full;
            dst[i*step] = (IPAPixel){r/d, g/d, b/d, a/d};
        }
    }
    });
}

static void applyBackdrop(CALayer *effect, CALayer *root, CGRect bounds, CGFloat scale) {
    // With no active filters the backdrop is the existing destination itself.
    // Drawing another source-over copy changes translucent alpha (128 -> 192).
    // Match the GPU no-effect path and leave all destination channels untouched.
    BOOL hasEnabledFilter = NO;
    for (id filter in effect.filters) if (filterEnabled(filter)) { hasEnabledFilter = YES; break; }
    if (!hasEnabledFilter) return;
    IPABackdropMatrixDescription matrix;
    const char *reason;
    const int matrixMode = ipa_describe_backdrop_matrix(effect.filters, &matrix, &reason);
    if (matrixMode < 0) { unsupported(reason); return; }
    const CGAffineTransform t = toRoot(effect, root);
    if (fabs(t.b) > 1e-6 || fabs(t.c) > 1e-6) return;
    const size_t w = CGBitmapContextGetWidth(bitmap), h = CGBitmapContextGetHeight(bitmap), row = CGBitmapContextGetBytesPerRow(bitmap);
    uint8_t *data = CGBitmapContextGetData(bitmap);
    const CGRect frame = CGRectIntersection(CGRectApplyAffineTransform(effect.bounds, t), bounds);
    if (CGRectIsEmpty(frame) || !data) return;
    float sigma = 0;
    BOOL normalize = NO;
    NSUInteger blurIndex = NSNotFound, index = 0;
    for (id filter in effect.filters) {
        if (filterEnabled(filter) && [[filter valueForKey:@"type"] isEqual:@"gaussianBlur"] && blurIndex == NSNotFound) {
            sigma = fmaxf(filterFloat(filter, @"inputRadius", 0), 0);
            normalize = [[filter valueForKey:@"inputNormalizeEdges"] boolValue];
            blurIndex = index;
        }
        ++index;
    }
    // Pixels of the bitmap: (point - bounds.origin) * scale, row 0 at the top.
    const CGFloat reach = 3*sigma;
    const CGRect source = CGRectIntersection(CGRectInset(frame, -reach, -reach), bounds);
    const long sx0 = MAX(0, (long)floor((CGRectGetMinX(source) - bounds.origin.x)*scale));
    const long sy0 = MAX(0, (long)floor((CGRectGetMinY(source) - bounds.origin.y)*scale));
    const long sx1 = MIN((long)w, (long)ceil((CGRectGetMaxX(source) - bounds.origin.x)*scale));
    const long sy1 = MIN((long)h, (long)ceil((CGRectGetMaxY(source) - bounds.origin.y)*scale));
    const long dx0 = MAX(0, (long)floor((CGRectGetMinX(frame) - bounds.origin.x)*scale));
    const long dy0 = MAX(0, (long)floor((CGRectGetMinY(frame) - bounds.origin.y)*scale));
    const long dx1 = MIN((long)w, (long)ceil((CGRectGetMaxX(frame) - bounds.origin.x)*scale));
    const long dy1 = MIN((long)h, (long)ceil((CGRectGetMaxY(frame) - bounds.origin.y)*scale));
    if (sx1 <= sx0 || sy1 <= sy0 || dx1 <= dx0 || dy1 <= dy0) return;
    // A wide blur is computed at a lower resolution, like the render server's
    // downsampled backdrop: about two pixels of standard deviation remain.
    const long f = MAX(1L, (long)floor(sigma*scale/2));
    const size_t bw = (size_t)((sx1 - sx0 + f - 1)/f), bh = (size_t)((sy1 - sy0 + f - 1)/f);
    CFTimeInterval phase = softwareStart();
    IPAPixel *pixels = calloc(bw*bh, sizeof(IPAPixel)), *scratch = calloc(bw*bh, sizeof(IPAPixel));
    if (!pixels || !scratch) {
        free(pixels); free(scratch);
        if (matrixMode) unsupported("CABackdropLayer colorMatrix pixel allocation");
        return;
    }
    eachRow(bh, (size_t)((sx1 - sx0)*(sy1 - sy0)), ^(size_t first, size_t end) {
    for (size_t y = first; y < end; ++y)
        for (size_t x = 0; x < bw; ++x) {
            float r = 0, g = 0, b = 0, a = 0; int n = 0;
            for (long yy = sy0 + (long)y*f; yy < MIN(sy1, sy0 + (long)(y + 1)*f); ++yy)
                for (long xx = sx0 + (long)x*f; xx < MIN(sx1, sx0 + (long)(x + 1)*f); ++xx) {
                    const uint8_t *p = data + yy*row + xx*4;
                    r += p[0]; g += p[1]; b += p[2]; a += p[3]; ++n;
                }
            const float k = n ? 1.f/(255.f*n) : 0;
            pixels[y*bw + x] = (IPAPixel){r*k, g*k, b*k, a*k};
        }
    });
    softwareMark(&phase,&softwareTime.down);
    index = 0;
    for (id filter in effect.filters) {
        // The matrix includes the saturation before it.
        if (!filterEnabled(filter) || (matrixMode && [[filter valueForKey:@"type"] isEqual:@"colorSaturate"])) { ++index; continue; }
        if (index == blurIndex) {
            const float s = (float)(sigma*scale/f);
            const int radius = (int)ceilf(3*s);
            if (radius > 0) {
                float *kernel = malloc(sizeof(float)*(2*radius + 1));
                if (!kernel) {
                    free(pixels); free(scratch);
                    unsupported("CABackdropLayer Gaussian kernel allocation");
                    return;
                }
                for (int k = -radius; k <= radius; ++k) kernel[k + radius] = expf(-(float)(k*k)/(2*s*s));
                blurPass(pixels, scratch, bw, bh, 1, bw, kernel, radius, normalize);
                blurPass(scratch, pixels, bh, bw, bw, 1, kernel, radius, normalize);
                free(kernel);
            }
        } else if (matrixMode && [[filter valueForKey:@"type"] isEqual:@"colorMatrix"]) {
            for (size_t i=0; i<bw*bh; ++i) {
                const IPAPixel p = pixels[i];
                const float *m = matrix.rows;
                // Shader 20 divides by alpha, 0.005 at least, and multiplies by the new alpha.
                const float alpha = matrixMode == 2 ? matrix.alpha[0]*p.a + matrix.alpha[1] : p.a;
                const float k = matrixMode == 2 ? alpha/fmaxf(p.a,0.005f) : 1, bias = matrixMode == 2 ? alpha : p.a;
                pixels[i].r = (m[0]*p.r + m[1]*p.g + m[2]*p.b)*k + m[3]*bias;
                pixels[i].g = (m[4]*p.r + m[5]*p.g + m[6]*p.b)*k + m[7]*bias;
                pixels[i].b = (m[8]*p.r + m[9]*p.g + m[10]*p.b)*k + m[11]*bias;
                pixels[i].a = alpha;
            }
        } else colorFilter(filter, pixels, bw*bh);
        ++index;
    }
    // The coverage of the backdrop: its shape, opacity and the masks and
    // clips of its ancestors, drawn as for an overlay plane.
    softwareMark(&phase,&softwareTime.kernel);
    const size_t cw = (size_t)(dx1 - dx0), ch = (size_t)(dy1 - dy0);
    CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
    CGContextRef coverage = CGBitmapContextCreate(NULL, cw, ch, 8, cw*4, space, kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGColorSpaceRelease(space);
    if (coverage) {
        CGContextTranslateCTM(coverage, 0, ch);
        CGContextScaleCTM(coverage, scale, -scale);
        CGContextTranslateCTM(coverage, -(bounds.origin.x + dx0/scale), -(bounds.origin.y + dy0/scale));
        CGContextRef previous = bitmap; bitmap = coverage;
        renderCoverage(effect, root, scale, NULL);
        bitmap = previous;
        const uint8_t *mask = CGBitmapContextGetData(coverage);
        const size_t maskRow = CGBitmapContextGetBytesPerRow(coverage);
        softwareMark(&phase,&softwareTime.mask);
        eachRow(ch, cw*ch*4, ^(size_t first, size_t end) {
        for (long y = dy0 + (long)first; y < dy0 + (long)end; ++y)
            for (long x = dx0; x < dx1; ++x) {
                const float c = mask[(y - dy0)*maskRow + (x - dx0)*4 + 3]/255.f;
                if (c <= 0) continue;
                float fx = (float)((x + 0.5 - sx0)/f - 0.5), fy = (float)((y + 0.5 - sy0)/f - 0.5);
                fx = fminf(fmaxf(fx, 0), bw - 1); fy = fminf(fmaxf(fy, 0), bh - 1);
                const size_t x0 = (size_t)fx, y0 = (size_t)fy, x1 = MIN(x0 + 1, bw - 1), y1 = MIN(y0 + 1, bh - 1);
                const float ax = fx - x0, ay = fy - y0;
                const IPAPixel p00 = pixels[y0*bw + x0], p10 = pixels[y0*bw + x1], p01 = pixels[y1*bw + x0], p11 = pixels[y1*bw + x1];
                if (matrixMode) {
                    // Replacement coverage, including alpha. Preserve the
                    // unbounded filtered value until the final UNORM write.
                    // Source-over here would count the background twice.
                    const float *q00 = (const float *)&p00, *q10 = (const float *)&p10;
                    const float *q01 = (const float *)&p01, *q11 = (const float *)&p11;
                    uint8_t *d = data + y*row + x*4;
                    for (unsigned channel=0; channel<4; ++channel) {
                        const float filtered = (q00[channel]*(1-ax)+q10[channel]*ax)*(1-ay) +
                                               (q01[channel]*(1-ax)+q11[channel]*ax)*ay;
                        const float original = d[channel]/255.f;
                        const float value = original+c*(filtered-original);
                        d[channel] = (uint8_t)lrintf(fminf(fmaxf(value,0),1)*255);
                    }
                    continue;
                }
                #define IPA_LERP(field) (((p00.field*(1-ax) + p10.field*ax)*(1-ay) + (p01.field*(1-ax) + p11.field*ax)*ay)*c)
                const float a = fminf(fmaxf(IPA_LERP(a), 0), 1);
                const float s[3] = {IPA_LERP(r), IPA_LERP(g), IPA_LERP(b)};
                #undef IPA_LERP
                uint8_t *d = data + y*row + x*4;
                const float da = d[3]/255.f*(1 - a) + a;
                for (int i = 0; i < 3; ++i) {
                    const float v = d[i]/255.f*(1 - a) + fminf(fmaxf(s[i], 0), a);
                    d[i] = (uint8_t)lrintf(fminf(v, da)*255);
                }
                d[3] = (uint8_t)lrintf(da*255);
            }
        });
        softwareMark(&phase,&softwareTime.blend);
        CGContextRelease(coverage);
    } else if (matrixMode) unsupported("CABackdropLayer colorMatrix coverage allocation");
    free(pixels); free(scratch);
}

// Ancestors that renderOverlay reproduces: no mask, opacity or perspective
// shared with the layers that are drawn apart from the split.
static BOOL plainOverlayAncestors(CALayer *layer, CALayer *root) {
    if (!CATransform3DIsAffine(layer.transform)) return NO;
    for (CALayer *p = layer.superlayer; p; p = p.superlayer) {
        if (!CATransform3DIsAffine(p.transform) || !CATransform3DIsAffine(p.sublayerTransform) || p.mask || p.opacity < 1) return NO;
        if (p == root || [(id)p.delegate isKindOfClass:windowClass]) break;
    }
    return YES;
}

// A local change cannot influence a remote filter unless the destination
// or its expanded source intersects the damage. Match applyBackdrop's 3 sigma
// sampling and leave a margin for outward rounding in device coordinates.
static BOOL distantBackdrops(CALayer *layer, CALayer *root, CGRect rect) {
    if (layer.hidden || layer.opacity <= 0) return YES;
    if (isBackdrop(layer) && layer.filters.count) {
        const CGAffineTransform t = toRoot(layer,root);
        if (t.b || t.c || !isfinite(t.a) || !isfinite(t.d) || !isfinite(t.tx) || !isfinite(t.ty)) return NO;
        CGFloat reach = 2;
        for (id filter in layer.filters)
            if (filterEnabled(filter) && [[filter valueForKey:@"type"] isEqual:@"gaussianBlur"]) {
                const CGFloat sigma = filterFloat(filter,@"inputRadius",0);
                if (!isfinite(sigma)) return NO;
                reach += 3*fabs(sigma);
            }
        const CGRect source = CGRectInset(CGRectApplyAffineTransform(layer.bounds,t),-reach,-reach);
        if (CGRectIntersectsRect(source,rect)) return NO;
    }
    for (CALayer *child in layer.sublayers) if (!distantBackdrops(child,root,rect)) return NO;
    return YES;
}

// Use only a plain masksToBounds layer enclosing every change. Require a
// matching clip in the preceding completed software frame. This also covers
// a scroll changing bounds.origin while keeping the visible aperture fixed.
static CGRect softwareDamage(CALayer *root, CGRect bounds, CGFloat scale) {
    CALayer *previous = damageClip;
    damageClip = nil;
    if (damageInvalid || !damageLayers.count || scale < 1 || !g_copy_render_layer) return CGRectNull;
    CALayer *candidate = damageLayers.anyObject;
    for (; candidate && candidate != root; candidate=candidate.superlayer) {
        if (object_getClass(candidate)!=CALayer.class || !candidate.masksToBounds) continue;
        BOOL common = YES;
        for (CALayer *item in damageLayers) {
            CALayer *p = item;
            while (p && p!=candidate) p=p.superlayer;
            if (!p) { common = NO; break; }
        }
        if (common) break;
    }
    if (!candidate || candidate==root || candidate.hidden || candidate.opacity<=0 ||
        candidate.borderWidth || hasBackdrop(candidate)) return CGRectNull;
    for (CALayer *p=candidate;;p=p.superlayer) {
        if (!p || p.mask || p.shadowOpacity || p.filters.count || p.backgroundFilters.count ||
            p.compositingFilter || p.shouldRasterize || p.geometryFlipped || p.animationKeys.count ||
            !CATransform3DIsIdentity(p.transform) || !CATransform3DIsIdentity(p.sublayerTransform))
            return CGRectNull;
        if (p==root) break;
    }
    CGRect rect = [candidate convertRect:candidate.bounds toLayer:root];
    if (CGRectIsEmpty(rect) || !isfinite(rect.origin.x) || !isfinite(rect.origin.y) ||
        !isfinite(rect.size.width) || !isfinite(rect.size.height)) return CGRectNull;
    rect = CGRectIntersection(CGRectInset(rect,-2,-2),bounds);
    if (CGRectIsEmpty(rect) || rect.size.width*rect.size.height > bounds.size.width*bounds.size.height*0.25)
        return CGRectNull;
    const BOOL matched = previous==candidate && root==damageRoot && scale==damageScale &&
        CGRectEqualToRect(bounds,damageBounds) && CGRectEqualToRect(rect,damageRect);
    damageRoot=root; damageScale=scale; damageBounds=bounds; damageRect=rect; damageClip=candidate;
    if (!matched || !distantBackdrops(root,root,rect)) return CGRectNull;
    return CGRectIntegral(CGRectMake((rect.origin.x-bounds.origin.x)*scale,
                                     (bounds.origin.y+bounds.size.height-CGRectGetMaxY(rect))*scale,
                                     rect.size.width*scale,rect.size.height*scale));
}

// NO when the tree has no backdrop that this path draws; it then keeps
// renderInContext.
static BOOL renderWithBackdrops(CALayer *layer, CALayer *root, CGRect bounds, CGFloat scale, BOOL partial, Bands *bands) {
    if (!hasBackdrop(layer)) return NO;
    NSMutableArray<CALayer *> *items = [NSMutableArray array];
    if (!appendOverlayPlanes(layer, root, items)) return NO;
    BOOL any = NO;
    for (CALayer *item in items) {
        if (isBackdrop(item) && item.filters.count) {
            if (!softwareBackdrop(item)) return NO;
            any = YES;
        }
        if (!plainOverlayAncestors(item, root)) return NO;
    }
    if (!any) return NO;
    for (NSUInteger i = 0; i < items.count; ++i) {
        CALayer *item = items[i];
        CFTimeInterval start = softwareStart();
        if (!(isBackdrop(item) && item.filters.count)) {
            renderOverlay(item, root);
            if (start) ++softwareTime.pieces;
            const CFTimeInterval before = softwareTime.overlay;
            softwareMark(&start,&softwareTime.overlay);
            if (start && i < 24) {
                CALayer *source = sourceLayer(item);
                unsigned inside = 0, above = 0;
                for (CALayer *change in softwareChanges) {
                    for (CALayer *p=change; p; p=p.superlayer) if (p==source) { ++inside; break; }
                    for (CALayer *p=source.superlayer; p; p=p.superlayer) if (p==change) { ++above; break; }
                }
                const CGRect rect = [source convertRect:source.bounds toLayer:root];
                fprintf(stderr,"[ca-piece] frame=%u slot=%u us=%.0f own=%d inside=%u above=%u self=%d children=%u "
                               "clip=%d rect=%.1f,%.1f,%.1f,%.1f\n",
                        commitFrame-1,(unsigned)i,(softwareTime.overlay-before)*1e6,item!=source,inside,above,
                        [softwareChanges containsObject:source],(unsigned)source.sublayers.count,source.masksToBounds,
                        rect.origin.x,rect.origin.y,rect.size.width,rect.size.height);
            }
            continue;
        }
        // This operation writes pixels directly outside CGContext's clip.
        // A partial pass has already excluded its whole sampling footprint.
        if (!partial) {
            const BOOL recording = bands->target != NULL;
            endBands(bands); // it reads and writes the pixels drawn so far
            applyBackdrop(item, root, bounds, scale);
            if (recording) beginBands(bands);
        }
        if (start) ++softwareTime.effects;
        softwareMark(&start,&softwareTime.filter);
        // The next item, when it encloses the backdrop, draws its sublayers.
        BOOL enclosed = NO;
        if (i + 1 < items.count) for (CALayer *p = item.superlayer; p && !enclosed; p = p.superlayer) enclosed = p == items[i + 1];
        if (!enclosed && item.sublayers.count) renderOverlay(item, root);
    }
    return YES;
}

// While slots that other processes fill are on the screen, a timer at the
// display's rate shows their new images, as the render server does when an
// image queue's next image is due.
static CFRunLoopTimerRef slotTimer;
static BOOL slotTickLate;
// A layer getter or a transaction callback can run a nested main loop.
// From settle through handoff, updates hold raw SlotView pointers. Neither
// retire them in another scan nor advance their images under that scan.
static BOOL preparingWindows;
static void finishPreparing(BOOL *flag) { preparingWindows = NO; }
static void slotTick(CFRunLoopTimerRef timer, void *info) {
    if (rendering || preparingWindows) return;
    BOOL scope __attribute__((cleanup(finishPreparing))) = preparingWindows = YES;
    (void)scope;
    // The thread of the windows may be reading the image that this gives back to its producer.
    BOOL taken;
    const BOOL sampling = ipa_windows_sampling();
    slotTickLate = !sampling && !ipa_windows_settle(&taken);
    if (slotTickLate) return;
    if (!sampling && taken) dirty = YES;
    if (!ipa_slots_tick(sampling)) return;
    dirty = overlayDirty = modelDirty = YES;
}
static void slotsFrameDone(void) {
    ipa_slots_end_frame();
    if (ipa_slots_count() && !slotTimer) {
        slotTimer = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent() + 1.0 / 60, 1.0 / 60, 0, 0, slotTick, NULL);
        CFRunLoopAddTimer(CFRunLoopGetMain(), slotTimer, kCFRunLoopCommonModes);
    } else if (!ipa_slots_count() && slotTimer) {
        CFRunLoopTimerInvalidate(slotTimer);
        CFRelease(slotTimer);
        slotTimer = NULL;
    }
}

// The windows' animations (WindowRenderer.m): the render server draws while
// they run, without commits from the App. Here the App's main thread draws:
// animations alone get the display's rate, and at most half of the thread.
static CFRunLoopTimerRef animationTimer;
static CFTimeInterval composedInterval; // the display's interval; 0 outside the GPU path
static _Atomic CFTimeInterval composedAt; // the last frame's start
static double composedRefresh; // the refresh that the last frame belongs to
static CFTimeInterval composedStep; // the main display link step included in that picture
static void animationTick(CFRunLoopTimerRef timer, void *info) { dirty = YES; }
// `cost`: what the main thread took for the picture that was drawn at `drawn`.
static void drawAgainAfter(CFTimeInterval next, CFTimeInterval drawn, NSInteger rate, CFTimeInterval cost) {
    const CFAbsoluteTime never = CFAbsoluteTimeGetCurrent() + 1e9;
    if (!isfinite(next)) {
        if (animationTimer) CFRunLoopTimerSetNextFireDate(animationTimer,never);
        return;
    }
    if (!animationTimer) {
        animationTimer = CFRunLoopTimerCreate(NULL,never,1e9,0,0,animationTick,NULL);
        CFRunLoopAddTimer(CFRunLoopGetMain(),animationTimer,kCFRunLoopCommonModes);
    }
    const CFTimeInterval interval = 1.0/(rate > 0 ? rate : 60);
    // The renderer samples after the tree is built, possibly a refresh
    // after 'drawn'. Keep the phase for imminent updates instead of
    // accumulating that delay and the latency of each timer wake.
    const CFTimeInterval lead = ipa_animation_lookahead(interval);
    if (lead && next <= drawn + interval + lead)
        next = MAX((floor(drawn/interval)+1)*interval,drawn + 2*cost);
    else next = MAX(next,drawn + MAX(interval,2*cost));
    CFRunLoopTimerSetNextFireDate(animationTimer,CFAbsoluteTimeGetCurrent() + MAX(0,next-CACurrentMediaTime()));
}
static void drawAgainAt(CFTimeInterval next, CFTimeInterval drawn, NSInteger rate) {
    drawAgainAfter(next,drawn,rate,CACurrentMediaTime() - drawn);
}
// QuartzCore's GPU renderer draws the windows (WindowRenderer.m);
// IPA_GPU_WINDOWS=0 compares with the bitmap path.
static int gpuWindows = -1;
static NSInteger composedRate;
static void windowsNotDrawn(CFTimeInterval start) { // the bitmap path draws this window state and the later ones
    fprintf(stderr,"[gpu-windows] no renderer or drawable, windows are drawn as bitmaps\n");
    gpuWindows = 0;
    overlayDirty = modelDirty = YES;
    dirty = YES;
    drawAgainAt(0,start,0);
}
// The thread of WindowRenderer.m has drawn a picture, or could not: when the windows' animations need the next one.
void ipa_windows_drawn(BOOL drawn, CFTimeInterval next, CFTimeInterval start, CFTimeInterval cost) {
    if (!drawn) { if (gpuWindows) windowsNotDrawn(start); }
    else if (composedInterval) drawAgainAfter(next,start,composedRate,cost);
}
// What the main thread left for after a picture; present() follows at the end of this pass of its run loop.
void ipa_windows_ready(void) { if (slotTickLate) slotTick(NULL,NULL); }
void ipa_windows_retry(void) { dirty = YES; }

// One picture for each refresh of the display, as the render server makes them:
// a commit and a drawable of the same step, or a second commit, join the next
// one. Refreshes are counted in Mach time, as the display links do it. While a
// link steps on the main thread its step makes the picture. A new picture of a
// video, which may be due a moment earlier, waits for it: it would take the
// place of the step, and a list would be drawn at every other position.
// A picture shows two refreshes after the one that it belongs to, as on a
// device: the App has the first and backboardd the second. Drawing it here and
// handing it to the host takes much less than a refresh at 60 Hz, so a step
// that ends a little after its refresh is still in time for its place. To
// leave it to the next step, which follows at once, would show neither the
// late picture nor anything else for that refresh.
static double refreshOfPicture(CFTimeInterval now) {
    const double refresh = floor(now/composedInterval), step = round(ipa_main_step()/composedInterval);
    const CFTimeInterval spare = composedInterval - .0055; // of the second refresh, after the drawing
    return step < refresh && step >= refresh - 4 && composedRefresh < refresh - 1 && now - refresh*composedInterval < spare ? refresh - 1 : refresh;
}
static BOOL waitsForDisplay(void) {
    if (!composedInterval || ipa_frame_duration(1) < 1) return NO;
    composedRefresh = MAX(composedRefresh,round(ipa_windows_extra()/composedInterval)-2);
    const CFTimeInterval now = CACurrentMediaTime();
    const double refresh = floor(now/composedInterval), composed = composedRefresh;
    if (refreshOfPicture(now) < refresh) return NO;
    const double step = round(ipa_main_step()/composedInterval);
    const BOOL stepping = step >= refresh - 2;
    double next;
    if (refresh <= composed) next = composed + (stepping ? 1.5 : 1);
    // Wait for a step only if the last picture already included this one.
    // A late callback can finish in the first half of every refresh and
    // start its catch-up before the half-refresh timer gets a turn.
    else if (!stepping || step >= refresh || ipa_main_step() > composedStep ||
             now >= (refresh + .5)*composedInterval) return NO;
    else next = refresh + .5;
    const CFAbsoluteTime at = CFAbsoluteTimeGetCurrent() + next*composedInterval - now;
    if (!animationTimer) drawAgainAt(0,now,0);
    if (CFRunLoopTimerGetNextFireDate(animationTimer) > at) CFRunLoopTimerSetNextFireDate(animationTimer,at);
    return YES;
}

// The image queues in the composed windows. A producer on the main thread is
// seen at the end of its run loop pass; a timer looks for the other ones.
static NSArray *composedQueues;
static CFRunLoopTimerRef queueTimer;
static void queueTick(CFRunLoopTimerRef timer, void *info) {}
// While the main thread composes nothing, the images that newer ones replaced are given back at the display's rate
// (ipa_image_queue_skip): it may itself wait for one of them.
static os_unfair_lock glLock = OS_UNFAIR_LOCK_INIT;
static GLQueues glShown;
static IMP glLayerDealloc;
// The layer's native window goes with it: not while its callback runs.
static void deallocGLLayer(__unsafe_unretained id layer, SEL selector) {
    os_unfair_lock_lock(&glLock);
    for (unsigned i = 0; i < glShown.count; ++i)
        if (glShown.items[i].layer == (__bridge const void *)layer) glShown.items[i] = (GLQueue){NULL,nil};
    os_unfair_lock_unlock(&glLock);
    ((void (*)(__unsafe_unretained id,SEL))glLayerDealloc)(layer,selector);
}
static void skipImages(NSInteger rate) {
    static dispatch_source_t timer;
    GLQueues before;
    os_unfair_lock_lock(&glLock);
    before = glShown;
    glShown = glFound;
    os_unfair_lock_unlock(&glLock);
    if (!before.count == !glFound.count) return;
    if (!glFound.count) { dispatch_suspend(timer); return; }
    const CFTimeInterval interval = 1.0/(rate > 0 ? rate : 60);
    if (!timer) {
        glLayerDealloc = method_setImplementation(class_getInstanceMethod(objc_lookUpClass("CAEAGLLayer"),sel_registerName("dealloc")),(IMP)deallocGLLayer);
        timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,0,0,dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE,0));
        dispatch_source_set_event_handler(timer,^{
            if (CACurrentMediaTime()-atomic_load(&composedAt) < interval) return;
            ipa_windows_unread(^{
                os_unfair_lock_lock(&glLock);
                for (unsigned i = 0; i < glShown.count; ++i) if (glShown.items[i].queue) ipa_image_queue_skip(glShown.items[i].queue);
                os_unfair_lock_unlock(&glLock);
            });
        });
    }
    dispatch_source_set_timer(timer,dispatch_time(DISPATCH_TIME_NOW,(int64_t)(interval*NSEC_PER_SEC)),(uint64_t)(interval*NSEC_PER_SEC),0);
    dispatch_resume(timer);
}
static void watchQueues(NSArray *queues, NSInteger rate) {
    composedQueues = queues.count ? queues : nil;
    if (!composedQueues) glFound = (GLQueues){0};
    skipImages(rate);
    if (composedQueues && !queueTimer) {
        const CFTimeInterval interval = 1.0/(rate > 0 ? rate : 60);
        queueTimer = CFRunLoopTimerCreate(NULL,CFAbsoluteTimeGetCurrent() + interval,interval,0,0,queueTick,NULL);
        CFRunLoopAddTimer(CFRunLoopGetMain(),queueTimer,kCFRunLoopCommonModes);
    } else if (!composedQueues && queueTimer) {
        CFRunLoopTimerInvalidate(queueTimer);
        CFRelease(queueTimer);
        queueTimer = NULL;
    }
}
static BOOL queuesDue(void) {
    for (id queue in composedQueues) if (ipa_image_queue_due(queue)) return YES;
    return NO;
}

static void slotsOffscreen(void) {
    if (!ipa_slots_count()) return;
    ipa_slots_begin_frame();
    slotsFrameDone();
}

// The window of the runner turns with the scene.
static CGSize told;
static void tellSizeOfScene(id scene) {
    if (![scene respondsToSelector:@selector(_FBSScene)]) return;
    NSObject *settings = [[scene _FBSScene] settings];
    if (![settings respondsToSelector:@selector(frame)] || ![settings respondsToSelector:@selector(interfaceOrientation)]) return;
    CGSize size = [(id)settings frame].size; // on the panel, which is upright in portrait
    if ([settings interfaceOrientation] > 2) size = CGSizeMake(size.height,size.width);
    if (size.width < 1 || size.height < 1 || CGSizeEqualToSize(size,told)) return;
    ipa_windows_stop_replay();
    told = size;
    ipa_bridge(IPAWindowSceneSize,(uint64_t)llround(size.width),(uint64_t)llround(size.height),0);
}
static void tellSceneSize(UIWindow *window) { tellSizeOfScene(window.windowScene); }

static void traceWindows(void);
static void tracePresentExit(int *unused) {
    (void)unused;
    if (traceCommits) [softwareChanges removeAllObjects];
    if (useDamage) {
        [damageLayers removeAllObjects];
        damageInvalid = NO;
    }
    ipa_trace_present(NO);
}
static void present(CFRunLoopObserverRef observer, CFRunLoopActivity activity, void *info) {
    if (preparingWindows) return;
    BOOL scope __attribute__((cleanup(finishPreparing))) = preparingWindows = YES;
    (void)scope;
    if (hiddenAncestors.count) [hiddenAncestors removeAllObjects];
    if (!dirty && !rendering && composedQueues && queuesDue()) dirty = YES;
    BOOL taken; // the picture made below has its changes
    if (!dirty || rendering || waitsForDisplay() || !ipa_windows_settle(&taken)) return;
    composedInterval = 0;
    if (traceCommits) {
        if (commitFrame < 4096)
            fprintf(stderr,"[ca-redraw] frame=%u changes=%u propagated=%u slots=%u model=%u overlay=%u\n",
                    commitFrame,commitChanges,commitPropagation,ipa_slots_count(),(unsigned)modelDirty,(unsigned)overlayDirty);
        ++commitFrame;
        commitChanges = commitPropagation = 0;
    }
    ipa_trace_present(YES);
    int traceScope __attribute__((cleanup(tracePresentExit))) = 0;
    (void)traceScope;
    const uint64_t presentID = ipa_trace_present_id();
    PresentTraceScope frameTrace = {presentID,0}, trace = {presentID,0};
    unsigned frameOutcome = IPAPresentTraceInterrupted;
    CAMetalLayer *initialDrawable = nil;
    presentTraceBegin(&frameTrace,IPAPointerTraceFrameEnter,IPAPointerTraceFrameExit);
    presentTraceBegin(&trace,IPAPointerTraceFramePrepareEnter,IPAPointerTraceFramePrepareExit);
    @try {
    dirty = NO;
    NSArray<UIWindow *> *windows = ipa_visible_windows();
    if (!windows.count) {
        if (useDamage) invalidateDamage();
        base = nil; cachedPlaneItems = nil; composed = NO; ipa_select_metal_base(nil);
        watchQueues(nil,0);
        slotsOffscreen();
        presentTraceEnd(&trace,IPAPresentTraceNoWindows);
        frameOutcome = IPAPresentTraceNoWindows; return;
    }
    CALayer *metal = nil;
    UIWindow *current = windows.firstObject;
    for (UIWindow *w in windows) {
        metal = visibleMetal(w.layer);
        if (metal) { current = w; break; }
    }
    if (useDamage && (metal || windows.count!=1 || current!=base)) invalidateDamage();
    if (base != current) {
        base = current;
        ipa_pointer_window_committed(current);
    }
    tellSceneSize(current);
    CALayer *root = current.layer;
    // The lowest drawable is the window's picture when it shows over all of
    // the window, as a game's does. A drawable in a part of the window (a
    // video in a list, a map) has the window's other content below and beside
    // it: the window is composed over the display's black, and every
    // drawable is a plane at its place.
    CAMetalLayer *selected = (CAMetalLayer *)metal;
    BOOL screen = NO;
    if (gpuWindows < 0) { const char *value = getenv("IPA_GPU_WINDOWS"); gpuWindows = !value || atoi(value); }
    CAMetalLayer *composer = gpuWindows ? ipa_window_display() : nil;
    // The GPU can be behind by more than the display's drawables: other Apps
    // and games use it too. The render server then skips the frame and the App
    // goes on: only the first try waits, the next ones come between the main
    // thread's events. After 30 s it is no longer a busy GPU, and bitmaps show
    // the windows until a drawable is free again.
    static CFTimeInterval lateSince;
    static BOOL gaveUp;
    if (composer && !ipa_drawable_free(composer,lateSince ? 0 : .1)) {
        const CFTimeInterval now = CACurrentMediaTime();
        if (!lateSince) lateSince = now;
        if (now-lateSince < 30) {
            dirty = YES;
            drawAgainAt(now,now,0);
            presentTraceEnd(&trace,IPAPresentTraceUnchanged);
            frameOutcome = IPAPresentTraceUnchanged;
            return;
        }
        if (!gaveUp) fprintf(stderr,"[gpu-windows] the display's drawables do not come back, windows are drawn as bitmaps\n");
        gaveUp = YES;
        composer = nil;
    } else {
        if (gaveUp) fprintf(stderr,"[gpu-windows] the display's drawables are back\n");
        lateSince = 0;
        gaveUp = NO;
    }
    WindowScan scan = {0};
    NSMutableArray *updates = nil;
    if (composer) {
        glFound = (GLQueues){0};
        ipa_slots_begin_frame();
        for (UIWindow *w in windows) {
            scan.root = w.layer;
            const BOOL ok = composable(scan.root,&scan);
            scan.root = nil;
            if (!ok) { composer = nil; break; }
        }
        if (composer && ipa_slots_waiting()) {
            ipa_slots_cancel_frame();
            const CFTimeInterval now = CACurrentMediaTime();
            dirty = YES;
            drawAgainAt(now,now,0);
            presentTraceEnd(&trace,IPAPresentTraceUnchanged);
            frameOutcome = IPAPresentTraceUnchanged;
            return;
        }
        if (composer && scan.drawables.count) updates = [NSMutableArray array];
        if (composer) for (CALayer *layer in scan.drawables)
            if (isDrawableLayer(layer) && !ipa_queue_drawable((CAMetalLayer *)layer,updates)) { composer = nil; break; }
        if (composer) { metal = nil; current = windows.firstObject; slotsFrameDone(); }
        else { ipa_slots_cancel_frame(); drawAgainAt(INFINITY,0,0); }
        if (composer && ipa_slots_count()) {
            if (!updates) updates = [NSMutableArray array];
            if (!ipa_slot_updates(updates)) updates = nil;
        }
        // Native windows and other app-owned image queues have separate
        // collectable callbacks and lifetime rules (skipImages).
        if (scan.queues.count) updates = nil;
        watchQueues(composer ? scan.queues : nil,current.screen.maximumFramesPerSecond);
    }
    if (composer) selected = composer;
    if (metal && !coversWindow((CAMetalLayer *)metal,root)) {
        CAMetalLayer *display = ipa_screen_base();
        if (display) { selected = display; screen = YES; }
    }
    // Before the first base is bound the host can stage overlay bitmaps
    // and texture snapshots without swapping (bridge.cpp window_layer == 0).
    // Binding it last prevents a flash of the bare drawable or black screen
    // base. Subsequent base switches still have a live host layer.
    // Between a drawable with planes and the picture of the windows the same
    // holds: the host keeps the planes of the new state back until its base.
    if (selected && (!selectedFirstDrawable || (composed && !composer))) initialDrawable = selected;
    BOOL replaced = initialDrawable != nil;
    if (selectedFirstDrawable && (composer ? !composed : initialDrawable != nil)) {
        ipa_bridge(IPAWindowHoldOverlay,0,0,0);
        if (composer) ipa_replace_metal_base(composer);
        replaced = YES;
    }
    if (!initialDrawable) composed = composer != nil;
    if (replaced || ipa_select_metal_base(selected)) {
        cachedPlaneItems = nil;
        overlayDirty = modelDirty = YES;
    }
    if (screen) ipa_fill_screen_base(selected,CGSizeMake(llround(current.bounds.size.width*current.screen.scale),
                                                         llround(current.bounds.size.height*current.screen.scale)));
    traceWindows();
    if (composer) {
        NSMutableArray *shownWindows = [NSMutableArray array];
        for (UIWindow *w in windows) if (w.alpha > 0) [shownWindows addObject:w];
        presentTraceEnd(&trace,IPAPresentTraceComplete);
        presentTraceBegin(&trace,IPAPointerTraceFallbackDrawEnter,IPAPointerTraceFallbackDrawExit);
        CGSize shown = current.bounds.size;
        if (told.width == shown.height && told.height == shown.width) shown = told; // it turns later than its scene
        const CGSize pixels = CGSizeMake(llround(shown.width*current.screen.scale),llround(shown.height*current.screen.scale));
        if (overlayRoots.count) ipa_bridge(10,0,0,0);
        overlayRoots = nil; cachedPlaneItems = nil; cachedOverlayDrawable = nil;
        CFTimeInterval next;
        const CFTimeInterval start = CACurrentMediaTime();
        const NSInteger rate = current.screen.maximumFramesPerSecond;
        composedInterval = 1.0/(rate > 0 ? rate : 60);
        // Every picture shows for the same time after its refresh, however long the App and the GPU took for it:
        // what moves evenly is seen to move evenly. A picture that is later than that shows at once.
        // A queue-only frame may have claimed this refresh between
        // waitsForDisplay and settle. Its due time is now final.
        composedRefresh = MAX(refreshOfPicture(start),round(ipa_windows_extra()/composedInterval)-1);
        composedStep = ipa_main_step();
        const CFTimeInterval shownAt = ipa_frame_duration(1) < 1 ? 0 : (composedRefresh + 2)*composedInterval;
        composedRate = rate;
        // The thread of the windows tells with ipa_windows_drawn when their animations need the next picture.
        // The thread may draw this tree again for its animations (WindowRenderer.m frameReplays), unless it holds
        // pictures that only the main thread may give back: the ones that left `updates` empty above.
        const BOOL replay = updates != nil || (!scan.drawables.count && !scan.queues.count && !ipa_slots_count());
        const int drawn = ipa_render_windows(shownWindows,composer,pixels,shownAt,replaced,scan.drawables,updates,replay,composedInterval,&next);
        composedAt = start;
        if (drawn == 1) drawAgainAt(next,start,rate);
        presentTraceEnd(&trace,drawn ? IPAPresentTraceSubmitted : IPAPresentTraceDeclined);
        if (!drawn) windowsNotDrawn(start);
        frameOutcome = IPAPresentTraceFallbackSubmitted;
        return;
    }
    // Windows in front of the drawable are part of the overlay.
    NSArray<UIWindow *> *front = [windows subarrayWithRange:NSMakeRange([windows indexOfObject:current] + 1, windows.count - [windows indexOfObject:current] - 1)];
    NSMutableArray *layers = metal ? (screen ? [NSMutableArray arrayWithObject:root] : [layersAbove(metal,root) mutableCopy]) : nil;
    const NSUInteger inside = layers.count;
    for (UIWindow *w in front) if (w.alpha > 0) [layers addObject:w.layer];
    if (metal && !layers.count) {
        cachedPlaneItems = nil;
        slotsOffscreen();
        presentTraceEnd(&trace,IPAPresentTraceNoOverlay);
        if (overlayRoots.count) {
            presentTraceBegin(&trace,IPAPointerTracePlanePublishEnter,IPAPointerTracePlanePublishExit);
            ipa_bridge(10,0,0,0);
            presentTraceEnd(&trace,IPAPresentTraceSubmitted);
        }
        overlayRoots = nil;
        overlayDirty = NO;
        modelDirty = YES;
        cachedOverlayDrawable = nil;
        frameOutcome = IPAPresentTraceNoOverlay;
        return;
    }
    if (metal && !overlayDirty && [overlayRoots isEqualToArray:layers]) {
        presentTraceEnd(&trace,IPAPresentTraceUnchanged);
        frameOutcome = IPAPresentTraceUnchanged; return;
    }
    if (![overlayRoots isEqualToArray:layers]) modelDirty = YES;
    overlayRoots = layers;
    overlayDirty = NO;
    // A last, full-frame Metal plane can stay on the GPU, above a cached
    // QuartzCore bitmap. Other orderings retain the complete bitmap path.
    CAMetalLayer *direct = nil;
    NSUInteger directIndex = NSNotFound;
    if (metal) for (NSUInteger i = 0; i < layers.count; ++i) {
        if (emptyLayerTree(layers[i])) continue;
        if (direct) { direct = nil; break; }
        if (i < inside) {
            direct = plainFullFrameDrawable(layers[i],root);
            if (direct) {
                for (CALayer *p = ((CALayer *)layers[i]).superlayer; p; p = p.superlayer) {
                    if (p.hidden || p.opacity != 1 || p.mask || p.geometryFlipped ||
                        !CATransform3DIsAffine(p.transform) || !CATransform3DIsIdentity(p.sublayerTransform) ||
                        (p.masksToBounds && (p.cornerRadius || !CGRectContainsRect(CGRectApplyAffineTransform(p.bounds,toRoot(p,root)),root.bounds)))) {
                        direct = nil; break;
                    }
                    if (p == root) break;
                }
                directIndex = i;
            }
        }
        // A second drawable below this one would also need an independently
        // changing snapshot; the one-plane fast path cannot cache it.
        if (!direct && visibleMetal(layers[i])) break;
    }
    if (direct && !ipa_can_present_overlay_texture(direct,NULL)) direct = nil;
    if (direct) for (CALayer *layer in layers) if (hasBackdrop(layer)) { direct = nil; break; }
    presentTraceEnd(&trace,IPAPresentTraceComplete);
    if (direct && direct == cachedOverlayDrawable && !modelDirty) {
        presentTraceBegin(&trace,IPAPointerTraceDirectPublishEnter,IPAPointerTraceDirectPublishExit);
        const BOOL accepted = ipa_present_overlay_texture(direct,NULL);
        presentTraceEnd(&trace,accepted ? IPAPresentTraceAccepted : IPAPresentTraceDeclined);
        if (accepted) { frameOutcome = IPAPresentTraceDirectAccepted; return; }
    }
    if (!direct && metal && selected.device) {
        ipa_slots_begin_frame();
        if (presentOverlayPlanes(layers,root,presentID)) {
            slotsFrameDone();
            frameOutcome = IPAPresentTracePlanesAccepted; return;
        }
        // A partial plane attempt cannot retire queues in the displayed
        // frame. The complete fallback below will decide what stays visible.
        ipa_slots_cancel_frame();
    }
    // The fallback range includes dimension validation and bitmap allocation.
    presentTraceBegin(&trace,IPAPointerTraceFallbackDrawEnter,IPAPointerTraceFallbackDrawExit);
    cachedPlaneItems = nil;
    const CGRect bounds = current.bounds;
    const CGFloat scale = current.screen.scale;
    const CGFloat wp = bounds.size.width * scale, hp = bounds.size.height * scale;
    if (!isfinite(wp) || !isfinite(hp) || wp < 1 || hp < 1 || wp > 16384 || hp > 16384) {
        presentTraceEnd(&trace,IPAPresentTraceInvalidDimensions);
        frameOutcome = IPAPresentTraceInvalidDimensions;
        presentTraceEnd(&frameTrace,frameOutcome);
        unsupported("UIWindow bitmap dimensions"); return;
    }
    const size_t w = (size_t)llround(wp), h = (size_t)llround(hp);
    if (!bitmap || CGBitmapContextGetWidth(bitmap) != w || CGBitmapContextGetHeight(bitmap) != h) {
        if (useDamage) invalidateDamage();
        if (bitmap) CGContextRelease(bitmap);
        CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
        bitmap = CGBitmapContextCreate(NULL, w, h, 8, w*4, space,
                                       kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
        CGColorSpaceRelease(space);
        if (!bitmap) {
            presentTraceEnd(&trace,IPAPresentTraceAllocationFailed);
            frameOutcome = IPAPresentTraceAllocationFailed;
            presentTraceEnd(&frameTrace,frameOutcome);
            unsupported("UIWindow CGBitmapContextCreate"); return;
        }
    }
    traceWindows();
    rendering = YES;
    ipa_slots_begin_frame();
    CFTimeInterval sw = softwareStart();
    if (sw) softwareTime = (SoftwareTiming){.windows = (unsigned)front.count};
    const BOOL external = !metal && visibleExternal(root);
    if (useDamage && external) invalidateDamage();
    const CGRect repair = useDamage ? softwareDamage(root,bounds,scale) : CGRectNull;
    const BOOL partial = !CGRectIsNull(repair);
    CFTimeInterval partialStart = partial ? CACurrentMediaTime() : 0;
    CGContextSaveGState(bitmap);
    if (partial) CGContextClipToRect(bitmap,repair);
    CGContextClearRect(bitmap, CGRectMake(0, 0, w, h));
    CGContextTranslateCTM(bitmap, 0, h);
    CGContextScaleCTM(bitmap, scale, -scale);
    CGContextTranslateCTM(bitmap, -bounds.origin.x, -bounds.origin.y);
    softwareMark(&sw,&softwareTime.clear);
    Bands bands __attribute__((cleanup(cancelBands))) = {0};
    if (!partial) beginBands(&bands);
    if (metal) {
        for (NSUInteger i = 0; i < inside; ++i) {
            if (direct && (i == directIndex || emptyLayerTree(layers[i]))) continue;
            renderOverlay(layers[i],root);
        }
    } else if (external) renderTree(root);
    else if (!renderWithBackdrops(root,root,bounds,scale,partial,&bands)) [root renderInContext:bitmap];
    softwareMark(&sw,&softwareTime.tree);
    for (UIWindow *w in front)
        if ((!direct || !emptyLayerTree(w.layer)) && (metal || !renderWithBackdrops(w.layer,root,bounds,scale,NO,&bands))) renderWindow(w,current);
    endBands(&bands);
    CGContextRestoreGState(bitmap);
    if (sw) {
        softwareMark(&sw,&softwareTime.front);
        const SoftwareTiming t = softwareTime;
        fprintf(stderr,"[ca-software] frame=%u metal=%d windows=%u pieces=%u effects=%u clear=%.0f tree=%.0f front=%.0f "
                       "overlay=%.0f filter=%.0f down=%.0f kernel=%.0f mask=%.0f blend=%.0f\n",
                commitFrame-1,metal!=nil,t.windows,t.pieces,t.effects,t.clear*1e6,t.tree*1e6,t.front*1e6,
                t.overlay*1e6,t.filter*1e6,t.down*1e6,t.kernel*1e6,t.mask*1e6,t.blend*1e6);
    }
    if (partial && checkDamage) {
        const CFTimeInterval elapsed = CACurrentMediaTime()-partialStart;
        const size_t length = h*CGBitmapContextGetBytesPerRow(bitmap);
        NSData *candidate = [NSData dataWithBytes:CGBitmapContextGetData(bitmap) length:length];
        const CFTimeInterval fullStart = CACurrentMediaTime();
        CGContextClearRect(bitmap, CGRectMake(0,0,w,h));
        CGContextSaveGState(bitmap);
        CGContextTranslateCTM(bitmap,0,h);
        CGContextScaleCTM(bitmap,scale,-scale);
        CGContextTranslateCTM(bitmap,-bounds.origin.x,-bounds.origin.y);
        Bands none = {0};
        if (!renderWithBackdrops(root,root,bounds,scale,NO,&none)) [root renderInContext:bitmap];
        CGContextRestoreGState(bitmap);
        const CFTimeInterval full = CACurrentMediaTime()-fullStart;
        const uint8_t *before = candidate.bytes, *after = CGBitmapContextGetData(bitmap);
        size_t first = length;
        if (!before || !after) { unsupported("software verification allocation"); return; }
        if (memcmp(before,after,length)) {
            first = 0;
            while (first<length && before[first]==after[first]) ++first;
        }
        fprintf(stderr,"[ca-damage] frame=%u rect=%.0f,%.0f,%.0f,%.0f partial_us=%.0f full_us=%.0f "
                       "equal=%d first=%zu bytes=%zu\n",commitFrame ? commitFrame-1 : 0,
                repair.origin.x,repair.origin.y,repair.size.width,repair.size.height,
                elapsed*1e6,full*1e6,first==length,first,length);
    }
    presentTraceEnd(&trace,IPAPresentTraceComplete);
    if (direct) {
        presentTraceBegin(&trace,IPAPointerTraceDirectPublishEnter,IPAPointerTraceDirectPublishExit);
        IPAMetalOverlayBitmap background = {(uintptr_t)CGBitmapContextGetData(bitmap),(uint32_t)w,(uint32_t)h};
        const BOOL accepted = ipa_present_overlay_texture(direct,&background);
        presentTraceEnd(&trace,accepted ? IPAPresentTraceAccepted : IPAPresentTraceDeclined);
        if (accepted) {
            cachedOverlayDrawable = direct;
            modelDirty = NO;
            rendering = NO;
            slotsFrameDone();
            frameOutcome = IPAPresentTraceDirectAccepted;
            return;
        }
        // The drawable changed after the eligibility check. Complete the
        // bitmap with that last visible plane before publishing the fallback.
        presentTraceBegin(&trace,IPAPointerTraceFallbackDrawEnter,IPAPointerTraceFallbackDrawExit);
        CGContextSaveGState(bitmap);
        CGContextTranslateCTM(bitmap,0,h);
        CGContextScaleCTM(bitmap,scale,-scale);
        CGContextTranslateCTM(bitmap,-bounds.origin.x,-bounds.origin.y);
        renderOverlay(layers[directIndex],root);
        CGContextRestoreGState(bitmap);
        presentTraceEnd(&trace,IPAPresentTraceComplete);
    }
    cachedOverlayDrawable = nil;
    modelDirty = NO;
    presentTraceBegin(&trace,IPAPointerTraceFallbackPublishEnter,IPAPointerTraceFallbackPublishExit);
    ipa_bridge(metal ? 10 : 6, (uintptr_t)CGBitmapContextGetData(bitmap), w, h);
    presentTraceEnd(&trace,IPAPresentTraceSubmitted);
    rendering = NO;
    slotsFrameDone();
    frameOutcome = IPAPresentTraceFallbackSubmitted;
    } @finally {
        if (initialDrawable && (frameOutcome == IPAPresentTraceNoOverlay ||
                                frameOutcome == IPAPresentTraceDirectAccepted ||
                                frameOutcome == IPAPresentTracePlanesAccepted ||
                                frameOutcome == IPAPresentTraceFallbackSubmitted)) {
            selectedFirstDrawable = YES;
            composed = initialDrawable == ipa_window_display();
            ipa_select_metal_base(initialDrawable);
        }
        // Ordinary returns set an explicit result. Exceptions retain the
        // Interrupted result, close any active range, and keep propagating.
        if (frameOutcome == IPAPresentTraceInterrupted) ipa_slots_cancel_frame();
        presentTraceEnd(&trace,IPAPresentTraceInterrupted);
        presentTraceEnd(&frameTrace,frameOutcome);
    }
}

// Diagnostics (host IPA_LAYER_TRACE=1, bridge operation 13): the windows and
// layer trees of each composited frame, at most every two seconds.
static void traceLayer(CALayer *layer, int depth, int *lines) {
    if (*lines >= 3000) return;
    ++*lines;
    CGColorRef color = layer.backgroundColor;
    const CGFloat *rgba = color && CGColorGetNumberOfComponents(color) == 4 ? CGColorGetComponents(color) : NULL;
    id contents = layer.contents;
    CGRect f = layer.frame;
    NSMutableString *filters = [NSMutableString string];
    for (id filter in layer.filters) {
        [filters appendFormat:@" [%@%s", [filter valueForKey:@"type"], filterEnabled(filter) ? "" : " off"];
        for (NSString *key in @[@"inputAmount", @"inputRadius", @"inputValues"]) {
            id value = nil;
            @try { value = [filter valueForKey:key]; } @catch (NSException *exception) { continue; }
            if ([value isKindOfClass:NSArray.class]) value = [value componentsJoinedByString:@","];
            if (value) [filters appendFormat:@" %@", value];
        }
        [filters appendString:@"]"];
    }
    for (NSString *key in layer.animationKeys) {
        CAAnimation *animation = [layer animationForKey:key];
        [filters appendFormat:@" {%@ %@%s%@}", key, NSStringFromClass(animation.class), animation.removedOnCompletion ? "" : " kept", animation.fillMode];
    }
    if (contents && CFGetTypeID((__bridge CFTypeRef)contents) == CGImageGetTypeID()) {
        CGImageRef image = (__bridge CGImageRef)contents;
        CGColorSpaceRef space = CGImageGetColorSpace(image);
        NSString *name = space ? CFBridgingRelease(CGColorSpaceCopyName(space)) : nil;
        [filters appendFormat:@" <%zux%zu %zu/%zu info=%x %@%s gravity=%@ multiply=%d>",CGImageGetWidth(image),CGImageGetHeight(image),
            CGImageGetBitsPerComponent(image),CGImageGetBitsPerPixel(image),(unsigned)CGImageGetBitmapInfo(image),
            space ? name ?: [NSString stringWithFormat:@"model %d",CGColorSpaceGetModel(space)] : @"no space",
            CGImageIsMask(image) ? " mask" : "",layer.contentsGravity,[layer valueForKey:@"contentsMultiplyColor"] != nil];
    }
    if (layer.cornerRadius) [filters appendFormat:@" corner=%.1f %@ at %lx", layer.cornerRadius, layer.cornerCurve, (unsigned long)layer.maskedCorners];
    if (layer.mask) [filters appendFormat:@" mask=%@", NSStringFromClass(layer.mask.class)];
    if ([layer isKindOfClass:objc_lookUpClass("CALayerHost")]) [filters appendFormat:@" context=%@", [layer valueForKey:@"contextId"]];
    const CATransform3D t = layer.transform, u = layer.sublayerTransform;
    if (!CATransform3DIsIdentity(t) || !CATransform3DIsIdentity(u))
        [filters appendFormat:@" bounds=%gx%g transform=%g,%g,%g,%g sub=%g,%g", layer.bounds.size.width, layer.bounds.size.height, t.m11, t.m12, t.m21, t.m22, u.m11, u.m22];
    fprintf(stderr, "[layers] %*s%s%s%s (%.0f,%.0f %.0fx%.0f)%s%s op=%.2f bg=%s%s%s%s\n", depth * 2, "",
            class_getName(layer.class), layer.delegate ? " / " : "", layer.delegate ? class_getName([(id)layer.delegate class]) : "",
            f.origin.x, f.origin.y, f.size.width, f.size.height, layer.hidden ? " hidden" : "", layer.masksToBounds ? " clip" : "",
            layer.opacity, rgba ? [NSString stringWithFormat:@"%.2f,%.2f,%.2f,%.2f", rgba[0], rgba[1], rgba[2], rgba[3]].UTF8String : color ? "other" : "none",
            contents ? " contents=" : "", contents ? class_getName([contents class]) : "", filters.UTF8String);
    if (layer.hidden || depth > 30) return;
    for (CALayer *child in orderedChildren(layer)) traceLayer(child, depth + 1, lines);
}
static void traceWindows(void) {
    static int enabled = -1;
    if (enabled < 0) enabled = (int)ipa_bridge(13, 0, 0, 0);
    if (!enabled) return;
    static CFTimeInterval last;
    const CFTimeInterval now = CACurrentMediaTime();
    if (now - last < 2) return;
    last = now;
    for (UIWindow *window in ipa_visible_windows()) {
        fprintf(stderr, "[layers] window %s level=%.0f alpha=%.2f key=%d controller=%s%s\n", class_getName(window.class),
                (double)window.windowLevel, window.alpha, window.isKeyWindow,
                window.rootViewController ? object_getClassName(window.rootViewController) : "none", window == base ? " base" : "");
        for (CALayer *p = window.layer; p; p = p.superlayer) {
            const CATransform3D m = p.transform;
            fprintf(stderr, "[layers]   placed %s bounds=(%.0f,%.0f %.0fx%.0f) at (%.1f,%.1f) turn=(%.2f,%.2f %.2f,%.2f)\n", class_getName(p.class),
                    p.bounds.origin.x, p.bounds.origin.y, p.bounds.size.width, p.bounds.size.height, p.position.x, p.position.y,
                    m.m11, m.m12, m.m21, m.m22);
        }
        int lines = 0;
        traceLayer(window.layer, 1, &lines);
        // The drawable that is presented as the window's base, with the
        // chain of layers above it, also past the line limit.
        CAMetalLayer *metal = (CAMetalLayer *)visibleMetal(window.layer);
        if (metal) {
            const CGRect frame = CGRectApplyAffineTransform(metal.bounds, toRoot(metal, window.layer));
            CGRect visible, crop; BOOL shaped;
            const BOOL placed = drawablePlacement(metal, window.layer, &visible, &crop, &shaped, NULL);
            fprintf(stderr, "[layers] base drawable %.0fx%.0f in (%.1f,%.1f %.1fx%.1f) gravity=%s opaque=%d placed=%d "
                    "shown=(%.1f,%.1f %.1fx%.1f) crop=(%.3f,%.3f %.3fx%.3f) covers=%d\n",
                    metal.drawableSize.width, metal.drawableSize.height, frame.origin.x, frame.origin.y,
                    frame.size.width, frame.size.height, metal.contentsGravity.UTF8String, metal.opaque, placed,
                    visible.origin.x, visible.origin.y, visible.size.width, visible.size.height,
                    crop.origin.x, crop.origin.y, crop.size.width, crop.size.height, coversWindow(metal, window.layer));
            for (CALayer *p = metal; p && p != window.layer; p = p.superlayer)
                fprintf(stderr, "[layers]   under %s%s%s (%.0f,%.0f %.0fx%.0f)%s radius=%.1f op=%.2f%s%s%s\n", class_getName(p.class),
                        p.delegate ? " / " : "", p.delegate ? class_getName([(id)p.delegate class]) : "", p.frame.origin.x,
                        p.frame.origin.y, p.frame.size.width, p.frame.size.height, p.masksToBounds ? " clip" : "", p.cornerRadius,
                        p.opacity, p.mask ? " mask" : "", CATransform3DIsAffine(p.transform) ? "" : " 3d",
                        CGRectEqualToRect(p.contentsRect, CGRectMake(0,0,1,1)) && CGRectEqualToRect(p.contentsCenter, CGRectMake(0,0,1,1)) ? "" : " contentsRect");
        }
    }
}

static void observeWindows(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        windowClass = objc_lookUpClass("UIWindow");
        const char *diagnostic = getenv("IPA_TRACE_CA_COMMITS");
        traceCommits = diagnostic && !strcmp(diagnostic, "1");
        const char *verify = getenv("IPA_CHECK_SOFTWARE_DAMAGE");
        checkDamage = verify && !strcmp(verify,"1");
        useDamage = checkDamage;
        if (useDamage) damageLayers = [NSHashTable hashTableWithOptions:NSPointerFunctionsObjectPointerPersonality];
        if (traceCommits) softwareChanges = [NSHashTable weakObjectsHashTable];
        Method draw = class_getInstanceMethod(objc_lookUpClass("UIView"),@selector(drawViewHierarchyInRect:afterScreenUpdates:));
        currentGraphicsContext = dlsym(RTLD_DEFAULT,"UIGraphicsGetCurrentContext");
        if (draw && currentGraphicsContext) originalHierarchyDrawing = method_setImplementation(draw,(IMP)drawHierarchy);
        ipa_install_pickers();
        ipa_install_web_pages();
        installWebSnapshot();
        _dyld_register_func_for_add_image(imageAdded);
        changedLayers = [NSHashTable weakObjectsHashTable];
        if (![windowClass respondsToSelector:@selector(allWindowsIncludingInternalWindows:onlyVisibleWindows:)]) {
            unsupported("+[UIWindow allWindowsIncludingInternalWindows:onlyVisibleWindows:]"); return;
        }
        SEL sel = sel_registerName("_didCommitLayer:");
        Method commit = class_getInstanceMethod(CALayer.class, sel);
        if (!commit) { unsupported("-[CALayer _didCommitLayer:]"); return; }
        g_layer_commit = method_setImplementation(commit, (IMP)didCommitLayer);
        Method copy = class_getInstanceMethod(CALayer.class,sel_registerName("_copyRenderLayer:layerFlags:commitFlags:"));
        if (copy && !strcmp(method_getTypeEncoding(copy), "^v36@0:8^v16I24^I28")) {
            hiddenAncestors = [NSHashTable weakObjectsHashTable];
            g_copy_render_layer = method_setImplementation(copy, (IMP)copyRenderLayer);
        }
        observeFilterParameters();
        NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
        [center addObserverForName:@"UIWindowDidBecomeVisibleNotification" object:nil queue:nil
            usingBlock:^(NSNotification *note) {
                if (![NSThread isMainThread]) { unsupported("UIWindow visibility off main thread"); return; }
                static NSInteger count;
                // From the first visible window onward, a drawable can be
                // just one tile in it. Until the first composition chooses
                // the base, accept textures as upper layers. Keep standalone
                // Metal programs without a UIWindow on their direct path.
                if (!count) { composed = NO; ipa_select_metal_base(nil); }
                objc_setAssociatedObject(note.object, &shown, @(++count), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
                if (useDamage) invalidateDamage();
                ipa_observe_pointer();
                // The runner opens its window here at the latest, before the
                // App has drawn: a launch screen stands in on a device.
                tellSceneSize(note.object);
                // The window is drawn at the main run loop's next commit, as
                // on a device: UIKit makes windows visible inside launch
                // (-[UIApplication _runWithMainScene:transitionContext:
                // completion:]) before it checks that every window has a
                // root view controller (UIKitCore 0x18a1e6880), and
                // renderInContext: lays the tree out, so drawing here would
                // run the app's layout inside launch: a window its layout
                // creates is then part of that check.
                dirty = YES;
            }];
        for (NSString *name in @[@"UIWindowDidBecomeHiddenNotification", @"UIWindowDidBecomeKeyNotification"]) // the front window changes
            [center addObserverForName:name object:nil queue:nil usingBlock:^(NSNotification *note) {
                if ([NSThread isMainThread] && [name isEqualToString:@"UIWindowDidBecomeHiddenNotification"])
                    ipa_windows_stop_replay();
                if (useDamage) invalidateDamage();
                dirty = YES;
            }];
        for (NSString *name in @[@"UISceneDidDisconnectNotification", @"UISceneDidEnterBackgroundNotification"])
            [center addObserverForName:name object:nil queue:nil usingBlock:^(NSNotification *note) {
                if ([NSThread isMainThread]) ipa_windows_stop_replay();
            }];
        [center addObserverForName:@"UIApplicationDidEnterBackgroundNotification" object:nil queue:nil
            usingBlock:^(NSNotification *note) {
                if ([NSThread isMainThread]) ipa_windows_background(YES);
            }];
        [center addObserverForName:@"UIApplicationWillEnterForegroundNotification" object:nil queue:nil
            usingBlock:^(NSNotification *note) {
                if ([NSThread isMainThread]) ipa_windows_background(NO);
            }];
        CFRunLoopObserverRef obs = CFRunLoopObserverCreate(NULL, kCFRunLoopBeforeWaiting | kCFRunLoopExit,
                                                            true, INT_MAX, present, NULL);
        CFRunLoopAddObserver(CFRunLoopGetMain(), obs, kCFRunLoopCommonModes);
        CFRelease(obs);
    });
}

static id remoteContextWithOptions(id self, SEL cmd, NSDictionary *options) {
    id context = ((id (*)(id, SEL, NSDictionary *))g_local_context)(self, sel_registerName("localContextWithOptions:"), options);
    if (context && ipa_bridge(12, 0, 0, 0) == 0) {
        // Never export protected output to an ordinary host surface.
        if ([options[@"secure"] boolValue]) {
            ipa_bridge(2, (uintptr_t)"secure remote CAContext", 0, 0);
            __builtin_trap();
        }
        ipa_share_remote_context(context);
    } else if (context && NSThread.isMainThread && ipa_bridge(5, 0, 0, 0)) observeWindows();
    return context;
}

void ipa_install_context(void) {
    Class context = objc_lookUpClass("CAContext");
    if (!context) return; // a process without QuartzCore
    Method remote = class_getClassMethod(context, sel_registerName("remoteContextWithOptions:"));
    Method local = class_getClassMethod(context, sel_registerName("localContextWithOptions:"));
    if (!remote || !local) {
        ipa_bridge(2, (uintptr_t)"+[CAContext remoteContextWithOptions:/localContextWithOptions:]", 0, 0);
        __builtin_trap();
    }
    g_local_context = method_getImplementation(local);
    // The scene of the App is known before its first window: the runner opens
    // its window with it, where a device shows the launch screen.
    [NSNotificationCenter.defaultCenter addObserverForName:@"UISceneWillConnectNotification" object:nil queue:nil
        usingBlock:^(NSNotification *note) {
            if (NSThread.isMainThread && ipa_bridge(5, 0, 0, 0)) tellSizeOfScene(note.object);
        }];
    method_setImplementation(remote, (IMP)remoteContextWithOptions);
}
