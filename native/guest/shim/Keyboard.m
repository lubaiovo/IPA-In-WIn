// The keyboard, the input method and the clipboard of the PC. Text goes the way of a keyboard extension: UIKit hands
// what one inserts to -[UIKeyboardImpl performKeyboardOutput:checkingDelegate:forwardToRemoteInputSource:] (UIKitCore
// 21D61 0x18abfe8d8) as a TIKeyboardOutput in a task of its keyboard queue (0x18abfe888). The delegate of the text
// field is asked, as for the keys on the screen: Apps count characters there, or take a new line for "send". The other
// keys are HID events of a keyboard, made as in WebKit HIDEventGenerator.mm; UIKit owns what they mean, repeat
// included, and an App that reads keys itself gets them too.
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <stdatomic.h>
#include "text_bridge.h"

extern uint64_t ipa_bridge(uint64_t, uint64_t, uint64_t, uint64_t);
extern NSArray<UIWindow *> *ipa_visible_windows(void);
extern UIWindow *ipa_base_window(void);
typedef CFTypeRef HIDEvent;

@interface UIWindow (IPAKeyboardContext)
- (unsigned)_contextId;
@end
@interface UIApplication (IPAKeyboardDelivery)
- (CFRunLoopRef)_eventFetchRunLoop;
- (void)_enqueueHIDEvent:(HIDEvent)event;
@end
@interface NSObject (IPAKeyboard)
+ (id)activeInstance;
- (id)delegate;
- (id)taskQueue;
- (void)addTask:(void (^)(id context))task;
- (void)returnExecutionToParent;
- (BOOL)performKeyboardOutput:(id)output checkingDelegate:(BOOL)ask forwardToRemoteInputSource:(BOOL)forward;
- (void)updateReturnKey;
@end

@protocol IPAPicture
+ (UIImage *)imageWithCGImage:(CGImageRef)image;
@end

static HIDEvent (*keyboardEvent)(CFAllocatorRef, uint64_t, uint32_t, uint32_t, boolean_t, uint32_t);
static void (*setContext)(HIDEvent, uint32_t, uint8_t, uint8_t, CFStringRef, CFTimeInterval, float);
static NSData *(*UIPNG)(UIImage *);
static void (*pushContext)(CGContextRef);
static void (*popContext)(void);
static CFRunLoopRef fetchLoop;
// IPAShim is loaded into every process and does not link UIKit: classes, protocols and names are looked up.
static UIApplication *application;
static Class keyboardClass, outputClass, viewClass;
static Protocol *keyInput, *textInput;
static CFRunLoopSourceRef keySource;
static BOOL keyPending; // main thread
static int keyTurns;    // main thread
static void drain(void);

static void unsupported(const char *name) { ipa_bridge(2, (uintptr_t)name, 0, 0); }

static id editedText(void) {
    id input = [[keyboardClass activeInstance] delegate];
    return [input conformsToProtocol:keyInput] ? input : nil;
}

// Where the input method of the PC has to show what is being composed.
static BOOL readCaret(id input, IPATextCaret *caret) {
    UIWindow *base = ipa_base_window();
    if (!base || ![input conformsToProtocol:textInput]) return NO;
    id<UITextInput> text = input;
    UITextPosition *at = text.selectedTextRange.end;
    UIView *view = [text respondsToSelector:@selector(textInputView)] ? text.textInputView : nil;
    if (!view && [input isKindOfClass:viewClass]) view = input;
    if (!at || !view.window) return NO;
    const CGRect local = [text caretRectForPosition:at];
    if (CGRectIsNull(local) || CGRectIsInfinite(local)) return NO;
    const CGRect rect = [base convertRect:[view convertRect:local toView:nil] fromWindow:view.window];
    // Invert the picture-to-window mapping in Pointer.m. Window
    // coordinates include the bounds origin, even after conversion.
    const CGRect area = base.bounds;
    if (!(area.size.width > 0 && area.size.height > 0)) return NO;
    *caret = (IPATextCaret){(rect.origin.x - area.origin.x) / area.size.width, (rect.origin.y - area.origin.y) / area.size.height,
                            rect.size.width / area.size.width, rect.size.height / area.size.height};
    if (!isfinite(caret->x) || !isfinite(caret->y) || !isfinite(caret->width) || !isfinite(caret->height)) return NO;
    return YES;
}

// A text field has the focus up to two seconds before its keyboard knows it: the first keyboard takes that long to make,
// and an App may give the focus up and take it back while a page slides in. What is typed meanwhile waits in the queue.
static CFAbsoluteTime awaited;   // until when, 0 for not at all; main thread
static uint32_t awaitedFlags;
static const CFTimeInterval longestWait = 3;

static uint32_t focusFlags(id input) {
    if (!input) return 0;
    return IPATextFocusEditing | ([input respondsToSelector:@selector(isSecureTextEntry)] && [input isSecureTextEntry] ? IPATextFocusSecure : 0);
}

static BOOL awaitsKeyboard(void) {
    if (awaited && (editedText() || CFAbsoluteTimeGetCurrent() >= awaited)) awaited = 0;
    return awaited != 0;
}

static void reportFocus(BOOL withCaret) {
    static uint32_t reported;
    id input = editedText();
    const uint32_t flags = awaitsKeyboard() ? awaitedFlags : focusFlags(input);
    IPATextCaret caret;
    const BOOL placed = withCaret && input && readCaret(input, &caret);
    if (flags != reported || placed) {
        reported = flags;
        ipa_bridge(IPATextFocus, flags, placed ? (uintptr_t)&caret : 0, 0);
    }
    if (withCaret) drain();
}

static void focusChanged(NSNotification *note) {
    if ([note.name hasSuffix:@"DidBeginEditingNotification"] && [note.object conformsToProtocol:keyInput] && !editedText()) {
        awaitedFlags = focusFlags(note.object);
        if (!awaited) {
            awaited = CFAbsoluteTimeGetCurrent() + longestWait;
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)((longestWait + 0.1) * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{ reportFocus(YES); });
        }
    }
    reportFocus(NO); // the thread may be busy for long
    dispatch_async(dispatch_get_main_queue(), ^{ reportFocus(YES); });
}

static _Atomic(NSInteger) pastedChange = -1; // the pasteboard as pastePicture left it

// The key that pastes follows: what an App does with a picture is up to it.
static void pastePicture(IPATextEvent event, const uint8_t *bytes) {
    const size_t size = (size_t)event.length * 2;
    NSData *png = nil;
    if (event.usage && event.flags) {
        if (size / 4 / event.usage < event.flags) { unsupported("picture of the clipboard"); return; }
        CGColorSpaceRef colors = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CGDataProviderRef provider = CGDataProviderCreateWithData(NULL, bytes, size, NULL);
        CGImageRef image = CGImageCreate(event.usage, event.flags, 8, 32, (size_t)event.usage * 4, colors,
                                         kCGBitmapByteOrder32Little | (CGBitmapInfo)kCGImageAlphaNoneSkipFirst, provider, NULL, false, kCGRenderingIntentDefault);
        if (image) png = UIPNG([(Class<IPAPicture>)objc_lookUpClass("UIImage") imageWithCGImage:image]);
        CGImageRelease(image);
        CGDataProviderRelease(provider);
        CGColorSpaceRelease(colors);
    } else if (size > 4) {
        uint16_t last;
        memcpy(&last, bytes + size - 2, sizeof last);
        if (last == 1 || last == 2) png = [NSData dataWithBytes:bytes length:size - 4 + last];
    }
    if (!png) { unsupported("picture of the clipboard"); return; }
    UIPasteboard *board = [objc_lookUpClass("UIPasteboard") generalPasteboard];
    pastedChange = board.changeCount + 1;
    [board setData:png forPasteboardType:@"public.png"];
    pastedChange = board.changeCount;
}

static void insert(NSString *text) {
    id keyboard = [keyboardClass activeInstance];
    if (!editedText()) return;
    id output = [outputClass new];
    [output insertText:text];
    [[keyboard taskQueue] addTask:^(id context) {
        [keyboard performKeyboardOutput:output checkingDelegate:YES forwardToRemoteInputSource:NO];
        // As UIKit goes on itself (0x18ac0b0f0, 0x18ac0b0f8). A field that wants text before its Return key works would
        // otherwise not take Return, neither from the screen nor from the PC.
        [keyboard updateReturnKey];
        [context returnExecutionToParent];
    }];
}

static void press(IPATextEvent event) {
    UIWindow *window = ipa_base_window();
    for (UIWindow *other in ipa_visible_windows()) if (other.isKeyWindow) { window = other; break; }
    const unsigned context = window._contextId;
    if (!context) return;
    // Ctrl+C and Ctrl+X (HID page 7) with nothing selected copy nothing: a Ctrl+V that waits for them can go on.
    if ((event.flags & IPAKeyDown) && (event.usage == 6 || event.usage == 0x1b)) {
        id input = editedText();
        if ([input conformsToProtocol:textInput] && [input selectedTextRange].empty) ipa_bridge(IPATextCopied, 0, 0, 0);
    }
    keyPending = YES;
    keyTurns = 0;
    CFRunLoopPerformBlock(fetchLoop, kCFRunLoopCommonModes, ^{
        HIDEvent key = keyboardEvent(NULL, event.timestamp, 7, event.usage, event.flags & IPAKeyDown, 0);
        if (key) {
            setContext(key, context, 0, 0, NULL, 0, 0);
            [application _enqueueHIDEvent:key];
            CFRelease(key);
        }
        // Text that follows waits for this key. The fetcher has announced it by now, with a source of the main loop.
        CFRunLoopSourceSignal(keySource);
        CFRunLoopWakeUp(CFRunLoopGetMain());
    });
    CFRunLoopWakeUp(fetchLoop);
}

// The main loop runs the sources that are signaled in the order that they were given, this one last. Blocks do not do:
// the loop runs them up to three times between two turns of its sources (CFRunLoop.c __CFRunLoopRun). The second turn is
// for a loop that was collecting its sources when the two were signaled, and may have seen the later one only.
static void keyHandled(void *info) {
    if (!keyPending) return;
    if (++keyTurns < 2) {
        CFRunLoopSourceSignal(keySource);
        CFRunLoopWakeUp(CFRunLoopGetMain());
        return;
    }
    keyPending = NO;
    drain();
}

static void drainEvents(void) {
    static NSMutableData *buffer;
    if (!buffer) buffer = [NSMutableData dataWithLength:512];
    while (!keyPending && !awaitsKeyboard()) {
        const uint64_t size = ipa_bridge(IPATextNext, (uintptr_t)buffer.mutableBytes, buffer.length, 0);
        if (!size) return;
        if (size > buffer.length) { buffer.length = size; continue; }
        const IPATextEvent event = *(const IPATextEvent *)buffer.bytes;
        switch (event.kind) {
        case IPATextInsert:
            insert([NSString stringWithCharacters:(const unichar *)((const char *)buffer.bytes + sizeof event) length:event.length]);
            break;
        case IPATextKey: press(event); break;
        case IPATextAskCaret:
            if (editedText()) reportFocus(YES);
            break;
        case IPATextPicture:
            pastePicture(event, (const uint8_t *)buffer.bytes + sizeof event);
            buffer = [NSMutableData dataWithLength:512];
            break;
        default: unsupported("keyboard event"); return;
        }
    }
}

// A caret query reports focus, which itself asks us to drain. A nested
// main loop can also deliver another wake while UIKit is using the packet.
// The outer loop owns the buffer and checks the queue after each event.
static void drain(void) {
    static BOOL draining;
    if (draining) return;
    draining = YES;
    @try { drainEvents(); }
    @finally { draining = NO; }
}

static void received(CFMachPortRef port, void *message, CFIndex size, void *info) { drain(); }

static _Atomic(uint64_t) copySequence;

static void copiedPicture(UIImage *image, NSData *png, uint64_t copy) {
    if (!png && image) png = UIPNG(image);
    const CGSize size = CGSizeMake(image.size.width * image.scale, image.size.height * image.scale);
    if (!png || !(size.width >= 1 && size.height >= 1 && size.width * size.height <= 1 << 26)) return;
    const size_t width = (size_t)size.width, height = (size_t)size.height;
    NSMutableData *pixels = [NSMutableData dataWithLength:width * height * 4];
    CGColorSpaceRef colors = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef context = CGBitmapContextCreate(pixels.mutableBytes, width, height, 8, width * 4, colors,
                                                 kCGBitmapByteOrder32Little | (CGBitmapInfo)kCGImageAlphaNoneSkipFirst);
    CGColorSpaceRelease(colors);
    if (!context) return;
    // Programs that do not know the PNG file see the picture on white.
    CGContextSetRGBFillColor(context, 1, 1, 1, 1);
    CGContextFillRect(context, CGRectMake(0, 0, width, height));
    CGContextTranslateCTM(context, 0, height);
    CGContextScaleCTM(context, 1, -1);
    pushContext(context); // UIImage draws itself the way up that its orientation says
    [image drawInRect:CGRectMake(0, 0, width, height)];
    popContext();
    CGContextRelease(context);
    IPACopiedPicture picture = {(uintptr_t)pixels.bytes, (uintptr_t)png.bytes, png.length, (uint32_t)width, (uint32_t)height};
    if (copy == copySequence) ipa_bridge(IPATextCopied, (uintptr_t)&picture, sizeof picture, 1);
}

static void copiedText(NSString *text, uint64_t copy) {
    const NSUInteger size = text.length * sizeof(unichar);
    if (!size || size > IPATextCopiedLimit) return;
    NSMutableData *units = [NSMutableData dataWithLength:size];
    [text getCharacters:units.mutableBytes range:NSMakeRange(0, text.length)];
    if (copy == copySequence) ipa_bridge(IPATextCopied, (uintptr_t)units.bytes, size, 0);
}

static void copied(NSNotification *note) {
    UIPasteboard *board = note.object;
    if (![board respondsToSelector:@selector(hasStrings)] || ![board.name isEqualToString:@"com.apple.UIKit.pboard.general"]) return;
    // Every change supersedes earlier promises, including a clear, an
    // unsupported type or a picture pasted from the PC. The notification
    // can arrive while the reader is still encoding the previous image.
    const uint64_t copy = ++copySequence;
    if (board.changeCount == pastedChange) return; // it came from the PC
    // Take the item while UIKit is notifying us. Reading the board later on another thread can refill its cache
    // between the next setter's eviction and its send to pasted (21D61 UIKitCore 0x18ad45c54..0x18ad45ce0).
    NSArray<NSItemProvider *> *items = board.itemProviders;
    if (!items.count) return;
    const BOOL text = board.hasStrings;
    if (!text && !board.hasImages) return;
    // The App may need this thread to supply the contents. Load the promised item asynchronously and keep a
    // late completion from replacing a newer copy.
    static dispatch_queue_t reader;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ reader = dispatch_queue_create("dev.ipaworkbench.pasteboard", DISPATCH_QUEUE_SERIAL); });
    dispatch_async(reader, ^{ @autoreleasepool {
        if (copy != copySequence) return;
        Class type = text ? NSString.class : objc_lookUpClass("UIImage");
        // hasStrings and hasImages describe the whole board. The
        // representation we want can belong to a later item.
        NSItemProvider *item = items.firstObject;
        for (NSItemProvider *candidate in items) {
            if ([candidate canLoadObjectOfClass:type]) { item = candidate; break; }
        }
        [item loadObjectOfClass:type completionHandler:^(id object, NSError *error) {
            if (![object isKindOfClass:type]) return;
            if (text) {
                dispatch_async(reader, ^{ if (copy == copySequence) copiedText(object, copy); });
            } else if ([item hasItemConformingToTypeIdentifier:@"public.png"]) {
                [item loadDataRepresentationForTypeIdentifier:@"public.png" completionHandler:^(NSData *png, NSError *error) {
                    dispatch_async(reader, ^{ if (copy == copySequence) copiedPicture(object, png, copy); });
                }];
            } else {
                dispatch_async(reader, ^{ if (copy == copySequence) copiedPicture(object, nil, copy); });
            }
        }];
    } });
}

void ipa_observe_keyboard(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        void *io = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_LAZY);
        void *bks = dlopen("/System/Library/PrivateFrameworks/BackBoardServices.framework/BackBoardServices", RTLD_LAZY);
        void *input = dlopen("/System/Library/PrivateFrameworks/TextInput.framework/TextInput", RTLD_LAZY);
        keyboardEvent = io ? dlsym(io, "IOHIDEventCreateKeyboardEvent") : NULL;
        setContext = bks ? dlsym(bks, "BKSHIDEventSetDigitizerInfo") : NULL;
        keyboardClass = objc_lookUpClass("UIKeyboardImpl");
        outputClass = input ? objc_lookUpClass("TIKeyboardOutput") : Nil;
        viewClass = objc_lookUpClass("UIView");
        UIPNG = dlsym(RTLD_DEFAULT, "UIImagePNGRepresentation");
        pushContext = dlsym(RTLD_DEFAULT, "UIGraphicsPushContext");
        popContext = dlsym(RTLD_DEFAULT, "UIGraphicsPopContext");
        keyInput = objc_getProtocol("UIKeyInput");
        textInput = objc_getProtocol("UITextInput");
        if (!keyInput || !textInput) { unsupported("UITextInput"); return; }
        if (!UIPNG || !pushContext || !popContext) { unsupported("UIImagePNGRepresentation"); return; }
        if (!keyboardEvent || !setContext) { unsupported("IOHIDEventCreateKeyboardEvent"); return; }
        if (![keyboardClass respondsToSelector:@selector(activeInstance)] || ![keyboardClass instancesRespondToSelector:@selector(performKeyboardOutput:checkingDelegate:forwardToRemoteInputSource:)] ||
            ![keyboardClass instancesRespondToSelector:@selector(updateReturnKey)] ||
            ![keyboardClass instancesRespondToSelector:@selector(taskQueue)] || ![keyboardClass instancesRespondToSelector:@selector(delegate)] ||
            ![outputClass instancesRespondToSelector:@selector(insertText:)]) { unsupported("-[UIKeyboardImpl performKeyboardOutput:checkingDelegate:]"); return; }
        application = [objc_lookUpClass("UIApplication") sharedApplication];
        fetchLoop = [application respondsToSelector:@selector(_eventFetchRunLoop)] ? [application _eventFetchRunLoop] : NULL;
        if (!fetchLoop) fetchLoop = CFRunLoopGetMain();
        CFRunLoopSourceContext handled = {.perform = keyHandled};
        keySource = CFRunLoopSourceCreate(NULL, 1 << 20, &handled);
        CFRunLoopAddSource(CFRunLoopGetMain(), keySource, kCFRunLoopCommonModes);
        CFMachPortContext context = {0};
        CFMachPortRef port = CFMachPortCreate(NULL, received, &context, NULL);
        CFRunLoopSourceRef source = port ? CFMachPortCreateRunLoopSource(NULL, port, 0) : NULL;
        if (!source || !ipa_bridge(IPATextSubscribe, CFMachPortGetPort(port), 0, 0)) unsupported("keyboard Mach source registration");
        else {
            CFRunLoopAddSource(CFRunLoopGetMain(), source, kCFRunLoopCommonModes);
            NSNotificationCenter *center = NSNotificationCenter.defaultCenter;
            // UIKit posts these for every text input, those of web pages included. The keyboard has its delegate by the
            // time of the block in focusChanged.
            for (NSString *name in @[@"UIKeyboardWillShowNotification", @"UIKeyboardDidShowNotification", @"UIKeyboardWillHideNotification",
                                     @"UIKeyboardDidHideNotification", @"UITextFieldTextDidBeginEditingNotification", @"UITextFieldTextDidEndEditingNotification",
                                     @"UITextViewTextDidBeginEditingNotification", @"UITextViewTextDidEndEditingNotification"])
                [center addObserverForName:name object:nil queue:nil usingBlock:^(NSNotification *note) { focusChanged(note); }];
            [center addObserverForName:@"UIPasteboardChangedNotification" object:nil queue:nil usingBlock:^(NSNotification *note) { copied(note); }];
        }
        if (source) CFRelease(source);
        if (port) CFRelease(port);
    });
}
