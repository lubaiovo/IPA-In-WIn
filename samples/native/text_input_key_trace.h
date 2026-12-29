// Included after the shared TextTraceRecord/ring helpers in text_input_trace.h.
// This instruments the owned sample only. It never changes Apple cache bytes.
#pragma once

#if defined(INPUT_TRACE_DIAGNOSTIC)

// Local iPhone16,2 21D61 UIKitCore method lists and disassembly establish these
// ABIs. Addresses are evidence only, never used as patch or dispatch targets.
// UIKeyboardTouchInfo setKey: 0x18ab1ceec, v24@0:8@16.
// UIKeyboardLayoutStar createKeyEventForStringAction:forKey:touchInfo:inputFlags:
//   0x18ab2f894, @44@0:8@16@24@32i40. inputFlags is int, not NSInteger.
// UIKeyboardLayoutStar keyHitTest: 0x18ab2e828, @32@0:8{CGPoint=dd}16.
// Getters touch 0x18ab1cecc and key 0x18ab1cee4 have @16@0:8.
// touch reads the last object of the stored touch array, key loads its field.
// representedString has nontrivial string-selection logic, so no extra call
// to that getter is made. Runtime encodings must also match exactly.
typedef void (*TextKeySetImplementation)(id,SEL,id);
typedef id (*TextKeyCreateImplementation)(id,SEL,id,id,id,int);
typedef id (*TextKeyHitImplementation)(id,SEL,CGPoint);
typedef id (*TextKeyGetterImplementation)(id,SEL);

static TextKeySetImplementation textKeyOriginalSet;
static TextKeyCreateImplementation textKeyOriginalCreate;
static TextKeyHitImplementation textKeyOriginalHit;
static TextKeyGetterImplementation textKeyTouchGetter, textKeyKeyGetter;
static Class textKeyInfoClass, textKeyStringClass;
static SEL textKeyTouchSelector, textKeyKeySelector;
static BOOL textKeyInstalled;
static __thread unsigned textKeySnapshotDepth;
static __thread uint64_t textKeyActiveCall;

static uintptr_t textKeyIdentity(id value) {
    return (uintptr_t)(__bridge void *)value;
}

static BOOL textKeyHasClass(id object, Class expected) {
    if (!object || !expected) return NO;
    for (Class actual = object_getClass(object); actual; actual = class_getSuperclass(actual))
        if (actual == expected) return YES;
    return NO;
}

// A subclass with an unverified getter override is left opaque. Diagnostic
// reads only call the exact simple getter implementation checked at startup.
static BOOL textKeyCanRead(id object, Class expected, SEL selector, IMP getter) {
    if (!textKeyHasClass(object,expected)) return NO;
    Method method = class_getInstanceMethod(object_getClass(object),selector);
    return method && method_getImplementation(method) == getter;
}

static void textKeyCopyString(id string, uint16_t *units, unsigned *count, int64_t *length) {
    *count = 0;
    *length = -1;
    if (!textKeyHasClass(string,textKeyStringClass)) return;
    // Bounded UTF-16 avoids an unbounded UTF8String conversion or description.
    // The record owns only these units, so deferred output holds no object.
    CFStringRef value = (__bridge CFStringRef)string;
    CFIndex total = CFStringGetLength(value);
    if (total < 0) return;
    CFIndex copied = total < 48 ? total : 48;
    if (copied) CFStringGetCharacters(value,CFRangeMake(0,copied),(UniChar *)units);
    *count = (unsigned)copied;
    *length = (int64_t)total;
}

static TextTraceRecord textKeyRecord(const char *kind, uint64_t call, uint64_t parent) {
    TextTraceRecord r = textTraceRecord(kind,call);
    r.keyTrace = 1;
    r.keyParentCall = parent;
    r.keyStringLength = -1;
    return r;
}

static void textKeyReadInfo(TextTraceRecord *r, id info, BOOL readKey) {
    r->keyInfo = textKeyIdentity(info);
    if (textKeyCanRead(info,textKeyInfoClass,textKeyTouchSelector,(IMP)textKeyTouchGetter)) {
        id touch = textKeyTouchGetter(info,textKeyTouchSelector);
        r->keyTouch = textKeyIdentity(touch);
        r->keyKnown |= 1;
    }
    if (readKey && textKeyCanRead(info,textKeyInfoClass,textKeyKeySelector,(IMP)textKeyKeyGetter)) {
        r->keyNew = textKeyIdentity(textKeyKeyGetter(info,textKeyKeySelector));
        r->keyKnown |= 2;
    }
}

static void textKeySet(id self, SEL command, id key) {
    if (textKeySnapshotDepth) {
        textKeyOriginalSet(self,command,key);
        return;
    }
    const uint64_t call = textTraceCall();
    const uint64_t previous = textKeyActiveCall;
    TextTraceRecord r = textKeyRecord("key_set_enter",call,previous);
    r.object = textKeyIdentity(self);
    ++textKeySnapshotDepth;
    @try {
        textKeyReadInfo(&r,self,NO);
        if (textKeyCanRead(self,textKeyInfoClass,textKeyKeySelector,(IMP)textKeyKeyGetter)) {
            r.keyOld = textKeyIdentity(textKeyKeyGetter(self,textKeyKeySelector));
            r.keyKnown |= 2;
        }
        r.keyNew = textKeyIdentity(key);
    } @catch (id exception) {
        (void)exception;
        r.keyKnown |= 0x80000000u;
    } @finally {
        --textKeySnapshotDepth;
    }
    textTraceStore(r);
    textKeyActiveCall = call;
    @try {
        textKeyOriginalSet(self,command,key);
    } @finally {
        textKeyActiveCall = previous;
    }
    TextTraceRecord returned = textKeyRecord("key_set_return",call,previous);
    returned.object = textKeyIdentity(self);
    returned.keyInfo = textKeyIdentity(self);
    returned.keyNew = textKeyIdentity(key);
    textTraceStore(returned);
}

static id textKeyCreate(id self, SEL command, id string, id key, id info, int flags) {
    if (textKeySnapshotDepth) return textKeyOriginalCreate(self,command,string,key,info,flags);
    const uint64_t call = textTraceCall();
    const uint64_t previous = textKeyActiveCall;
    TextTraceRecord r = textKeyRecord("key_create_enter",call,previous);
    r.object = textKeyIdentity(self);
    r.keyNominal = textKeyIdentity(key);
    r.keyFlags = flags;
    ++textKeySnapshotDepth;
    @try {
        // The original four-argument method itself uses info.key, ignoring
        // the nominal key when forwarding to its three-argument method.
        textKeyReadInfo(&r,info,YES);
        textKeyCopyString(string,r.keyString,&r.keyStringCount,&r.keyStringLength);
        if (r.keyStringLength >= 0) r.keyKnown |= 8;
    } @catch (id exception) {
        (void)exception;
        r.keyKnown |= 0x80000000u;
    } @finally {
        --textKeySnapshotDepth;
    }
    textTraceStore(r);
    textKeyActiveCall = call;
    id result = nil;
    @try {
        result = textKeyOriginalCreate(self,command,string,key,info,flags);
    } @finally {
        textKeyActiveCall = previous;
    }
    TextTraceRecord returned = textKeyRecord("key_create_return",call,previous);
    returned.object = textKeyIdentity(self);
    returned.keyInfo = textKeyIdentity(info);
    returned.keyResult = textKeyIdentity(result);
    textTraceStore(returned);
    return result;
}

static id textKeyHit(id self, SEL command, CGPoint point) {
    if (textKeySnapshotDepth) return textKeyOriginalHit(self,command,point);
    const uint64_t call = textTraceCall();
    const uint64_t previous = textKeyActiveCall;
    TextTraceRecord r = textKeyRecord("key_hit_enter",call,previous);
    r.object = textKeyIdentity(self);
    r.x = point.x;
    r.y = point.y;
    textTraceStore(r);
    textKeyActiveCall = call;
    id result = nil;
    @try {
        result = textKeyOriginalHit(self,command,point);
    } @finally {
        textKeyActiveCall = previous;
    }
    TextTraceRecord returned = textKeyRecord("key_hit_return",call,previous);
    returned.object = textKeyIdentity(self);
    returned.x = point.x;
    returned.y = point.y;
    returned.keyNew = textKeyIdentity(result);
    textTraceStore(returned);
    return result;
}

static Method textKeyCheckedMethod(Class cls, const char *name, const char *encoding) {
    if (!cls) return NULL;
    Method method = class_getInstanceMethod(cls,sel_registerName(name));
    if (!method) return NULL;
    const char *actual = method_getTypeEncoding(method);
    return actual && !strcmp(actual,encoding) ? method : NULL;
}

#ifdef INPUT_TRACE_HIT_PATH
// 21D61 keyHitTestWithoutCharging: (0x18ab2e758) tries an active variant
// view, then a containing key and finally a nearest key, in that order.
// Observe only calls made by UIKit itself. Do not probe hit testing twice.
static const char *const textHitSelectors[] = {
    "keyViewHitTestForPoint:", "keyHitTestContainingPoint:", "keyHitTestClosestToPoint:"
};
static const char *const textHitTypes[] = {"key_variant", "key_containing", "key_closest"};
static TextKeyHitImplementation textHitOriginals[3];
static SEL textHitCommands[3];
static id textHitBranch(id self, SEL command, CGPoint point) {
    unsigned i = command == textHitCommands[0] ? 0 : command == textHitCommands[1] ? 1 : 2;
    id key = textHitOriginals[i](self, command, point);
    if (textKeyActiveCall && !textKeySnapshotDepth) {
        TextTraceRecord r = textKeyRecord(textHitTypes[i], textTraceCall(), textKeyActiveCall);
        r.object = textKeyIdentity(self);
        r.x = point.x;
        r.y = point.y;
        r.keyNew = textKeyIdentity(key);
        textTraceStore(r);
    }
    return key;
}
#endif

static void textTraceKeyInstall(void) {
    if (textKeyInstalled) return;
    const char *keys = getenv("IPA_TEXT_INPUT_KEYS");
    const char *trace = getenv("IPA_TEXT_INPUT_TRACE");
    if (!textTraceEnabled || !keys || strcmp(keys,"1") || !trace || strcmp(trace,"1")) return;
    Class layout = objc_getClass("UIKeyboardLayoutStar");
    textKeyInfoClass = objc_getClass("UIKeyboardTouchInfo");
    textKeyStringClass = objc_getClass("NSString");
    Method setter = textKeyCheckedMethod(textKeyInfoClass,"setKey:","v24@0:8@16");
    Method creator = textKeyCheckedMethod(layout,"createKeyEventForStringAction:forKey:touchInfo:inputFlags:","@44@0:8@16@24@32i40");
    Method hit = textKeyCheckedMethod(layout,"keyHitTest:","@32@0:8{CGPoint=dd}16");
    Method touch = textKeyCheckedMethod(textKeyInfoClass,"touch","@16@0:8");
    Method key = textKeyCheckedMethod(textKeyInfoClass,"key","@16@0:8");
    if (!setter || !creator || !hit || !touch || !key || !textKeyStringClass) {
        fprintf(stderr,"[text-input-keys] enabled=0 reason=class_or_abi setter=%u creator=%u hit=%u touch=%u key=%u string_class=%u\n",
                setter!=NULL,creator!=NULL,hit!=NULL,touch!=NULL,key!=NULL,textKeyStringClass!=Nil);
        return;
    }
    textKeyTouchSelector = method_getName(touch);
    textKeyKeySelector = method_getName(key);
    textKeyTouchGetter = (TextKeyGetterImplementation)method_getImplementation(touch);
    textKeyKeyGetter = (TextKeyGetterImplementation)method_getImplementation(key);
    textKeyOriginalSet = (TextKeySetImplementation)method_getImplementation(setter);
    textKeyOriginalCreate = (TextKeyCreateImplementation)method_getImplementation(creator);
    textKeyOriginalHit = (TextKeyHitImplementation)method_getImplementation(hit);
#ifdef INPUT_TRACE_HIT_PATH
    for (unsigned i = 0; i < 3; ++i) {
        Method branch = textKeyCheckedMethod(layout,textHitSelectors[i],"@32@0:8{CGPoint=dd}16");
        if (!branch) {
            fprintf(stderr,"[text-input-keys] enabled=0 reason=hit_path_abi index=%u\n",i);
            return;
        }
        textHitCommands[i] = method_getName(branch);
        textHitOriginals[i] = (TextKeyHitImplementation)method_getImplementation(branch);
    }
    for (unsigned i = 0; i < 3; ++i)
        class_replaceMethod(layout,textHitCommands[i],(IMP)textHitBranch,"@32@0:8{CGPoint=dd}16");
    fprintf(stderr,"[text-input-keys] hit_path=1 methods=3\n");
#endif
    // Install on the exact classes, leaving unrelated setKey: methods alone.
    class_replaceMethod(textKeyInfoClass,method_getName(setter),(IMP)textKeySet,method_getTypeEncoding(setter));
    class_replaceMethod(layout,method_getName(creator),(IMP)textKeyCreate,method_getTypeEncoding(creator));
    class_replaceMethod(layout,method_getName(hit),(IMP)textKeyHit,method_getTypeEncoding(hit));
    textKeyInstalled = YES;
    fprintf(stderr,"[text-input-keys] enabled=1 version=1 hooks=3 string_units=48 shared_capacity=%u\n",(unsigned)TextTraceCapacity);
}

static BOOL textTraceKeyDumpRecord(const TextTraceRecord *r) {
    if (!r->keyTrace) return NO;
    static const char hexDigits[] = "0123456789abcdef";
    char stringHex[4 * (sizeof r->keyString / sizeof r->keyString[0]) + 1];
    size_t units = r->keyStringCount;
    if (units > sizeof r->keyString / sizeof r->keyString[0])
        units = sizeof r->keyString / sizeof r->keyString[0];
    for (size_t i = 0; i < units; ++i) {
        unsigned unit = r->keyString[i];
        stringHex[4*i] = hexDigits[(unit >> 12) & 15];
        stringHex[4*i+1] = hexDigits[(unit >> 8) & 15];
        stringHex[4*i+2] = hexDigits[(unit >> 4) & 15];
        stringHex[4*i+3] = hexDigits[unit & 15];
    }
    stringHex[4*units] = '\0';
    fprintf(stderr,"[text-input-keys] seq=%llu kind=%s tick=%llu thread=%llx call=%llu active=%llu depth=%u cycle=%u parent_call=%llu object=%llx info=%llx touch=%llx old_key=%llx key=%llx nominal_key=%llx result=%llx known=%u flags=%d xy=%.17g,%.17g string_units=%lld string_copied=%u string_truncated=%u string_utf16=%s\n",
            (unsigned long long)r->sequence,r->kind,(unsigned long long)r->tick,
            (unsigned long long)r->thread,(unsigned long long)r->call,
            (unsigned long long)r->activeCall,r->depth,r->cycle,(unsigned long long)r->keyParentCall,
            (unsigned long long)r->object,(unsigned long long)r->keyInfo,(unsigned long long)r->keyTouch,
            (unsigned long long)r->keyOld,(unsigned long long)r->keyNew,(unsigned long long)r->keyNominal,
            (unsigned long long)r->keyResult,r->keyKnown,(int)r->keyFlags,r->x,r->y,
            (long long)r->keyStringLength,r->keyStringCount,
            (unsigned)(r->keyStringLength>(int64_t)r->keyStringCount),stringHex);
    return YES;
}

#else
static void textTraceKeyInstall(void) {}
static BOOL textTraceKeyDumpRecord(const TextTraceRecord *r) { (void)r; return NO; }
#endif
