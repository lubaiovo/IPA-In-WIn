// Who copies and who pastes (pasted, 21D61 Pasteboard.framework/Support/pasted).
//
// pasted lets an App have what the App itself copied, and asks the user for everything else. It compares the clients
// of the two calls (-[PBPasteAuthority isPasteNativeForPasteboard:auditTokenInfo:] 0x100009040, 0x1000124d0): the
// persistent identifiers of their LaunchServices records, or without records their bundle identifiers. The record
// comes from lsd (0x100011cf4), which does not run here, so both clients were nobody: the App was asked about its own
// text, nobody could answer, and every paste and every pasteboard with a name failed.
//
// Without a record the identifier is read from the signature of the client, with the call that pasted makes itself for
// clients with com.apple.Pasteboard.trusted-bundle-layout (0x100011e70). What pasted allows does not change.
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <mach/mach.h>

extern uint64_t ipa_bridge(uint64_t, uint64_t, uint64_t, uint64_t);

@interface NSObject (IPAPasteClient)
- (audit_token_t)auditToken;
- (void)setTeamID:(NSString *)team;
@end

static CFTypeRef (*createTask)(CFAllocatorRef, audit_token_t);
static int (*copyIdentifiers)(CFTypeRef, CFStringRef *, CFStringRef *);
static void (*setBundle)(id, SEL, NSString *);

// 0x100011fe0 sets the token, 0x100011ff8 the team and 0x100012004 the bundle identifier, in this order.
static void setBundleID(id client, SEL command, NSString *bundle) {
    CFStringRef identifier = NULL, team = NULL;
    if (!bundle) {
        CFTypeRef task = createTask(NULL, [client auditToken]);
        if (task && copyIdentifiers(task, &identifier, &team) && identifier) {
            bundle = (__bridge NSString *)identifier;
            [client setTeamID:(__bridge NSString *)team];
        }
        if (task) CFRelease(task);
    }
    setBundle(client, command, bundle);
    if (identifier) CFRelease(identifier);
    if (team) CFRelease(team);
}

// A pasteboard with a name is only served while the device is unlocked (0x10000b4a0, 0x10000c110). The lock state comes
// from the AppleKeyStore driver (21D61 MobileKeyBag __get_device_lock_state 0x1b762e84c), which is not implemented, and
// pasted takes the error for a locked device. This device has no passcode, which is state 3 (kMobileKeyBagDisabled).
extern int MKBGetDeviceLockState(CFDictionaryRef options);
static int deviceLockState(CFDictionaryRef options) {
    const int state = MKBGetDeviceLockState(options);
    return state < 0 ? 3 : state;
}
__attribute__((used, section("__DATA,__interpose")))
static const struct { const void *replacement; const void *original; } deviceLockBinding = {
    (const void *)deviceLockState, (const void *)MKBGetDeviceLockState
};

void ipa_install_paste_client(void) {
    void *security = dlopen("/System/Library/Frameworks/Security.framework/Security", RTLD_LAZY);
    void *support = dlopen("/System/Library/PrivateFrameworks/AppSupport.framework/AppSupport", RTLD_LAZY);
    createTask = security ? dlsym(security, "SecTaskCreateWithAuditToken") : NULL;
    copyIdentifiers = support ? dlsym(support, "CPCopyBundleIdentifierAndTeamFromSecTaskRef") : NULL;
    Class client = objc_lookUpClass("PBAuditTokenInfo");
    Method method = class_getInstanceMethod(client, @selector(setBundleID:));
    if (!createTask || !copyIdentifiers || !method || ![client instancesRespondToSelector:@selector(auditToken)] ||
        ![client instancesRespondToSelector:@selector(setTeamID:)]) {
        ipa_bridge(2, (uintptr_t)"-[PBAuditTokenInfo setBundleID:]", 0, 0);
        return;
    }
    setBundle = (void (*)(id, SEL, NSString *))method_getImplementation(method);
    method_setImplementation(method, (IMP)setBundleID);
}
