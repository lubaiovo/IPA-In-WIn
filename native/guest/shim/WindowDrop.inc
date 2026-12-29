// Windows is the external drag source. In 21D61, the destination's
// -connect (UIKitCore 0x18a81a698) expects an existing system drag ID and
// a druid connection. Supply that side of the session locally. UIKit's
// _UIDropSessionImpl (0x18a80c798), _UIDropItem and UIDropInteraction
// still own the public API, operation validation and provider switch.
extern NSArray<UIWindow *> *ipa_visible_windows(void);
extern UIWindow *ipa_base_window(void);

@interface NSObject (IPAExternalDrop)
- (id)initWithSessionDestination:(id)destination;
- (BOOL)_canHandleDragEvent:(id)event;
- (void)_dragDestinationGestureStateChanged:(id)gesture;
- (void)_sendSessionDidEnd:(id)destination;
- (void)_setVisibleDropItemSize:(CGSize)size;
@end

@protocol IPAPotentialDrop
- (BOOL)forbidden;
- (NSUInteger)operation;
@end

static uint64_t dropCall(uint64_t operation, IPADropCall call) {
    return ipa_bridge(IPAPointerEnabled, IPA_DROP_TAG, operation, (uintptr_t)&call);
}

@interface IPADroppedFiles : NSObject
@property(nonatomic) uint64_t session;
@property(nonatomic, strong) NSData *records;
@property(nonatomic, strong) dispatch_queue_t queue;
@end

@implementation IPADroppedFiles
- (void)dealloc {
    if (_session) dropCall(IPADropRelease, (IPADropCall){_session});
}
@end

static NSString *entryName(const IPADropEntry *entry) {
    return [[NSString alloc] initWithBytes:entry + 1 length:entry->nameBytes encoding:NSUTF8StringEncoding];
}
static const IPADropEntry *nextEntry(const IPADropEntry *entry) {
    return (const IPADropEntry *)((const char *)(entry + 1) + ((entry->nameBytes + 7u) & ~7u));
}

// Called once on demand per top-level provider, on the transfer's serial
// queue. No file bytes are fetched while hovering. Keep the import until
// the last provider using it goes away, just as for a photo picker.
static IPAChosenFile *copyDropped(IPADroppedFiles *batch, uint32_t root, NSProgress *progress) {
    IPAFileRequest *request = [IPAFileRequest new];
    request->drop = batch.session;
    request->dropProgress = progress;
    const IPADropEvent *event = batch.records.bytes;
    const IPADropEntry *entry = (const IPADropEntry *)(event + 1);
    NSMutableDictionary *directories = [NSMutableDictionary dictionary];
    IPAChosenFile *file = [IPAChosenFile new];
    NSMutableData *block = [[NSMutableData alloc] initWithLength:blockSize];
    for (uint32_t i = 0; i < event->count; ++i, entry = nextEntry(entry)) @autoreleasepool {
        NSURL *parent = directories[@(entry->parent)];
        if (i != root && !parent) continue;
        if (progress.cancelled) return nil;
        NSString *name = entryName(entry);
        BOOL folder = entry->kind == IPADropFolder;
        NSURL *url = parent ? [parent URLByAppendingPathComponent:name isDirectory:folder] : placeFor(name, NO);
        if (!url) return nil;
        if (i == root) file->url = url;
        if (folder) {
            if (![NSFileManager.defaultManager createDirectoryAtURL:url withIntermediateDirectories:NO attributes:nil error:NULL])
                return nil;
            directories[@(i + 1)] = url;
        } else if (!receiveAt(request, i, url, entry->modified, block.mutableBytes)) return nil;
        if (i == root && !folder) break;
    }
    return file;
}

static NSError *dropError(void) {
    return [NSError errorWithDomain:NSCocoaErrorDomain code:NSFileReadUnknownError userInfo:nil];
}

static NSItemProvider *fileProvider(const IPADropEntry *entry, uint32_t index, IPADroppedFiles *batch) {
    NSString *name = entryName(entry);
    NSString *ext = batch ? name.pathExtension : name.length ? [name substringFromIndex:1] : @"";
    UTType *type = ext.length ? [(Class<IPATypes>)CLASS(UTType) typeWithFilenameExtension:ext] : nil;
    NSString *identifier = entry->kind == IPADropFolder ? @"public.folder" : type.identifier ?: @"public.data";
    NSItemProvider *provider = [NSItemProvider new];
    if (batch) provider.suggestedName = name;
    provider.preferredPresentationStyle = UIPreferredPresentationStyleAttachment;
    __block IPAChosenFile *file;
    __block BOOL tried = NO;
    [provider registerFileRepresentationForTypeIdentifier:identifier fileOptions:0 visibility:NSItemProviderRepresentationVisibilityAll
        loadHandler:^NSProgress *(void (^done)(NSURL *, BOOL, NSError *)) {
            if (!batch) { done(nil, NO, dropError()); return nil; }
            NSProgress *progress = [NSProgress discreteProgressWithTotalUnitCount:1];
            dispatch_async(batch.queue, ^{
                if (!tried) {
                    file = copyDropped(batch, index, progress);
                    tried = file || !progress.cancelled; // whoever asks next has not cancelled anything
                }
                progress.completedUnitCount = 1;
                done(file ? file->url : nil, NO, file ? nil : dropError());
            });
            return progress;
        }];
    return provider;
}

static NSArray *dropProviders(NSData *records) {
    const IPADropEvent *event = records.bytes;
    const IPADropEntry *entry = (const IPADropEntry *)(event + 1);
    IPADroppedFiles *batch = nil;
    if (event->phase == IPADropPerform) {
        batch = [IPADroppedFiles new];
        batch.session = event->session;
        batch.records = records;
        batch.queue = dispatch_queue_create("ipa.drop", DISPATCH_QUEUE_SERIAL);
    }
    NSMutableArray *providers = [NSMutableArray array];
    NSItemProvider *shared = nil;
    for (uint32_t i = 0; i < event->count; ++i, entry = nextEntry(entry)) {
        if (entry->parent) continue;
        if (entry->kind == IPADropFile || entry->kind == IPADropFolder) {
            [providers addObject:fileProvider(entry, i, batch)];
            continue;
        }
        if (!shared) {
            shared = [NSItemProvider new];
            [providers addObject:shared];
        }
        NSString *identifier = entry->kind == IPADropPNG ? @"public.png" :
                               entry->kind == IPADropBMP ? @"com.microsoft.bmp" :
                               entry->kind == IPADropHTML ? @"public.html" :
                               entry->kind == IPADropURL ? @"public.url" : @"public.utf8-plain-text";
        NSMutableData *data = nil;
        if (batch) {
            data = [NSMutableData dataWithLength:entry->size];
            for (uint64_t at = 0; at < entry->size;) {
                IPADropCall call = {event->session, (uintptr_t)data.mutableBytes + at, MIN(blockSize, entry->size - at), i, at};
                int64_t got = (int64_t)dropCall(IPADropRead, call);
                if (got <= 0) return nil;
                at += got;
            }
        }
        [shared registerDataRepresentationForTypeIdentifier:identifier visibility:NSItemProviderRepresentationVisibilityAll
            loadHandler:^NSProgress *(void (^done)(NSData *, NSError *)) {
                done(data, data ? nil : dropError());
                return nil;
            }];
    }
    return providers;
}

@interface IPAExternalDestination : NSObject
@property(nonatomic) IPADropEvent event;
@property(nonatomic) NSInteger state;
@property(nonatomic) NSInteger progressIndicatorStyle;
@property(nonatomic) BOOL accepts;
@property(nonatomic, weak) id<UIDropSession> dropSession;
@property(nonatomic, strong) NSArray *internalItems, *preDropItemProviders, *dropItemProviders;
@property(nonatomic, strong) NSMutableOrderedSet *entered;
@property(nonatomic, strong) NSProgress *progress;
@property(nonatomic, strong) UIDropInteraction *target;
@end

@implementation IPAExternalDestination
- (id)sessionDestination { return self; }
- (id)_sessionDestination { return self; }
- (id)_dropSession { return _dropSession; }
- (id)inAppSessionSource { return nil; }
- (BOOL)drivenByPointer { return YES; }
- (BOOL)isAccessibilitySession { return NO; }
- (uint32_t)sessionIdentifier { return (uint32_t)_event.session; }
- (NSUInteger)sourceDataOwner { return 0; }
- (NSUInteger)sourceOperationMask { return 1; } // 0x18a7f85d8: copy=1, move=16
- (NSUInteger)outsideAppSourceOperationMask { return 1; }
- (NSUInteger)draggingSourceOperationMask { return 1; }
- (void)enteredDestination:(id)target { [_entered addObject:target]; }
- (void)takePotentialDrop:(id<IPAPotentialDrop>)proposal {
    _accepts = [proposal operation] == 1 && ![proposal forbidden];
}
- (CGPoint)draggingLocationInCoordinateSpace:(id<UICoordinateSpace>)space {
    UIWindow *base = ipa_base_window();
    CGRect b = base.bounds;
    CGPoint p = CGPointMake(b.origin.x + _event.x * b.size.width, b.origin.y + _event.y * b.size.height);
    return [base convertPoint:p toCoordinateSpace:space];
}
- (CGPoint)previewCenterForVisibleItem:(id)item inCoordinateSpace:(id<UICoordinateSpace>)space {
    return [self draggingLocationInCoordinateSpace:space];
}
- (void)requestVisibleItems:(void (^)(NSArray *))reply { reply(@[]); }

// 0x18a7f86c0 installs the drop providers, calls performDrop and removes
// them. 0x18a7f8954 concludes after the set-down animation.
- (void)requestDropOnOwner:(id)owner withOperation:(NSUInteger)operation perform:(void (^)(void))perform
                completion:(void (^)(void))completion {
    // The interaction passes the operation of its last proposal (0x18a7f83f8), which takePotentialDrop accepts only as
    // a copy, and finishDrop ends an accepted session only. Whatever else comes must not stay open: 0x18a7f8954.
    if (operation != 1) { completion(); return; }
    UIDropInteraction *target = _target;
    id<UIDropSession> session = _dropSession;
    perform();
    UIDragItem *item = session.items.firstObject;
    UIWindow *window = target.view.window;
    if (!item || !window) { completion(); return; }
    id<UIDropInteractionDelegate> delegate = target.delegate;
    UIImage *symbol = [CLASS(UIImage) systemImageNamed:@"doc.fill"];
    UIImageView *icon = [[CLASS(UIImageView) alloc] initWithImage:symbol];
    icon.frame = CGRectMake(0, 0, 28, 34);
    icon.center = [session locationInView:window];
    icon.userInteractionEnabled = NO;
    [window addSubview:icon];
    UITargetedDragPreview *preview = [[CLASS(UITargetedDragPreview) alloc] initWithView:icon];
    if ([delegate respondsToSelector:@selector(dropInteraction:previewForDroppingItem:withDefault:)])
        preview = [delegate dropInteraction:target previewForDroppingItem:item withDefault:preview];
    CGPoint end = preview ? [preview.target.container convertPoint:preview.target.center toView:window] : icon.center;
    UIView *moving = preview && preview.view != icon ? [preview.view snapshotViewAfterScreenUpdates:NO] : nil;
    if (moving) {
        moving.userInteractionEnabled = NO;
        moving.center = icon.center;
        [window addSubview:moving];
        [icon removeFromSuperview];
    } else moving = icon;
    UIViewPropertyAnimator *animator = [[CLASS(UIViewPropertyAnimator) alloc] initWithDuration:0.22
        curve:UIViewAnimationCurveEaseOut animations:^{
            moving.center = end;
            moving.transform = preview ? preview.target.transform : CGAffineTransformMakeScale(0.5, 0.5);
            moving.alpha = 0;
        }];
    if ([delegate respondsToSelector:@selector(dropInteraction:item:willAnimateDropWithAnimator:)])
        [delegate dropInteraction:target item:item willAnimateDropWithAnimator:(id)animator];
    [animator addCompletion:^(UIViewAnimatingPosition position) {
        [moving removeFromSuperview];
        completion();
    }];
    [animator startAnimation];
}
@end

// Only one OLE drag at a time. The session retains its destination, so
// keep the reverse link weak. UIKit's entered map is drained even for
// interactions that already saw an exit when crossing into another view.
static id<UIDropSession> currentDrop;
static IPAExternalDestination *destination;

static void finishDrop(BOOL perform) {
    IPAExternalDestination *d = destination;
    d.state = perform ? UIGestureRecognizerStateEnded : UIGestureRecognizerStateCancelled;
    [d.target _dragDestinationGestureStateChanged:d];
    for (UIDropInteraction *target in d.entered) [target _sendSessionDidEnd:d];
    d.target = nil;
    d.entered = nil;
    d.dropItemProviders = nil;
    currentDrop = nil;
    destination = nil;
}

static UIDropInteraction *hitDrop(IPAExternalDestination *d) {
    UIView *hit = nil;
    for (UIWindow *window in ipa_visible_windows().reverseObjectEnumerator) {
        hit = [window hitTest:[d draggingLocationInCoordinateSpace:window] withEvent:nil];
        if (hit) break;
    }
    for (UIView *view = hit; view; view = view.superview)
        for (id interaction in view.interactions.reverseObjectEnumerator)
            if ([interaction isKindOfClass:CLASS(UIDropInteraction)] &&
                (interaction == d.target || [interaction _canHandleDragEvent:d])) return interaction;
    return nil;
}

#include "WindowDrag.inc"

static void handleDrop(NSData *records) {
    const IPADropEvent *event = records.bytes;
    if (event->phase == IPADragEnded) {
        if (outgoing.token == event->session) dragEnded(event->count != 0);
        return;
    }
    if (event->phase == IPADropLeave) {
        if (destination.event.session == event->session) finishDrop(NO);
        return;
    }
    if (event->phase == IPADropPerform) {
        if (destination.event.session != event->session) { // another drag has begun since
            dropCall(IPADropRelease, (IPADropCall){event->session});
            return;
        }
        NSArray *providers = dropProviders(records);
        destination.dropItemProviders = providers;
        finishDrop(destination.accepts && destination.target.view.window && providers.count == destination.internalItems.count);
        return;
    }
    if (destination.event.session != event->session) {
        if (destination) finishDrop(NO);
        destination = [IPAExternalDestination new];
        destination.event = *event;
        destination.entered = [NSMutableOrderedSet orderedSet];
        destination.progress = [NSProgress discreteProgressWithTotalUnitCount:0];
        destination.preDropItemProviders = dropProviders(records);
        NSMutableArray *items = [NSMutableArray array];
        for (NSItemProvider *provider in destination.preDropItemProviders) {
            UIDragItem *item = [[CLASS(_UIDropItem) alloc] initWithItemProvider:provider];
            [item _setVisibleDropItemSize:CGSizeMake(28, 34)];
            [items addObject:item];
        }
        destination.internalItems = items;
        currentDrop = [[CLASS(_UIDropSessionImpl) alloc] initWithSessionDestination:destination];
        destination.dropSession = currentDrop;
    }
    destination.event = *event;
    UIDropInteraction *target = hitDrop(destination);
    BOOL entering = target != destination.target;
    if (entering && destination.target) {
        destination.state = UIGestureRecognizerStateCancelled;
        [destination.target _dragDestinationGestureStateChanged:destination];
    }
    destination.target = target;
    destination.accepts = NO;
    destination.state = entering ? UIGestureRecognizerStateBegan : UIGestureRecognizerStateChanged;
    [target _dragDestinationGestureStateChanged:destination];
    dropCall(IPADropReply, (IPADropCall){event->session, 0, destination.accepts, event->sequence});
}

static void receiveDrop(CFMachPortRef port, void *message, CFIndex size, void *info) {
    static BOOL draining;
    if (draining) return;
    draining = YES;
    for (;;) @autoreleasepool {
        NSMutableData *data = [NSMutableData dataWithLength:4096];
        uint64_t count;
        for (;;) {
            count = dropCall(IPADropNext, (IPADropCall){0, (uintptr_t)data.mutableBytes, data.length});
            if (count <= data.length) break;
            data.length = count;
        }
        if (!count) break;
        data.length = count;
        handleDrop(data);
    }
    draining = NO;
}

void ipa_observe_drop(void) {
    // The 21D61 data-owner check only asks its destination for
    // sourceDataOwner (0x18a81caac). Keep UIKit's policy implementation.
    SEL policy = sel_registerName("actualDragOperationForProposedDragOperation:destinationDataOwner:forbidden:");
    Method method = class_getInstanceMethod(CLASS(_UIInternalDraggingSessionDestination), policy);
    if (!method || !CLASS(_UIDropItem) || !CLASS(_UIDropSessionImpl) ||
        !class_getInstanceMethod(CLASS(UIDropInteraction), @selector(_dragDestinationGestureStateChanged:))) return;
    class_addMethod(IPAExternalDestination.class, policy, method_getImplementation(method), method_getTypeEncoding(method));
    CFMachPortContext context = {0};
    CFMachPortRef port = CFMachPortCreate(NULL, receiveDrop, &context, NULL);
    CFRunLoopSourceRef source = port ? CFMachPortCreateRunLoopSource(NULL, port, 0) : NULL;
    if (source && ipa_bridge(IPAPointerEnabled, IPA_DROP_TAG, IPADropSubscribe, CFMachPortGetPort(port)) == IPA_DROP_TAG) {
        CFRunLoopAddSource(CFRunLoopGetMain(), source, kCFRunLoopCommonModes);
        Method start = class_getInstanceMethod(CLASS(_UIDruidSourceConnection),
            sel_registerName("beginDragWithConfiguration:completion:"));
        if (start && !strcmp(method_getTypeEncoding(start), "v32@0:8@16@?24")) {
            beginExternal = (void (*)(id, SEL, id, IPADragReply))method_getImplementation(start);
            method_setImplementation(start, (IMP)tryExternal);
        }
    }
    if (source) CFRelease(source);
    if (port) CFRelease(port);
}
