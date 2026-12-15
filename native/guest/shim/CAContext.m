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
#import <CoreFoundation/CoreFoundation.h>
#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIWindow.h>
#import <UIKit/UIScreen.h>
#include <dlfcn.h>
#include <limits.h>
#include <string.h>
#include <mach-o/dyld.h>
#include <objc/message.h>
#include <math.h>
#include "metal_bridge.h"
#include "pointer_bridge.h"
#include "backdrop_matrix.h"

extern uint64_t ipa_bridge(uint64_t, uint64_t, uint64_t, uint64_t);
extern void ipa_observe_pointer(void);
extern void ipa_trace_present(BOOL entering);
extern uint64_t ipa_trace_present_id(void);
extern void ipa_trace_present_stage(unsigned stage, uint64_t presentID, unsigned outcome);
extern void ipa_pointer_window_committed(UIWindow *window);
extern BOOL ipa_select_metal_base(CAMetalLayer *layer);
extern id ipa_drawable_image(CAMetalLayer *layer);
extern BOOL ipa_present_overlay_texture(CAMetalLayer *layer, const IPAMetalOverlayBitmap *bitmap);
extern BOOL ipa_can_present_overlay_texture(CAMetalLayer *layer);
extern BOOL ipa_present_overlay_layers(NSArray *layers, IPAFilteredOverlayLayer *planes);
extern CAMetalLayer *ipa_screen_base(void);
extern void ipa_fill_screen_base(CAMetalLayer *layer, CGSize pixels);
extern BOOL ipa_slot_layer(CALayer *layer);
extern CGImageRef ipa_slot_image(CALayer *layer);
extern void ipa_slots_begin_frame(void);
extern void ipa_slots_end_frame(void);
extern unsigned ipa_slots_count(void);
extern BOOL ipa_slots_tick(void);

@interface UIWindow (IPAVisibleWindows)
+ (NSArray<UIWindow *> *)allWindowsIncludingInternalWindows:(BOOL)internal onlyVisibleWindows:(BOOL)visible;
@end

static IMP g_local_context;
static IMP g_layer_commit;
static IMP originalHierarchyDrawing;
static CGContextRef (*currentGraphicsContext)(void);
static __weak UIWindow *base; // the window that covers the frame: the bitmap has its coordinates
static BOOL dirty, rendering;
static CGContextRef bitmap;
static NSArray<CALayer *> *overlayRoots;
static BOOL overlayDirty;
static BOOL modelDirty = YES;
static __weak CAMetalLayer *cachedOverlayDrawable;
static NSHashTable<CALayer *> *changedLayers;
static NSArray *cachedPlaneItems;
static CGRect cachedPlaneBounds;
static CGFloat cachedPlaneScale;
static CGFloat targetScale; // pixels of the Metal picture below for one point

static Class windowClass;
static char shown; // the order in which windows became visible

static void unsupported(const char *name) {
    ipa_bridge(2, (uintptr_t)name, 0, 0);
}

// 21D61 -[CALayer(CALayerPrivate) _didCommitLayer:] at 0x1893e4390.
// Preserve the original commit and schedule a repaint only for the layer tree
// of a window. The run loop observer coalesces multiple dirty layers.
static void didCommitLayer(CALayer *layer, SEL cmd, void *state) {
    ((void (*)(id, SEL, void *))g_layer_commit)(layer, cmd, state);
    if (![NSThread isMainThread] || rendering) return;
    for (CALayer *p = layer; p; p = p.superlayer) {
        if ([overlayRoots containsObject:p]) overlayDirty = modelDirty = YES;
        if ([(id)p.delegate isKindOfClass:windowClass]) {
            if (p == layer) ipa_pointer_window_committed((UIWindow *)p.delegate);
            dirty = YES;
            if (cachedPlaneItems) [changedLayers addObject:layer];
            break;
        }
    }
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
UIWindow *ipa_base_window(void) { return base; }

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
    return [children sortedArrayWithOptions:NSSortStable usingComparator:^NSComparisonResult(CALayer *a, CALayer *b) {
        return a.zPosition < b.zPosition ? NSOrderedAscending : a.zPosition > b.zPosition ? NSOrderedDescending : NSOrderedSame;
    }];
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
    else if (ipa_slot_layer(source)) copy.contents = (__bridge id)ipa_slot_image(source);
    else copy.contents = source.contents;
    // A slot's content is sized by the render server: FigVideoLayer leaves
    // contentsScale 0, which would make the copied image infinitely large.
    copy.contentsScale = source.contentsScale > 0 || !ipa_slot_layer(source) ? source.contentsScale : 1;
    copy.contentsGravity = source.contentsGravity;
    copy.contentsRect = source.contentsRect;
    copy.contentsCenter = source.contentsCenter;
    if (source.mask) copy.mask = compositingLayer(source.mask,scale);
    for (CALayer *child in source.sublayers)
        if (!child.hidden && child.opacity > 0) [copy addSublayer:compositingLayer(child,scale)];
    return copy;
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
    copy.contents = source.contents;
    // A slot's content is sized by the render server: FigVideoLayer leaves
    // contentsScale 0, which would make the copied image infinitely large.
    copy.contentsScale = source.contentsScale > 0 || !ipa_slot_layer(source) ? source.contentsScale : 1;
    copy.contentsGravity = source.contentsGravity;
    copy.contentsRect = source.contentsRect;
    copy.contentsCenter = source.contentsCenter;
    copy.geometryFlipped = source.geometryFlipped;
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
                CGPathRef path = CGPathCreateWithRoundedRect(p.bounds,radius,radius,&t);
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
// of it cropped), or its placement is one that planes cannot show: then it
// stays the window's base picture.
static BOOL coversWindow(CAMetalLayer *layer, CALayer *root) {
    CGRect visible, crop; BOOL shaped;
    if (!drawablePlacement(layer,root,&visible,&crop,&shaped,NULL)) return YES;
    const CGRect b = root.bounds;
    return fabs(CGRectGetMinX(visible)-CGRectGetMinX(b)) < 1 && fabs(CGRectGetMinY(visible)-CGRectGetMinY(b)) < 1 &&
           fabs(CGRectGetMaxX(visible)-CGRectGetMaxX(b)) < 1 && fabs(CGRectGetMaxY(visible)-CGRectGetMaxY(b)) < 1 &&
           crop.size.width > 0.99 && crop.size.height > 0.99;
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
            if (!ipa_can_present_overlay_texture((id)layer)) { if (!declinedAt) { declinedAt = layer; declinedLine = __LINE__; } return NO; }
            [items addObject:layer];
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
static void eachDrawableClip(CAMetalLayer *layer, CALayer *root, void (^clip)(CGRect, CGFloat, CGAffineTransform)) {
    for (CALayer *p = layer; p; p = p.superlayer) {
        if (p.masksToBounds)
            clip(p.bounds,fmin(p.cornerRadius,fmin(p.bounds.size.width,p.bounds.size.height)*0.5),toRoot(p,root));
        if (p == root || [(id)p.delegate isKindOfClass:windowClass]) break;
    }
}
static NSArray *drawableCoverageKey(CAMetalLayer *layer, CALayer *root, CGRect frame, CGRect content, CGFloat scale) {
    NSMutableArray *key = [NSMutableArray arrayWithObjects:@(scale),numbers(frame.origin.x,frame.origin.y,frame.size.width,frame.size.height),
                           numbers(content.origin.x,content.origin.y,content.size.width,content.size.height),nil];
    eachDrawableClip(layer,root,^(CGRect bounds, CGFloat radius, CGAffineTransform t) {
        const CGRect r = CGRectApplyAffineTransform(bounds,t);
        [key addObject:[NSString stringWithFormat:@"%@ %.3f",numbers(r.origin.x,r.origin.y,r.size.width,r.size.height),radius]];
    });
    return key;
}
static void drawableCoverage(CAMetalLayer *layer, CALayer *root, CGRect frame, CGRect content, CGContextRef context) {
    const size_t pw = CGBitmapContextGetWidth(context), ph = CGBitmapContextGetHeight(context);
    CGContextSaveGState(context);
    CGContextTranslateCTM(context,0,ph); CGContextScaleCTM(context,pw/frame.size.width,-(CGFloat)ph/frame.size.height);
    CGContextTranslateCTM(context,-frame.origin.x,-frame.origin.y);
    eachDrawableClip(layer,root,^(CGRect bounds, CGFloat radius, CGAffineTransform t) {
        CGPathRef path = CGPathCreateWithRoundedRect(bounds,radius,radius,&t);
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
    static NSString *last;
    NSString *now = [NSString stringWithFormat:@"%s %s%s%s", why, layer ? class_getName(layer.class) : "",
                     layer.delegate ? " / " : "", layer.delegate ? class_getName([(id)layer.delegate class]) : ""];
    if (!enabled || [last isEqualToString:now]) return;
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
    const BOOL rebuild = ![cachedPlaneItems isEqualToArray:items] || (modelDirty && !changedLayers.count) ||
                         !CGRectEqualToRect(cachedPlaneBounds,bounds) || cachedPlaneScale != scale;
    presentTraceEnd(&trace,IPAPresentTraceComplete);
    presentTraceBegin(&trace,IPAPointerTracePlaneBitmapEnter,IPAPointerTracePlaneBitmapExit);
    IPAFilteredOverlayLayer planes[128] = {};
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
        planes[i].color_matrix_mode = result == 1;
    }
    NSMutableArray *textures = [NSMutableArray array];
    rendering = YES;
    if (rebuild) for (CALayer *layer in planeBitmaps.keyEnumerator.allObjects)
        if ([items indexOfObjectIdenticalTo:layer] == NSNotFound) [planeBitmaps removeObjectForKey:layer];
    for (NSUInteger i=0; i<items.count; ++i) {
        CALayer *layer = items[i];
        const BOOL metal = isDrawableLayer(layer);
        const BOOL effect = isBackdrop(layer) && layer.filters.count;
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
            if (!shaped) continue;
            // A rounded clip: the plane shows the drawable through a coverage
            // bitmap of the clips, at the window's scale.
            planes[i].backdrop = 2;
            const size_t cw = ceil(frame.size.width*scale), ch = ceil(frame.size.height*scale);
            NSArray *key = drawableCoverageKey((CAMetalLayer *)layer,root,frame,content,scale);
            IPAPlaneBitmap *kept = [planeBitmaps objectForKey:layer];
            CGContextRef context;
            if (kept && kept->context && [kept->key isEqual:key]) {
                if (!rebuild) continue;
                context = kept->context;
            } else {
                if (!cw || !ch || !(context = planeContext(layer,cw,ch))) {
                    rendering = NO;
                    presentTraceEnd(&trace,!cw || !ch ? IPAPresentTraceInvalidDimensions : IPAPresentTraceAllocationFailed);
                    return NO;
                }
                drawableCoverage((CAMetalLayer *)layer,root,frame,content,context);
                ((IPAPlaneBitmap *)[planeBitmaps objectForKey:layer])->key = key;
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
            // No finer than the picture that it covers.
            const CGFloat coverageScale = fmin(scale,fmax(targetScale,0.25));
            pw = ceil(frame.size.width*coverageScale); ph = ceil(frame.size.height*coverageScale);
            CGFloat uniform = -1;
            CGPathRef outline = NULL;
            NSArray *key = coverageKey(layer,root,frame,coverageScale,&uniform,&outline);
            IPAPlaneBitmap *kept = [planeBitmaps objectForKey:layer];
            if (key && kept && kept->context && [kept->key isEqual:key]) {
                if (outline) CGPathRelease(outline);
                if (!rebuild) continue;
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
            }
        } else {
            if (!rebuild && !needsRaster(layer)) continue;
            if (!pw || !ph || !(context = planeContext(layer,pw,ph))) {
                rendering = NO;
                presentTraceEnd(&trace,!pw || !ph ? IPAPresentTraceInvalidDimensions : IPAPresentTraceAllocationFailed);
                return NO;
            }
            CGContextSaveGState(context);
            CGContextRef previous = bitmap; bitmap = context;
            CGContextTranslateCTM(context,0,ph); CGContextScaleCTM(context,scale,-scale);
            CGContextTranslateCTM(context,-frame.origin.x,-frame.origin.y);
            renderOverlay(layer,root);
            bitmap = previous;
            CGContextRestoreGState(context);
        }
        plane->bitmap = (IPAMetalOverlayBitmap){(uintptr_t)CGBitmapContextGetData(context),(uint32_t)pw,(uint32_t)ph};
    }
    presentTraceEnd(&trace,IPAPresentTraceComplete);
    presentTraceBegin(&trace,IPAPointerTracePlanePublishEnter,IPAPointerTracePlanePublishExit);
    const BOOL success = ipa_present_overlay_layers(textures,planes);
    presentTraceEnd(&trace,success ? IPAPresentTraceAccepted : IPAPresentTraceDeclined);
    if (!success) planesDeclined("drawable texture",nil);
    if (success) {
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

static BOOL softwareBackdrop(CALayer *effect) {
    trackBackdropFilters(effect);
    IPABackdropMatrixDescription matrix;
    const char *reason;
    const int result = ipa_describe_backdrop_matrix(effect.filters, &matrix, &reason);
    if (result < 0) { unsupported(reason); return NO; }
    if (result == 1) return YES;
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
    for (size_t line = 0; line < lines; ++line) {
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
    IPAPixel *pixels = calloc(bw*bh, sizeof(IPAPixel)), *scratch = calloc(bw*bh, sizeof(IPAPixel));
    if (!pixels || !scratch) {
        free(pixels); free(scratch);
        if (matrixMode) unsupported("CABackdropLayer colorMatrix pixel allocation");
        return;
    }
    for (size_t y = 0; y < bh; ++y)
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
    index = 0;
    for (id filter in effect.filters) {
        if (!filterEnabled(filter)) { ++index; continue; }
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
                pixels[i].r = m[0]*p.r + m[1]*p.g + m[2]*p.b + m[3]*p.a;
                pixels[i].g = m[4]*p.r + m[5]*p.g + m[6]*p.b + m[7]*p.a;
                pixels[i].b = m[8]*p.r + m[9]*p.g + m[10]*p.b + m[11]*p.a;
            }
        } else colorFilter(filter, pixels, bw*bh);
        ++index;
    }
    // The coverage of the backdrop: its shape, opacity and the masks and
    // clips of its ancestors, drawn as for an overlay plane.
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
        for (long y = dy0; y < dy1; ++y)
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

// NO when the tree has no backdrop that this path draws; it then keeps
// renderInContext.
static BOOL renderWithBackdrops(CALayer *layer, CALayer *root, CGRect bounds, CGFloat scale) {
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
        if (!(isBackdrop(item) && item.filters.count)) { renderOverlay(item, root); continue; }
        applyBackdrop(item, root, bounds, scale);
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
static void slotTick(CFRunLoopTimerRef timer, void *info) {
    if (rendering || !ipa_slots_tick()) return;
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

static void traceWindows(void);
static void tracePresentExit(int *unused) {
    (void)unused;
    ipa_trace_present(NO);
}
static void present(CFRunLoopObserverRef observer, CFRunLoopActivity activity, void *info) {
    if (!dirty || rendering) return;
    ipa_trace_present(YES);
    int traceScope __attribute__((cleanup(tracePresentExit))) = 0;
    (void)traceScope;
    const uint64_t presentID = ipa_trace_present_id();
    PresentTraceScope frameTrace = {presentID,0}, trace = {presentID,0};
    unsigned frameOutcome = IPAPresentTraceInterrupted;
    presentTraceBegin(&frameTrace,IPAPointerTraceFrameEnter,IPAPointerTraceFrameExit);
    presentTraceBegin(&trace,IPAPointerTraceFramePrepareEnter,IPAPointerTraceFramePrepareExit);
    @try {
    dirty = NO;
    NSArray<UIWindow *> *windows = ipa_visible_windows();
    if (!windows.count) {
        base = nil; cachedPlaneItems = nil; ipa_select_metal_base(nil);
        presentTraceEnd(&trace,IPAPresentTraceNoWindows);
        frameOutcome = IPAPresentTraceNoWindows; return;
    }
    CALayer *metal = nil;
    UIWindow *current = windows.firstObject;
    for (UIWindow *w in windows) {
        metal = visibleMetal(w.layer);
        if (metal) { current = w; break; }
    }
    if (base != current) {
        base = current;
        ipa_pointer_window_committed(current);
    }
    CALayer *root = current.layer;
    // The lowest drawable is the window's picture when it shows over all of
    // the window, as a game's does. A drawable in a part of the window (a
    // video in a list, a map) has the window's other content below and beside
    // it: the window is composed over the display's black, and every
    // drawable is a plane at its place.
    CAMetalLayer *selected = (CAMetalLayer *)metal;
    BOOL screen = NO;
    if (metal && !coversWindow((CAMetalLayer *)metal,root)) {
        CAMetalLayer *display = ipa_screen_base();
        if (display) { selected = display; screen = YES; }
    }
    if (ipa_select_metal_base(selected)) { cachedPlaneItems = nil; overlayDirty = modelDirty = YES; }
    if (screen) ipa_fill_screen_base(selected,CGSizeMake(llround(current.bounds.size.width*current.screen.scale),
                                                         llround(current.bounds.size.height*current.screen.scale)));
    traceWindows();
    // Windows in front of the drawable are part of the overlay.
    NSArray<UIWindow *> *front = [windows subarrayWithRange:NSMakeRange([windows indexOfObject:current] + 1, windows.count - [windows indexOfObject:current] - 1)];
    NSMutableArray *layers = metal ? (screen ? [NSMutableArray arrayWithObject:root] : [layersAbove(metal,root) mutableCopy]) : nil;
    const NSUInteger inside = layers.count;
    for (UIWindow *w in front) if (w.alpha > 0) [layers addObject:w.layer];
    if (metal && !layers.count) {
        cachedPlaneItems = nil;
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
    if (direct && !ipa_can_present_overlay_texture(direct)) direct = nil;
    if (direct) for (CALayer *layer in layers) if (hasBackdrop(layer)) { direct = nil; break; }
    presentTraceEnd(&trace,IPAPresentTraceComplete);
    if (direct && direct == cachedOverlayDrawable && !modelDirty) {
        presentTraceBegin(&trace,IPAPointerTraceDirectPublishEnter,IPAPointerTraceDirectPublishExit);
        const BOOL accepted = ipa_present_overlay_texture(direct,NULL);
        presentTraceEnd(&trace,accepted ? IPAPresentTraceAccepted : IPAPresentTraceDeclined);
        if (accepted) { frameOutcome = IPAPresentTraceDirectAccepted; return; }
    }
    if (metal && root.bounds.size.width > 0) targetScale = selected.drawableSize.width / root.bounds.size.width;
    if (!direct && metal && selected.device && presentOverlayPlanes(layers,root,presentID)) {
        frameOutcome = IPAPresentTracePlanesAccepted; return;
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
    CGContextClearRect(bitmap, CGRectMake(0, 0, w, h));
    CGContextSaveGState(bitmap);
    CGContextTranslateCTM(bitmap, 0, h);
    CGContextScaleCTM(bitmap, scale, -scale);
    CGContextTranslateCTM(bitmap, -bounds.origin.x, -bounds.origin.y);
    if (metal) {
        for (NSUInteger i = 0; i < inside; ++i) {
            if (direct && (i == directIndex || emptyLayerTree(layers[i]))) continue;
            renderOverlay(layers[i],root);
        }
    } else if (visibleExternal(root)) renderTree(root);
    else if (!renderWithBackdrops(root,root,bounds,scale)) [root renderInContext:bitmap];
    for (UIWindow *w in front)
        if ((!direct || !emptyLayerTree(w.layer)) && (metal || !renderWithBackdrops(w.layer,root,bounds,scale))) renderWindow(w,current);
    CGContextRestoreGState(bitmap);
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
        // Ordinary returns set an explicit result. Exceptions retain the
        // Interrupted result, close any active range, and keep propagating.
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
    for (id filter in layer.filters) [filters appendFormat:@" [%@%s]", [filter valueForKey:@"type"], filterEnabled(filter) ? "" : " off"];
    for (NSString *key in layer.animationKeys) {
        CAAnimation *animation = [layer animationForKey:key];
        [filters appendFormat:@" {%@ %@%s%@}", key, NSStringFromClass(animation.class), animation.removedOnCompletion ? "" : " kept", animation.fillMode];
    }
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
    static CFTimeInterval last;
    const CFTimeInterval now = CACurrentMediaTime();
    if (!enabled || now - last < 2) return;
    last = now;
    for (UIWindow *window in ipa_visible_windows()) {
        fprintf(stderr, "[layers] window %s level=%.0f alpha=%.2f key=%d controller=%s%s\n", class_getName(window.class),
                (double)window.windowLevel, window.alpha, window.isKeyWindow,
                window.rootViewController ? object_getClassName(window.rootViewController) : "none", window == base ? " base" : "");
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
        Method draw = class_getInstanceMethod(objc_lookUpClass("UIView"),@selector(drawViewHierarchyInRect:afterScreenUpdates:));
        currentGraphicsContext = dlsym(RTLD_DEFAULT,"UIGraphicsGetCurrentContext");
        if (draw && currentGraphicsContext) originalHierarchyDrawing = method_setImplementation(draw,(IMP)drawHierarchy);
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
        observeFilterParameters();
        NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
        [center addObserverForName:@"UIWindowDidBecomeVisibleNotification" object:nil queue:nil
            usingBlock:^(NSNotification *note) {
                if (![NSThread isMainThread]) { unsupported("UIWindow visibility off main thread"); return; }
                static NSInteger count;
                objc_setAssociatedObject(note.object, &shown, @(++count), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
                ipa_observe_pointer();
                dirty = YES;
                present(NULL, 0, NULL);
            }];
        for (NSString *name in @[@"UIWindowDidBecomeHiddenNotification", @"UIWindowDidBecomeKeyNotification"]) // the front window changes
            [center addObserverForName:name object:nil queue:nil usingBlock:^(NSNotification *note) { dirty = YES; }];
        CFRunLoopObserverRef obs = CFRunLoopObserverCreate(NULL, kCFRunLoopBeforeWaiting | kCFRunLoopExit,
                                                            true, INT_MAX, present, NULL);
        CFRunLoopAddObserver(CFRunLoopGetMain(), obs, kCFRunLoopCommonModes);
        CFRelease(obs);
    });
}

static id remoteContextWithOptions(id self, SEL cmd, NSDictionary *options) {
    id context = ((id (*)(id, SEL, NSDictionary *))g_local_context)(self, sel_registerName("localContextWithOptions:"), options);
    if (context && [NSThread isMainThread] && ipa_bridge(5, 0, 0, 0)) observeWindows();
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
    method_setImplementation(remote, (IMP)remoteContextWithOptions);
}
