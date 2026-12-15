// Diagnostic-only include for text_input.m. The ordinary application class and
// original log markers stay in use unless IPA_TEXT_INPUT_TRACE is exactly "1".
#pragma once
#import <UIKit/UIKit.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

// Getter ABI was checked against the local 21D61 IOKit exports/disassembly.
// GetTimeStamp 0x190807b40 returns the 64-bit value in x0.
// GetChildren 0x190857a04 returns a pointer in x0.
// GetType 0x1908099ac loads w0. GetIntegerValue 0x19080b360 branches
// to 0x190809e84, which returns integer fields in x0 (CFIndex, also declared
// by .build/references/IOKitSPIIOS.h). GetFloatValue 0x190853290 branches
// to 0x190818cf4, returning double in d0. Do not use the old Theos 2009
// IOHIDEvent.h's int return declaration for GetIntegerValue.
// Digitizer field offsets below follow IOHIDEventTypes.h and WebKit's local
// IOKitSPIIOS.h. No event or object is retained by these records.
typedef struct {
    uint64_t (*timestamp)(CFTypeRef);
    CFArrayRef (*children)(CFTypeRef);
    uint32_t (*type)(CFTypeRef);
    CFIndex (*integer)(CFTypeRef,uint32_t);
    double (*floating)(CFTypeRef,uint32_t);
} TextTraceHID;

@interface UIApplication (TextTraceHIDEntry)
- (void)_enqueueHIDEvent:(CFTypeRef)event;
@end
@interface UIWindow (TextTraceContext)
- (unsigned)_contextId;
@end

typedef struct {
    uint64_t call;
    unsigned depth;
} TextTraceDispatch;

typedef struct {
    const char *kind;
    const char *windowClass;
    const char *viewClass;
    uint64_t sequence, tick, call, activeCall, hidTime;
    uintptr_t thread, object, parent, window, view;
    unsigned depth, cycle, context, available;
    NSInteger type, phase;
    CFIndex index, identity, mask, inRange, touching, children;
    NSUInteger count, rangeStart, rangeLength, textLength;
    double eventTime, touchTime, x, y, viewX, viewY, previousX, previousY;
    CGRect frame, bounds;
    char text[96];
    // Key diagnostics share this bounded ring and its existing deferred dumps.
    unsigned keyTrace, keyKnown;
    uint64_t keyParentCall;
    uintptr_t keyInfo, keyTouch, keyOld, keyNew, keyNominal, keyResult;
    int32_t keyFlags;
    int64_t keyStringLength;
    unsigned keyStringCount;
    uint16_t keyString[48];
} TextTraceRecord;

enum { TextTraceCapacity = 1024, TextTraceBatch = 64, TextTraceChildren = 16 };
static BOOL textTraceEnabled;
static TextTraceHID textTraceHID;
static unsigned textTraceAvailable;
static unsigned textTraceCycle;
static pthread_key_t textTraceDispatchKey;
static pthread_mutex_t textTraceLock = PTHREAD_MUTEX_INITIALIZER;
static TextTraceRecord textTraceRecords[TextTraceCapacity];
static uint64_t textTraceWritten, textTraceRead, textTraceCalls;

static TextTraceRecord textTraceRecord(const char *kind, uint64_t call) {
    TextTraceRecord r = {0};
    r.kind = kind;
    r.tick = mach_absolute_time();
    r.thread = (uintptr_t)pthread_self();
    r.call = call;
    r.available = textTraceAvailable;
    r.type = r.phase = -1;
    r.index = r.identity = r.mask = r.inRange = r.touching = r.children = -1;
    r.x = r.y = r.viewX = r.viewY = r.previousX = r.previousY = NAN;
    TextTraceDispatch *active = pthread_getspecific(textTraceDispatchKey);
    if (active) { r.activeCall = active->call; r.depth = active->depth; }
    // Only the main thread changes cycle. HID fetch records leave cycle zero,
    // and are joined by hidTime instead of reading a cross-thread cycle value.
    if (pthread_main_np()) r.cycle = textTraceCycle;
    return r;
}

static void textTraceStore(TextTraceRecord r) {
    pthread_mutex_lock(&textTraceLock);
    r.sequence = textTraceWritten;
    textTraceRecords[textTraceWritten++ % TextTraceCapacity] = r;
    pthread_mutex_unlock(&textTraceLock);
}

static uint64_t textTraceCall(void) {
    return __atomic_add_fetch(&textTraceCalls, 1, __ATOMIC_RELAXED);
}

#include "text_input_key_trace.h"

// Runs only on the main queue. The lock covers bounded copies and counters,
// never UIKit queries, object access, formatting, I/O or a call to super.
static void textTraceDump(void) {
    TextTraceRecord batch[TextTraceBatch];
    const uint64_t beginTick = mach_absolute_time();
    uint64_t outputCount = 0, totalLost = 0;
    pthread_mutex_lock(&textTraceLock);
    const uint64_t end = textTraceWritten;
    pthread_mutex_unlock(&textTraceLock);
    for (;;) {
        uint64_t lost = 0;
        size_t count = 0;
        pthread_mutex_lock(&textTraceLock);
        if (textTraceWritten - textTraceRead > TextTraceCapacity) {
            lost = textTraceWritten - textTraceRead - TextTraceCapacity;
            textTraceRead = textTraceWritten - TextTraceCapacity;
        }
        while (count < TextTraceBatch && textTraceRead < end)
            batch[count++] = textTraceRecords[textTraceRead++ % TextTraceCapacity];
        pthread_mutex_unlock(&textTraceLock);
        if (lost) fprintf(stderr,"[text-input-trace] dropped=%llu\n",(unsigned long long)lost);
        totalLost += lost;
        for (size_t i = 0; i < count; ++i) {
            const TextTraceRecord *r = &batch[i];
            if (textTraceKeyDumpRecord(r)) continue;
            static const char hexDigits[] = "0123456789abcdef";
            char textHex[2 * sizeof r->text + 1];
            size_t bytes = r->textLength < sizeof r->text ? r->textLength : sizeof r->text;
            for (size_t j = 0; j < bytes; ++j) {
                unsigned byte = (unsigned char)r->text[j];
                textHex[2*j] = hexDigits[byte >> 4];
                textHex[2*j+1] = hexDigits[byte & 15];
            }
            textHex[2*bytes] = '\0';
            fprintf(stderr,"[text-input-trace] seq=%llu kind=%s tick=%llu thread=%llx call=%llu active=%llu depth=%u cycle=%u object=%llx parent=%llx window=%llx view=%llx window_class=%s view_class=%s context=%u available=%u type=%ld phase=%ld count=%lu hid_time=%llu event_time=%.17g touch_time=%.17g index=%ld identity=%ld mask=%ld range=%ld touching=%ld children=%ld xy=%.17g,%.17g view_xy=%.17g,%.17g previous_xy=%.17g,%.17g frame=%.17g,%.17g,%.17g,%.17g bounds=%.17g,%.17g,%.17g,%.17g replacement_range=%lu,%lu text_bytes=%lu text_hex=%s\n",
                (unsigned long long)r->sequence,r->kind,(unsigned long long)r->tick,
                (unsigned long long)r->thread,(unsigned long long)r->call,
                (unsigned long long)r->activeCall,r->depth,r->cycle,
                (unsigned long long)r->object,(unsigned long long)r->parent,
                (unsigned long long)r->window,(unsigned long long)r->view,
                r->windowClass ? r->windowClass : "none",r->viewClass ? r->viewClass : "none",
                r->context,r->available,(long)r->type,(long)r->phase,(unsigned long)r->count,
                (unsigned long long)r->hidTime,r->eventTime,r->touchTime,
                (long)r->index,(long)r->identity,(long)r->mask,(long)r->inRange,
                (long)r->touching,(long)r->children,r->x,r->y,r->viewX,r->viewY,
                r->previousX,r->previousY,r->frame.origin.x,r->frame.origin.y,
                r->frame.size.width,r->frame.size.height,r->bounds.origin.x,r->bounds.origin.y,
                r->bounds.size.width,r->bounds.size.height,(unsigned long)r->rangeStart,
                (unsigned long)r->rangeLength,(unsigned long)r->textLength,textHex);
        }
        outputCount += count;
        if (!count) break;
    }
    fflush(stderr);
    fprintf(stderr,"[text-input-trace] dump_begin=%llu dump_end=%llu rows=%llu dropped=%llu\n",
            (unsigned long long)beginTick,(unsigned long long)mach_absolute_time(),
            (unsigned long long)outputCount,(unsigned long long)totalLost);
    fflush(stderr);
}

static void textTraceDumpSoon(void) {
    if (textTraceEnabled) dispatch_async(dispatch_get_main_queue(),^{ textTraceDump(); });
}

static void textTraceDelegate(const char *kind, id object, NSRange range, NSString *text) {
    if (!textTraceEnabled) return;
    TextTraceRecord r = textTraceRecord(kind,0);
    r.object = (uintptr_t)(__bridge void *)object;
    r.rangeStart = range.location;
    r.rangeLength = range.length;
    if (text) {
        const char *utf8 = text.UTF8String;
        if (utf8) {
            r.textLength = strlen(utf8);
            size_t bytes = r.textLength < sizeof r.text ? r.textLength : sizeof r.text;
            memcpy(r.text,utf8,bytes);
        }
    }
    textTraceStore(r);
    textTraceDumpSoon();
}

static void textTraceNotification(NSNotification *note, CGRect end) {
    if (!textTraceEnabled) return;
    // Never duplicate the original notification marker in deferred output.
    const char *kind = "kb_other";
    if ([note.name isEqualToString:UIKeyboardWillShowNotification]) kind = "kb_will_show";
    if ([note.name isEqualToString:UIKeyboardDidShowNotification]) kind = "kb_did_show";
    if ([note.name isEqualToString:UIKeyboardWillHideNotification]) kind = "kb_will_hide";
    if ([note.name isEqualToString:UIKeyboardDidHideNotification]) kind = "kb_did_hide";
    TextTraceRecord r = textTraceRecord(kind,0);
    r.frame = end;
    textTraceStore(r);
    textTraceDumpSoon();
}

static void textTraceSnapshotHID(CFTypeRef event, CFTypeRef parent, uint64_t call, const char *kind) {
    TextTraceRecord r = textTraceRecord(kind,call);
    r.object = (uintptr_t)event;
    r.parent = (uintptr_t)parent;
    if (!event) { textTraceStore(r); return; }
    if (textTraceHID.timestamp) r.hidTime = textTraceHID.timestamp(event);
    if (textTraceHID.type) r.type = textTraceHID.type(event);
    if (textTraceHID.children) {
        CFArrayRef children = textTraceHID.children(event);
        r.children = children ? CFArrayGetCount(children) : 0;
    }
    if (r.type == 11) {
        const uint32_t digitizer = 11u << 16;
        if (textTraceHID.floating) {
            r.x = textTraceHID.floating(event,digitizer);
            r.y = textTraceHID.floating(event,digitizer+1);
        }
        if (textTraceHID.integer) {
            r.index = textTraceHID.integer(event,digitizer+5);
            r.identity = textTraceHID.integer(event,digitizer+6);
            r.mask = textTraceHID.integer(event,digitizer+7);
            r.inRange = textTraceHID.integer(event,digitizer+8);
            r.touching = textTraceHID.integer(event,digitizer+9);
        }
    }
    textTraceStore(r);
}

static void textTraceSnapshotEvent(UIEvent *event, uint64_t call, const char *kind) {
    TextTraceRecord r = textTraceRecord(kind,call);
    r.object = (uintptr_t)(__bridge void *)event;
    r.type = event.type;
    r.eventTime = event.timestamp;
    NSSet<UITouch *> *touches = event.type == UIEventTypeTouches ? event.allTouches : nil;
    r.count = touches.count;
    textTraceStore(r);
    NSUInteger recorded = 0;
    for (UITouch *touch in touches) {
        if (recorded++ == TextTraceChildren) break;
        TextTraceRecord t = textTraceRecord(kind,call);
        t.parent = r.object;
        t.object = (uintptr_t)(__bridge void *)touch;
        t.eventTime = r.eventTime;
        t.touchTime = touch.timestamp;
        t.phase = touch.phase;
        t.type = touch.type;
        UIWindow *window = touch.window;
        UIView *view = touch.view;
        t.window = (uintptr_t)(__bridge void *)window;
        t.view = (uintptr_t)(__bridge void *)view;
        t.windowClass = window ? class_getName(object_getClass(window)) : NULL;
        t.viewClass = view ? class_getName(object_getClass(view)) : NULL;
        if (window) {
            t.frame = window.frame;
            t.bounds = window.bounds;
            if ([window respondsToSelector:@selector(_contextId)]) t.context = window._contextId;
            CGPoint point = [touch locationInView:window];
            CGPoint previous = [touch previousLocationInView:window];
            t.x = point.x; t.y = point.y;
            t.previousX = previous.x; t.previousY = previous.y;
        }
        if (view) {
            CGPoint point = [touch locationInView:view];
            t.viewX = point.x; t.viewY = point.y;
        }
        textTraceStore(t);
    }
}

@interface TextInputTraceApplication : UIApplication
@end
@implementation TextInputTraceApplication
- (void)_enqueueHIDEvent:(CFTypeRef)event {
    const uint64_t call = textTraceCall();
    textTraceSnapshotHID(event,NULL,call,"hid_enter");
    if (event && textTraceHID.children) {
        CFArrayRef children = textTraceHID.children(event);
        CFIndex total = children ? CFArrayGetCount(children) : 0;
        CFIndex count = total < TextTraceChildren ? total : TextTraceChildren;
        for (CFIndex i = 0; i < count; ++i)
            textTraceSnapshotHID(CFArrayGetValueAtIndex(children,i),event,call,"hid_child");
    }
    [super _enqueueHIDEvent:event];
    TextTraceRecord r = textTraceRecord("hid_return",call);
    r.object = (uintptr_t)event;
    textTraceStore(r);
}
- (void)sendEvent:(UIEvent *)event {
    const uint64_t call = textTraceCall();
    TextTraceDispatch *previous = pthread_getspecific(textTraceDispatchKey);
    TextTraceDispatch current = {call, previous ? previous->depth+1 : 1};
    pthread_setspecific(textTraceDispatchKey,&current);
    @try {
        textTraceSnapshotEvent(event,call,"ui_enter");
        [super sendEvent:event];
        textTraceSnapshotEvent(event,call,"ui_return");
    } @finally {
        pthread_setspecific(textTraceDispatchKey,previous);
    }
}
@end

static NSString *textTracePrincipalClass(void) {
    const char *flag = getenv("IPA_TEXT_INPUT_TRACE");
    if (!flag || strcmp(flag,"1")) return nil;
    int error = pthread_key_create(&textTraceDispatchKey,NULL);
    if (error) {
        fprintf(stderr,"[text-input-trace] unavailable=pthread_key_create error=%d\n",error);
        return nil;
    }
    void *io = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit",RTLD_LAZY);
    if (io) {
        textTraceHID.timestamp = (uint64_t (*)(CFTypeRef))dlsym(io,"IOHIDEventGetTimeStamp");
        textTraceHID.children = (CFArrayRef (*)(CFTypeRef))dlsym(io,"IOHIDEventGetChildren");
        textTraceHID.type = (uint32_t (*)(CFTypeRef))dlsym(io,"IOHIDEventGetType");
        textTraceHID.integer = (CFIndex (*)(CFTypeRef,uint32_t))dlsym(io,"IOHIDEventGetIntegerValue");
        textTraceHID.floating = (double (*)(CFTypeRef,uint32_t))dlsym(io,"IOHIDEventGetFloatValue");
    }
    textTraceAvailable = ((unsigned)(textTraceHID.timestamp != NULL)) |
                         ((unsigned)(textTraceHID.children != NULL) << 1) |
                         ((unsigned)(textTraceHID.type != NULL) << 2) |
                         ((unsigned)(textTraceHID.integer != NULL) << 3) |
                         ((unsigned)(textTraceHID.floating != NULL) << 4);
    textTraceEnabled = YES;
    textTraceKeyInstall();
    mach_timebase_info_data_t timebase = {0};
    kern_return_t timebaseResult = mach_timebase_info(&timebase);
    fprintf(stderr,"[text-input-trace] enabled=1 capacity=%u child_limit=%u getters=%u timebase_result=%d numer=%u denom=%u\n",
            (unsigned)TextTraceCapacity,(unsigned)TextTraceChildren,textTraceAvailable,timebaseResult,timebase.numer,timebase.denom);
    fflush(stderr);
    // The original external deadline stays unchanged. This diagnostic-only
    // flush preserves a stalled final event before the 180 s process limit.
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,150LL*NSEC_PER_SEC),dispatch_get_main_queue(),^{ textTraceDump(); });
    return NSStringFromClass(TextInputTraceApplication.class);
}
