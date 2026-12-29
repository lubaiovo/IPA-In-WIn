// Choosing pictures, videos and files. On a device an extension of the system shows these screens from a process of its
// own, over the photo library or the file providers. This device has neither, so the PC provides that service: the App
// presents a picker, a file dialog of Windows opens, and what the user chooses goes to the App the way the answer of the
// extension does. Each class is taken over where it connects to its extension; everything before and after is Apple's.
//
// 21D61:
// - PHPickerViewController (PhotosUI) looks for com.apple.mobileslideshow.photospicker in -_setup: (0x1fa7f7b98) and
//   gives what it found, or nil, to -_setupExtension:error:completionHandler: (0x1fa7f77a4). The view controller of the
//   extension becomes its child (-_addOrReplaceChildViewController: 0x1fa7f6204), and the item providers that the
//   extension returns go to -_finishPickingWithItemProviders: (0x1fa7f6718), an empty array when the user cancelled.
// - UIImagePickerController (UIKitCore) makes its first view controller in -_createInitialControllerWithCompletion:
//   (0x18a6c62b0): the camera in the App, or for the two photo sources an empty placeholder and then the extension
//   com.apple.mobileslideshow.photo-picker. The block takes the view controller and whether it is that placeholder. The
//   extension answers with -didSelectMediaWithInfoDictionary: (0x18a6c7e50), -didSelectMultipleMediaItemsWithInfo-
//   Dictionaries: (0x18a6c7f68) or -cancelPhotoPicker (0x18a6c7498).
// - UIDocumentPickerViewController shows a UIDocumentBrowserViewController (DocumentManager), which loads the extension
//   and embeds its view controller in -_embedDocumentBrowserViewController (0x1f67d2ef8). Its answer ends in -documentBrowser:didPickDocument-
//   URLs: of the delegate (0x1f67da3d4), or in -_documentPickerWasCancelled (0x1f67da404).
// The file inputs of web pages (WebKit WKFileUploadPanel 0x19d0ec1d0, 0x19d0ea480) use the same classes.
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <os/lock.h>
#include <stdatomic.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#include "picker_bridge.h"
#include "drop_bridge.h"
#include "pointer_bridge.h"

extern uint64_t ipa_bridge(uint64_t, uint64_t, uint64_t, uint64_t);

// IPAShim is loaded into every process and does not link UIKit: classes are looked up.
#define CLASS(name) ((Class)objc_lookUpClass(#name))

@protocol IPATypes // UTType
+ (id)typeWithIdentifier:(NSString *)identifier;
+ (id)typeWithFilenameExtension:(NSString *)extension;
+ (void)_enumerateAllDeclaredTypesUsingBlock:(void (^)(UTType *type, BOOL *stop))block;
@end

@interface NSObject (IPAPicker)
- (void)_addOrReplaceChildViewController:(UIViewController *)controller;
- (void)_pickerDidFinishPicking:(NSArray<NSItemProvider *> *)providers;
- (void)setUserInfo:(NSDictionary *)info; // NSItemProvider
- (id)_puPickerFilter;
- (NSUInteger)generatedPossibleAssetTypes;
- (void)_handleEndingPhotoPickerPresentationDelay;
- (BOOL)_allowsMultipleSelection;
- (void)cancelPhotoPicker;
- (void)didSelectMediaWithInfoDictionary:(NSDictionary *)info;
- (void)didSelectMultipleMediaItemsWithInfoDictionaries:(NSArray<NSDictionary *> *)infos;
- (void)_embedViewController:(UIViewController *)controller;
- (void)_documentPickerWasCancelled;
- (void)documentBrowser:(id)browser didPickDocumentURLs:(NSArray<NSURL *> *)urls;
// DOCConfiguration
- (BOOL)isPickerUI;
- (BOOL)forSavingDocuments;
- (NSInteger)interactionMode;
- (NSArray<NSString *> *)documentContentTypes;
- (NSArray *)urls;
@end

static void unsupported(const char *name) { ipa_bridge(2, (uintptr_t)name, 0, 0); }

// --- A request to the PC ------------------------------------------------------------------------------------------
@interface IPAChosenFile : NSObject {
@public
    NSURL *url;
    BOOL kept; // else the file goes away with the last reference
}
@end
@implementation IPAChosenFile
- (void)dealloc {
    if (!kept && url) [NSFileManager.defaultManager removeItemAtURL:url.URLByDeletingLastPathComponent error:NULL];
}
@end

@interface IPAFileRequest : NSObject {
@public
    uint32_t kind, content, limit;
    uint64_t number; // on the PC
    uint64_t drop; // nonzero only for an external drop
    NSProgress *dropProgress;
    NSArray<NSString *> *text;
    NSArray<NSURL *> *sources; // to save
    BOOL moves;                // these leave the App
    BOOL inPlace;              // the App wants the files themselves, not copies
    BOOL transferring;         // main thread, set once when the answer is ready
    void (^answer)(NSArray<IPAChosenFile *> *files); // on the main thread; nil when the user cancelled
    void (^replaced)(void);                          // instead of the answer: another picker asks now
    atomic_bool ended;
}
@end
@implementation IPAFileRequest
@end

static IPAFileRequest *open_; // main thread
static mach_port_t answerPort;

static void finish(IPAFileRequest *request, NSArray<IPAChosenFile *> *files) {
    if (open_ != request) return; // the App took its picker away
    open_ = nil;
    const BOOL saved = ipa_bridge(IPAPickEnd, files.count != 0, request->number, 0);
    if (request->kind == IPAPickSave) {
        if (!saved) files = nil;
        // What the App moves leaves it once it is at its new place, and not before.
        if (files.count && request->moves)
            for (NSURL *source in request->sources) [NSFileManager.defaultManager removeItemAtURL:source error:NULL];
    }
    void (^answer)(NSArray *) = request->answer;
    request->answer = nil;
    if (answer) answer(files.count ? files : nil);
}

static void withdraw(IPAFileRequest *request) {
    if (!request || open_ != request) return;
    atomic_store(&request->ended, true);
    open_ = nil;
    ipa_bridge(IPAPickEnd, 0, request->number, 0);
}

// An import on a device goes to tmp/<bundle>-Inbox. What an App opens in place is a file outside of it, which it may change
// and come back to: those have a folder of their own, where they stay.
static NSURL *placeOf(BOOL inPlace) {
    NSString *folder = [NSString stringWithFormat:@"%@-%s", NSBundle.mainBundle.bundleIdentifier ?: @"App", inPlace ? "Opened" : "Inbox"];
    return [[NSURL fileURLWithPath:NSTemporaryDirectory() isDirectory:YES] URLByAppendingPathComponent:folder isDirectory:YES];
}

// A folder of its own for each file: they keep their names.
static NSURL *placeFor(NSString *name, BOOL inPlace) {
    NSURL *url = [placeOf(inPlace) URLByAppendingPathComponent:NSUUID.UUID.UUIDString isDirectory:YES];
    if (![NSFileManager.defaultManager createDirectoryAtURL:url withIntermediateDirectories:YES attributes:nil error:NULL]) return nil;
    return [url URLByAppendingPathComponent:name isDirectory:NO];
}

// A device empties tmp from time to time. Here the disk of the PC would fill with every video that was ever chosen.
static void removeOldImports(void) {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        NSFileManager *manager = NSFileManager.defaultManager;
        for (NSURL *folder in [manager contentsOfDirectoryAtURL:placeOf(NO) includingPropertiesForKeys:@[NSURLContentModificationDateKey] options:0 error:NULL]) {
            NSDate *made = nil;
            [folder getResourceValue:&made forKey:NSURLContentModificationDateKey error:NULL];
            if ([[NSUUID alloc] initWithUUIDString:folder.lastPathComponent] && made && made.timeIntervalSinceNow < -3 * 86400.0)
                [manager removeItemAtURL:folder error:NULL];
        }
    });
}

enum { blockSize = 1 << 20 };

// Block by block: neither side holds a file.
static BOOL transfer(IPAFileRequest *request, uint32_t number, int file, BOOL save, void *bytes) {
    for (uint64_t done = 0;;) {
        if (atomic_load(&request->ended) || (request->drop && request->dropProgress.cancelled)) return NO;
        IPAPickBlock block = {(uint32_t)request->number, number, (uintptr_t)bytes, blockSize};
        if (save) {
            const ssize_t size = read(file, bytes, blockSize);
            if (size < 0) return NO;
            block.size = (uint64_t)size;
        }
        IPADropCall call = {request->drop, block.bytes, block.size, number, done};
        const int64_t size = request->drop ?
            (int64_t)ipa_bridge(IPAPointerEnabled, IPA_DROP_TAG, IPADropRead, (uintptr_t)&call) :
            (int64_t)ipa_bridge(IPAPickBytes, (uintptr_t)&block, sizeof block, 0);
        if (size < 0) return NO;
        if (!size) return YES;
        done += (uint64_t)size;
        for (int64_t at = 0; !save && at < size;) {
            const ssize_t put = write(file, (const char *)bytes + at, (size_t)(size - at));
            if (put <= 0) return NO;
            at += put;
        }
    }
}

static BOOL receiveAt(IPAFileRequest *request, uint32_t number, NSURL *url, int64_t modified, void *bytes) {
    const int to = open(url.fileSystemRepresentation, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (to < 0) return NO;
    const BOOL whole = transfer(request, number, to, NO, bytes);
    const struct timeval times[2] = {{modified, 0}, {modified, 0}};
    if (whole) futimes(to, times);
    close(to);
    return whole;
}

static IPAChosenFile *receive(IPAFileRequest *request, uint32_t number, NSString *name, int64_t modified, void *bytes) {
    IPAChosenFile *file = [IPAChosenFile new];
    file->url = placeFor(name, request->inPlace);
    return file->url && receiveAt(request, number, file->url, modified, bytes) ? file : nil;
}

#include "WindowDrop.inc"

// The App gets the URL of what it exported at its new place, which it cannot reach on the PC: here a file with that name.
static IPAChosenFile *deliver(IPAFileRequest *request, uint32_t number, NSString *name, void *bytes) {
    NSURL *source = request->sources[number];
    const BOOL scoped = [source startAccessingSecurityScopedResource];
    IPAChosenFile *file = [IPAChosenFile new];
    const int from = open(source.fileSystemRepresentation, O_RDONLY | O_CLOEXEC);
    BOOL whole = from >= 0 && transfer(request, number, from, YES, bytes);
    if (from >= 0) close(from);
    if (whole) {
        file->url = placeFor(name, NO);
        whole = file->url && [NSFileManager.defaultManager copyItemAtURL:source toURL:file->url error:NULL];
    }
    if (scoped) [source stopAccessingSecurityScopedResource];
    return whole ? file : nil;
}

static void answered(CFMachPortRef port, void *message, CFIndex size, void *info) {
    IPAFileRequest *request = open_;
    // All requests share this port. A wake left by a withdrawn dialog can
    // already see the next answer. Two transfers would share file offsets.
    if (!request || request->transferring) return;
    NSMutableData *records = [NSMutableData data];
    uint64_t bytes;
    while ((bytes = ipa_bridge(IPAPickAnswer, (uintptr_t)records.mutableBytes, records.length, request->number)) != IPAPickWaiting && bytes > records.length)
        records.length = bytes;
    if (bytes == IPAPickWaiting) return;
    if (!bytes) { finish(request, nil); return; }
    request->transferring = YES;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        void *block = malloc(blockSize);
        NSMutableArray *files = [NSMutableArray array];
        uint32_t number = 0;
        BOOL whole = block != NULL;
        for (uint64_t at = 0; whole && at + sizeof(IPAPickFile) <= bytes; ++number) {
            IPAPickFile record;
            memcpy(&record, (const char *)records.bytes + at, sizeof record);
            at += sizeof record;
            NSString *name = [[NSString alloc] initWithBytes:(const char *)records.bytes + at length:record.name_bytes encoding:NSUTF8StringEncoding];
            at += (record.name_bytes + 7ull) & ~7ull;
            @autoreleasepool {
                IPAChosenFile *file = nil;
                if (request->kind == IPAPickFolder && [name hasPrefix:@IPA_SCOPE_PREFIX]) {
                    file = [IPAChosenFile new];
                    file->kept = YES; // outside tmp, even when the picker is withdrawn
                    file->url = [NSURL fileURLWithPath:name isDirectory:YES];
                } else if (name.length && request->kind != IPAPickFolder) {
                    file = request->kind == IPAPickSave ? deliver(request, number, name, block)
                                                       : receive(request, number, name, record.modified, block);
                }
                if (file) [files addObject:file];
                else if (request->kind == IPAPickSave) whole = NO; // all of them or none
            }
        }
        free(block);
        dispatch_async(dispatch_get_main_queue(), ^{
            finish(request, whole ? files : nil);
        });
    });
}

static void begin(IPAFileRequest *request) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        CFMachPortContext context = {0};
        CFMachPortRef port = CFMachPortCreate(NULL, answered, &context, NULL);
        CFRunLoopSourceRef source = port ? CFMachPortCreateRunLoopSource(NULL, port, 0) : NULL;
        if (!source) { unsupported("file picker Mach source"); return; }
        CFRunLoopAddSource(CFRunLoopGetMain(), source, kCFRunLoopCommonModes);
        answerPort = CFMachPortGetPort(port);
        CFRelease(source); // the port stays for the life of the App
        removeOldImports();
    });
    NSMutableData *text = [NSMutableData data];
    for (NSString *item in request->text) {
        const char *bytes = item.UTF8String;
        if (bytes) [text appendBytes:bytes length:strlen(bytes) + 1];
    }
    const IPAPickRequest message = {request->kind, request->content, request->limit, (uint32_t)text.length, (uintptr_t)text.bytes};
    if (open_) { // its picker is no longer the one in front
        void (^replaced)(void) = open_->replaced;
        withdraw(open_);
        if (replaced) replaced();
    }
    open_ = request;
    request->number = ipa_bridge(IPAPickBegin, (uintptr_t)&message, sizeof message, answerPort);
    if (!request->number) {
        open_ = nil;
        dispatch_async(dispatch_get_main_queue(), ^{ if (request->answer) request->answer(nil); });
    }
}

static IPAFileRequest *refuse(NSString *what) {
    IPAFileRequest *request = [IPAFileRequest new];
    request->kind = IPAPickUnsupported;
    request->text = @[what];
    return request;
}

// --- What may be chosen --------------------------------------------------------------------------------------------
static UTType *typeNamed(id type) {
    return [type isKindOfClass:NSString.class] ? [(Class<IPATypes>)CLASS(UTType) typeWithIdentifier:type] : type;
}

static void addExtensions(NSMutableOrderedSet<NSString *> *extensions, UTType *type) {
    for (NSString *extension in type.tags[@"public.filename-extension"]) [extensions addObject:extension.lowercaseString];
}

// Info.plist takes one string or an array of them.
static NSArray<NSString *> *strings(id value) {
    NSMutableArray *found = [NSMutableArray array];
    for (id item in [value isKindOfClass:NSArray.class] ? value : value ? @[value] : @[])
        if ([item isKindOfClass:NSString.class]) [found addObject:item];
    return found;
}

// The types that the App declares itself, which the type database need not know. NO: one that is a folder.
static BOOL addDeclared(NSMutableOrderedSet<NSString *> *extensions, NSString *identifier) {
    for (NSString *key in @[@"UTImportedTypeDeclarations", @"UTExportedTypeDeclarations"]) {
        NSArray *declarations = [NSBundle.mainBundle objectForInfoDictionaryKey:key];
        for (NSDictionary *type in [declarations isKindOfClass:NSArray.class] ? declarations : @[]) {
            if (![type isKindOfClass:NSDictionary.class] || ![identifier isEqual:type[@"UTTypeIdentifier"]]) continue;
            for (NSString *parent in strings(type[@"UTTypeConformsTo"]))
                if ([typeNamed(parent) conformsToType:typeNamed(@"public.directory")]) return NO;
            NSDictionary *tags = type[@"UTTypeTagSpecification"];
            if (![tags isKindOfClass:NSDictionary.class]) continue;
            for (NSString *extension in strings(tags[@"public.filename-extension"])) [extensions addObject:extension.lowercaseString];
        }
    }
    return YES;
}

// What ImageIO of this system decodes: an App cannot use the other pictures of a PC.
static void addPictures(NSMutableOrderedSet<NSString *> *extensions) {
    CFArrayRef (*copyTypes)(void) = dlsym(RTLD_DEFAULT, "CGImageSourceCopyTypeIdentifiers");
    if (!copyTypes) { unsupported("CGImageSourceCopyTypeIdentifiers"); return; }
    UTType *image = typeNamed(@"public.image");
    // The usual ones first: the list of the dialog shows them.
    for (NSString *usual in @[@"public.jpeg", @"public.png", @"com.compuserve.gif", @"public.heic", @"org.webmproject.webp", @"com.microsoft.bmp"])
        addExtensions(extensions, typeNamed(usual));
    for (NSString *identifier in (__bridge_transfer NSArray *)copyTypes()) {
        UTType *type = typeNamed(identifier);
        if ([type conformsToType:image]) addExtensions(extensions, type);
    }
}

// What AVFoundation plays.
static void addVideos(NSMutableOrderedSet<NSString *> *extensions) {
    Class asset = CLASS(AVURLAsset);
    if (!asset && dlopen("/System/Library/Frameworks/AVFoundation.framework/AVFoundation", RTLD_LAZY)) asset = CLASS(AVURLAsset);
    UTType *movie = typeNamed(@"public.movie");
    for (NSString *identifier in ((NSArray *(*)(id, SEL))objc_msgSend)(asset, sel_registerName("audiovisualTypes"))) {
        UTType *type = typeNamed(identifier);
        if ([type conformsToType:movie]) addExtensions(extensions, type);
    }
}

static IPAFileRequest *requestMedia(uint32_t content, NSUInteger limit) {
    NSMutableOrderedSet<NSString *> *extensions = [NSMutableOrderedSet orderedSet];
    if (content & IPAPickPictures) addPictures(extensions);
    if (content & IPAPickVideos) addVideos(extensions);
    IPAFileRequest *request = [IPAFileRequest new];
    request->kind = IPAPickOpen;
    request->content = content;
    request->limit = (uint32_t)MIN(limit, UINT32_MAX);
    request->text = extensions.array;
    return request;
}

// The extensions of the types and of every type below them. Every file will do for a type that stands for all of them,
// and for one without an extension: its files look like any other on the PC. nil: only folders.
static IPAFileRequest *requestFiles(NSArray *identifiers, BOOL several) {
    IPAFileRequest *request = [IPAFileRequest new];
    request->kind = IPAPickOpen;
    request->limit = several ? 0 : 1;
    NSMutableArray<UTType *> *types = [NSMutableArray array];
    NSMutableOrderedSet<NSString *> *extensions = [NSMutableOrderedSet orderedSet];
    UTType *folder = typeNamed(@"public.directory"), *image = typeNamed(@"public.image"), *movie = typeNamed(@"public.movie");
    BOOL pictures = YES, videos = YES;
    for (id item in identifiers) {
        UTType *type = typeNamed(item);
        if (!type) {
            const NSUInteger before = extensions.count;
            if (!addDeclared(extensions, item)) continue;
            if (extensions.count == before) return request; // nobody says what its files are called
            pictures = videos = NO;
            continue;
        }
        if ([type conformsToType:folder]) continue; // folders and packages: see documentRequest
        for (NSString *any in @[@"public.item", @"public.data", @"public.content", @"public.composite-content"])
            if ([type.identifier isEqualToString:any]) return request;
        pictures = pictures && [type conformsToType:image];
        videos = videos && [type conformsToType:movie];
        [types addObject:type];
    }
    if (!types.count && !extensions.count) return nil;
    for (UTType *type in types) {
        const NSUInteger before = extensions.count;
        addExtensions(extensions, type);
        if (extensions.count == before) addDeclared(extensions, type.identifier);
    }
    [(Class<IPATypes>)CLASS(UTType) _enumerateAllDeclaredTypesUsingBlock:^(UTType *declared, BOOL *stop) {
        for (UTType *type in types)
            if ([declared conformsToType:type]) { addExtensions(extensions, declared); break; }
    }];
    request->content = pictures ? IPAPickPictures : videos ? IPAPickVideos : IPAPickAnyFile;
    request->text = extensions.array;
    return request;
}

// --- The view controller in place of the one of the extension -------------------------------------------------------
@interface IPAPickerState : NSObject {
@public
    __weak UIViewController *controller;
    IPAFileRequest *(^make)(void);                   // when the picker is on the screen: Apps set it up until then
    void (^answer)(NSArray<IPAChosenFile *> *files); // nil when the user cancelled
    NSString *symbol;
    IPAFileRequest *request;
    UIActivityIndicatorView *busy;
    UIButton *again;
    BOOL shown, answered;
    unsigned visit; // a new attempt or leaving the screen
}
- (void)ask;
- (void)cancel;
@end

@implementation IPAPickerState
- (void)complete:(NSArray<IPAChosenFile *> *)files {
    if (!shown || answered) return;
    answered = YES; // the delegate may reenter before dismissal
    request = nil;
    [busy stopAnimating];
    __weak IPAPickerState *weak = self;
    const unsigned now = visit;
    answer(files);
    // The App takes the picker away now. One that is a part of another screen stays, and can be used again.
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        IPAPickerState *left = weak;
        if (left && left->visit == now) left->again.hidden = NO;
    });
}
- (void)ask {
    if (!shown || request) return;
    answered = NO;
    const unsigned now = ++visit;
    again.hidden = YES;
    [busy startAnimating];
    request = make();
    __weak IPAPickerState *weak = self;
    request->replaced = ^{
        IPAPickerState *state = weak;
        if (!state || state->visit != now) return;
        state->request = nil;
        [state->busy stopAnimating];
        state->again.hidden = NO;
    };
    request->answer = ^(NSArray<IPAChosenFile *> *files) {
        IPAPickerState *state = weak;
        if (!state || state->visit != now) return;
        [state complete:files];
    };
    begin(request);
}
- (void)cancel {
    withdraw(request);
    [self complete:nil];
}
@end

static const void *stateKey = &stateKey;
static Class controllerClass;

static IPAPickerState *stateOf(id controller) { return objc_getAssociatedObject(controller, stateKey); }

static void callSuper(id controller, SEL command, BOOL animated) {
    struct objc_super target = {controller, class_getSuperclass(controllerClass)};
    ((void (*)(struct objc_super *, SEL, BOOL))objc_msgSendSuper)(&target, command, animated);
}

static void didLoad(UIViewController *controller, SEL command) {
    callSuper(controller, command, NO);
    IPAPickerState *state = stateOf(controller);
    UIView *view = controller.view;
    view.backgroundColor = [CLASS(UIColor) systemBackgroundColor];
    state->busy = [[CLASS(UIActivityIndicatorView) alloc] initWithActivityIndicatorStyle:UIActivityIndicatorViewStyleLarge];
    state->again = [CLASS(UIButton) systemButtonWithImage:[CLASS(UIImage) systemImageNamed:state->symbol] target:state action:@selector(ask)];
    state->again.hidden = YES;
    for (UIView *item in @[state->busy, state->again]) {
        item.translatesAutoresizingMaskIntoConstraints = NO;
        [view addSubview:item];
        [item.centerXAnchor constraintEqualToAnchor:view.centerXAnchor].active = YES;
        [item.centerYAnchor constraintEqualToAnchor:view.centerYAnchor].active = YES;
    }
    [state->again.widthAnchor constraintGreaterThanOrEqualToConstant:88].active = YES;
    [state->again.heightAnchor constraintGreaterThanOrEqualToConstant:88].active = YES;
}

static void didAppear(UIViewController *controller, SEL command, BOOL animated) {
    callSuper(controller, command, animated);
    IPAPickerState *state = stateOf(controller);
    if (state->shown) return; // the user began to pull the sheet down and let go: it never left
    state->shown = YES;
    [state ask];
}

static void didDisappear(UIViewController *controller, SEL command, BOOL animated) {
    callSuper(controller, command, animated);
    IPAPickerState *state = stateOf(controller);
    state->shown = NO;
    ++state->visit;
    withdraw(state->request); // as when a device takes the screen of the extension away: no answer
    state->request = nil;
}

static UIViewController *pickerController(NSString *symbol, IPAFileRequest *(^make)(void), void (^answer)(NSArray<IPAChosenFile *> *files)) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        controllerClass = objc_allocateClassPair(CLASS(UIViewController), "IPAFilePickerController", 0);
        class_addMethod(controllerClass, @selector(viewDidLoad), (IMP)didLoad, "v@:");
        class_addMethod(controllerClass, @selector(viewDidAppear:), (IMP)didAppear, "v@:B");
        class_addMethod(controllerClass, @selector(viewDidDisappear:), (IMP)didDisappear, "v@:B");
        objc_registerClassPair(controllerClass);
    });
    UIViewController *controller = [controllerClass new];
    IPAPickerState *state = [IPAPickerState new];
    state->controller = controller;
    state->make = make;
    state->answer = answer;
    state->symbol = symbol;
    objc_setAssociatedObject(controller, stateKey, state, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    controller.navigationItem.leftBarButtonItem = [[CLASS(UIBarButtonItem) alloc] initWithBarButtonSystemItem:UIBarButtonSystemItemCancel
                                                                                                       target:state action:@selector(cancel)];
    return controller;
}

static UIViewController *withBar(UIViewController *controller) {
    return [[CLASS(UINavigationController) alloc] initWithRootViewController:controller];
}

// --- PHPickerViewController ----------------------------------------------------------------------------------------
static void (*setupExtension)(id, SEL, id, NSError *, void (^)(void));

// The filter of PhotosUI knows which kinds of assets it may let through: bits of PUPickerAssetPlaybackStyleFilter
// (table 0x1fa7fd360) for still pictures 0xf2, animated ones 8, Live Photos 4, videos 0xec00 and loops 0x1000. A file
// of the PC is one of the others: it is no Live Photo and no loop, but may well be the screenshot that is asked for.
static uint32_t contentOf(id filter) {
    if (!filter) return IPAPickPicturesAndVideos;
    const NSUInteger kinds = [[filter _puPickerFilter] generatedPossibleAssetTypes];
    return (kinds & 0xfa ? IPAPickPictures : 0) | (kinds & 0xec00 ? IPAPickVideos : 0);
}

static NSItemProvider *providerFor(IPAChosenFile *file) {
    NSString *name = file->url.lastPathComponent;
    UTType *type = [(Class<IPATypes>)CLASS(UTType) typeWithFilenameExtension:name.pathExtension];
    NSItemProvider *provider = [[CLASS(PUPhotosFileProviderItemProvider) alloc] init];
    provider.suggestedName = name.stringByDeletingPathExtension;
    [provider setUserInfo:@{}]; // required (-[_PHPickerResultMetadata _initWithDictionary:]); no asset of a library to name
    [provider registerFileRepresentationForTypeIdentifier:type.identifier ?: @"public.data" fileOptions:0
                                               visibility:NSItemProviderRepresentationVisibilityAll
                                              loadHandler:^NSProgress *(void (^done)(NSURL *, BOOL, NSError *)) {
        done(file->url, NO, nil); // the block keeps the file
        return nil;
    }];
    return provider;
}

static void setUpPhotoPicker(UIViewController *picker, SEL command, id extension, NSError *error, void (^done)(void)) {
    if (extension) { setupExtension(picker, command, extension, error, done); return; }
    dispatch_async(dispatch_get_main_queue(), ^{
        __weak UIViewController *weak = picker;
        UIViewController *controller = pickerController(@"photo.on.rectangle.angled", ^IPAFileRequest *{
            id configuration = [(id)weak valueForKey:@"configuration"];
            id filter = [configuration valueForKey:@"filter"];
            const uint32_t content = contentOf(filter);
            return content ? requestMedia(content, [[configuration valueForKey:@"selectionLimit"] unsignedIntegerValue])
                           : refuse(@"PHPickerFilter for Live Photos or loops alone");
        }, ^(NSArray<IPAChosenFile *> *files) {
            NSMutableArray *providers = [NSMutableArray array];
            for (IPAChosenFile *file in files) [providers addObject:providerFor(file)];
            [(id)weak _pickerDidFinishPicking:providers];
        });
        [(id)picker _addOrReplaceChildViewController:withBar(controller)];
        if (done) done();
    });
}

// --- UIImagePickerController --------------------------------------------------------------------------------------
static void (*createInitialController)(UIImagePickerController *, SEL, void (^)(UIViewController *, BOOL));

// allowsEditing: the user would move and scale a square on the picture. This is that square as it lies at first.
static void addEdited(NSMutableDictionary *info, UIImage *image) {
    const CGSize size = CGSizeMake(image.size.width * image.scale, image.size.height * image.scale);
    const CGFloat side = floor(MIN(size.width, size.height));
    const CGRect square = CGRectMake(floor((size.width - side) / 2), floor((size.height - side) / 2), side, side);
    UIGraphicsImageRendererFormat *format = [CLASS(UIGraphicsImageRendererFormat) preferredFormat];
    format.scale = 1;
    UIGraphicsImageRenderer *renderer = [[CLASS(UIGraphicsImageRenderer) alloc] initWithSize:square.size format:format];
    info[@"UIImagePickerControllerEditedImage"] = [renderer imageWithActions:^(UIGraphicsImageRendererContext *context) {
        [image drawInRect:CGRectMake(-square.origin.x, -square.origin.y, size.width, size.height)];
    }];
    info[@"UIImagePickerControllerCropRect"] = [NSValue value:&square withObjCType:@encode(CGRect)];
}

static NSDictionary *mediaInfo(IPAChosenFile *file, BOOL edited) {
    UTType *type = [(Class<IPATypes>)CLASS(UTType) typeWithFilenameExtension:file->url.pathExtension];
    if ([type conformsToType:typeNamed(@"public.movie")]) {
        file->kept = YES; // it stays in tmp, as on a device
        return @{@"UIImagePickerControllerMediaType": @"public.movie", @"UIImagePickerControllerMediaURL": file->url};
    }
    UIImage *image = [CLASS(UIImage) imageWithContentsOfFile:file->url.path];
    if (!image) return nil;
    NSMutableDictionary *info = [NSMutableDictionary dictionary];
    info[@"UIImagePickerControllerMediaType"] = @"public.image";
    info[@"UIImagePickerControllerOriginalImage"] = image;
    info[@"UIImagePickerControllerImageURL"] = file->url;
    if (edited) addEdited(info, image);
    file->kept = YES;
    return info;
}

static void createImagePicker(UIImagePickerController *picker, SEL command, void (^done)(UIViewController *, BOOL)) {
    const UIImagePickerControllerSourceType source = picker.sourceType;
    if (source != UIImagePickerControllerSourceTypePhotoLibrary && source != UIImagePickerControllerSourceTypeSavedPhotosAlbum) {
        createInitialController(picker, command, done);
        return;
    }
    __weak UIImagePickerController *weak = picker;
    UIViewController *controller = pickerController(@"photo.on.rectangle.angled", ^IPAFileRequest *{
        UIImagePickerController *asked = weak;
        uint32_t content = 0;
        for (NSString *identifier in asked.mediaTypes) {
            UTType *type = typeNamed(identifier);
            if ([type conformsToType:typeNamed(@"public.image")]) content |= IPAPickPictures;
            if ([type conformsToType:typeNamed(@"public.audiovisual-content")]) content |= IPAPickVideos;
        }
        return content ? requestMedia(content, [asked _allowsMultipleSelection] ? 0 : 1)
                       : refuse([NSString stringWithFormat:@"UIImagePickerController mediaTypes %@", [asked.mediaTypes componentsJoinedByString:@" "]]);
    }, ^(NSArray<IPAChosenFile *> *files) {
        UIImagePickerController *asked = weak;
        NSMutableArray<NSDictionary *> *infos = [NSMutableArray array];
        for (IPAChosenFile *file in files) {
            NSDictionary *info = mediaInfo(file, asked.allowsEditing);
            if (info) [infos addObject:info];
        }
        if (files && !infos.count) {
            begin(refuse(@"UIImagePickerController with a picture that ImageIO cannot read"));
            [asked cancelPhotoPicker];
        } else if (!files) [asked cancelPhotoPicker];
        else if ([asked _allowsMultipleSelection]) [asked didSelectMultipleMediaItemsWithInfoDictionaries:infos];
        else [asked didSelectMediaWithInfoDictionary:infos.firstObject];
    });
    done(controller, NO);
    [picker _handleEndingPhotoPickerPresentationDelay];
}

// --- UIDocumentPickerViewController ---------------------------------------------------------------------------------
static void (*embedBrowser)(UIViewController *, SEL);

static IPAFileRequest *documentRequest(UIViewController *browser) {
    id configuration = [(id)browser valueForKey:@"configuration"], picker = browser.parentViewController;
    const BOOL several = [[(id)browser valueForKey:@"allowsPickingMultipleItems"] boolValue];
    if (![configuration forSavingDocuments]) {
        // The configuration leaves out the types that the database does not know.
        NSArray *types = [picker isKindOfClass:CLASS(UIDocumentPickerViewController)] ? [picker valueForKey:@"documentTypes"] : nil;
        if (!types.count) types = [configuration documentContentTypes];
        if ([configuration interactionMode] == 1 && types.count == 1 &&
            ([types.firstObject isEqual:@"public.folder"] || [typeNamed(types.firstObject).identifier isEqualToString:@"public.folder"])) {
            IPAFileRequest *folders = [IPAFileRequest new];
            folders->kind = IPAPickFolder;
            folders->limit = several ? 0 : 1;
            return folders;
        }
        IPAFileRequest *request = requestFiles(types, several);
        if (request && [configuration interactionMode] == 1) { // UIDocumentPickerModeOpen
            request->inPlace = YES;
            fprintf(stderr, "[picker] unsupported, opened as a copy: UIDocumentPickerViewController for the files in place\n");
        }
        return request ?: refuse([NSString stringWithFormat:@"UIDocumentPickerViewController for %@", types.count ? [types componentsJoinedByString:@" "] : @"folders"]);
    }
    IPAFileRequest *request = [IPAFileRequest new];
    NSMutableArray<NSString *> *names = [NSMutableArray array];
    request->kind = IPAPickSave;
    request->sources = [[configuration urls] valueForKey:@"url"]; // each in an FPSandboxingURLWrapper
    request->moves = [configuration interactionMode] == 3; // UIDocumentPickerModeMoveToService
    for (NSURL *source in request->sources) {
        NSNumber *folder = nil;
        [source getResourceValue:&folder forKey:NSURLIsDirectoryKey error:NULL];
        if (folder.boolValue) return refuse(@"UIDocumentPickerViewController that exports a folder");
        [names addObject:source.lastPathComponent ?: @""];
    }
    request->text = names;
    return names.count ? request : refuse(@"UIDocumentPickerViewController that exports nothing");
}

static void embedDocumentBrowser(UIViewController *browser, SEL command) {
    id configuration = [(id)browser valueForKey:@"configuration"];
    if (![configuration isPickerUI]) { embedBrowser(browser, command); return; } // the documents of an App
    __weak UIViewController *weak = browser;
    UIViewController *controller = pickerController(@"folder", ^IPAFileRequest *{
        return documentRequest(weak);
    }, ^(NSArray<IPAChosenFile *> *files) {
        id asked = weak;
        if (!files) { [asked _documentPickerWasCancelled]; return; }
        NSMutableArray<NSURL *> *urls = [NSMutableArray array];
        for (IPAChosenFile *file in files) {
            file->kept = YES;
            [urls addObject:file->url];
        }
        [[asked delegate] documentBrowser:asked didPickDocumentURLs:urls];
    });
    [(id)browser _embedViewController:withBar(controller)];
}

// --- Installation ---------------------------------------------------------------------------------------------------
static void replace(Class owner, const char *selector, const char *types, void *implementation, void *original) {
    Method method = class_getInstanceMethod(owner, sel_registerName(selector));
    if (!method || strcmp(method_getTypeEncoding(method), types)) {
        unsupported([NSString stringWithFormat:@"%c[%s %s]", class_isMetaClass(owner) ? '+' : '-', class_getName(owner), selector].UTF8String);
        return;
    }
    *(IMP *)original = method_getImplementation(method); // another thread may call it at once
    method_setImplementation(method, (IMP)implementation);
}

// PhotosUI and DocumentManager come with the first picker, or never. objc_addLoadImageFunc would tell of them, but calls
// with the lock of the runtime held, where no class can be looked up. So each is taken over in the last call that its
// picker makes, in a class that is always there, before the method that is replaced.
static void takeOver(Class *taken, Class found, const char *selector, const char *types, void *implementation, void *original) {
    static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
    os_unfair_lock_lock(&lock);
    if (found && !*taken) {
        replace(found, selector, types, implementation, original);
        *taken = found;
    }
    os_unfair_lock_unlock(&lock);
}

// -[PHPickerViewController _setup:] 0x1fa7f7c88: the block that it passes sends -_setupExtension:error:completionHandler:.
static void (*findExtensions)(id, SEL, NSDictionary *, id);
static void beforeExtensions(id extension, SEL command, NSDictionary *attributes, id done) {
    static Class photos;
    takeOver(&photos, CLASS(PHPickerViewController), "_setupExtension:error:completionHandler:", "v40@0:8@16@24@?32", setUpPhotoPicker, &setupExtension);
    findExtensions(extension, command, attributes, done);
}

// -[UIDocumentPickerViewController viewDidLoad] 0x18a7d1098: it has just loaded DocumentManager (0x18a7d0fc0) and made the
// browser, whose view, and with it -_embedDocumentBrowserViewController, comes in here.
static void (*setDocumentChild)(id, SEL, UIViewController *);
static void beforeDocumentChild(id picker, SEL command, UIViewController *child) {
    static Class documents;
    takeOver(&documents, CLASS(UIDocumentBrowserViewController), "_embedDocumentBrowserViewController", "v16@0:8", embedDocumentBrowser, &embedBrowser);
    setDocumentChild(picker, command, child);
}

void ipa_install_pickers(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        replace(CLASS(UIImagePickerController), "_createInitialControllerWithCompletion:", "v24@0:8@?16", createImagePicker, &createInitialController);
        replace(object_getClass(CLASS(NSExtension)), "extensionsWithMatchingAttributes:completion:", "v32@0:8@16@?24", beforeExtensions, &findExtensions);
        replace(CLASS(UIDocumentPickerViewController), "_setChildViewController:", "v24@0:8@16", beforeDocumentChild, &setDocumentChild);
    });
}
