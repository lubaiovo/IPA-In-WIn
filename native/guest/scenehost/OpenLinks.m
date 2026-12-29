// The open service of lsd (com.apple.lsd.open): links an App hands to another App.
//
// UIApplication's canOpenURL: and openURL:options:completionHandler: end in 21D61 CoreServices
// (-[LSApplicationWorkspace isApplicationAvailableToOpenURLCommon:includePrivateURLSchemes:error:] 0x187c0b4fc,
// _LSDOpenProtocol), which asks lsd for the App of the link. Here no other App is installed. What Safari, Mail and the
// App Store would show opens in the browser or the mail program of the PC, by default the one the user chose there. The
// schemes of the App itself come back to it; every other scheme gets the answer of a device without that App.
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include "../shim/service_bridge.h"

static NSString* const kOpenService = @"com.apple.lsd.open";

@interface NSObject (IPAOpenService)
+ (NSXPCInterface*)XPCInterface; // _LSDOpenService
@end

// kLSApplicationNotFoundErr, LSInfo.h
static NSError* no_app(void) { return [NSError errorWithDomain:NSOSStatusErrorDomain code:-10814 userInfo:nil]; }

// The link for the PC: what a system App of iOS opens and Windows has a program for. A page of the App Store is a page
// of apps.apple.com too.
static NSURL* pc_link(NSURL* url) {
    NSString* scheme = url.scheme.lowercaseString;
    if ([@[ @"http", @"https" ] containsObject:scheme]) return url.host.length ? url : nil;
    if ([scheme isEqual:@"mailto"]) return url;
    if (![@[ @"itms", @"itmss", @"itms-apps", @"itms-appss" ] containsObject:scheme]) return nil;
    NSString* host = url.host.lowercaseString;
    if (![host isEqual:@"apple.com"] && ![host hasSuffix:@".apple.com"]) return nil;
    NSURLComponents* page = [NSURLComponents componentsWithURL:url resolvingAgainstBaseURL:YES];
    page.scheme = @"https";
    return page.URL;
}

// A scheme the App declares. lsd lets it ask for these without LSApplicationQueriesSchemes: the claims of an App join its
// list of schemes when it is registered (-[LSBundleRecordBuilder ...] 0x187c338b4).
NSDictionary* ipa_app_info(void);
void ipa_open_in_app(NSURL* url, void (^done)(NSError* error));

static BOOL own_scheme(NSURL* url) {
    static NSSet* schemes;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSMutableSet* all = [NSMutableSet set];
        NSArray* types = ipa_app_info()[@"CFBundleURLTypes"];
        if ([types isKindOfClass:NSArray.class])
            for (NSDictionary* type in types) {
                NSArray* names = [type isKindOfClass:NSDictionary.class] ? type[@"CFBundleURLSchemes"] : nil;
                if (![names isKindOfClass:NSArray.class]) continue;
                for (NSString* name in names)
                    if ([name isKindOfClass:NSString.class]) [all addObject:name.lowercaseString];
            }
        schemes = all;
    });
    return url.scheme && [schemes containsObject:url.scheme.lowercaseString];
}

static BOOL open_on_pc(NSURL* url) {
    NSData* link = [pc_link(url).absoluteString dataUsingEncoding:NSASCIIStringEncoding];
    register uint64_t x0 __asm__("x0") = (uintptr_t)link.bytes;
    register uint64_t x1 __asm__("x1") = link.length;
    register uint64_t x16 __asm__("x16") = IPAOpenLink;
    if (!link.length) return NO;
    __asm__ volatile("svc #0x1338" : "+r"(x0) : "r"(x1), "r"(x16) : "memory");
    return x0 == 1;
}

typedef void (^Reply)(BOOL done, NSError* error);

@interface IPALinkOpener : NSObject <NSXPCListenerDelegate>
@end

@implementation IPALinkOpener
- (BOOL)listener:(NSXPCListener*)listener shouldAcceptNewConnection:(NSXPCConnection*)connection {
    connection.exportedInterface = [objc_getClass("_LSDOpenService") XPCInterface];
    connection.exportedObject = self;
    [connection resume];
    return YES;
}

- (void)canOpenURL:(NSURL*)url publicSchemes:(BOOL)public privateSchemes:(BOOL)private completionHandler:(Reply)reply {
    const BOOL can = pc_link(url) != nil || own_scheme(url);
    reply(can, can ? nil : no_app());
}

- (void)openURL:(NSURL*)url fileHandle:(NSFileHandle*)file options:(NSDictionary*)options completionHandler:(Reply)reply {
    if (!file && !pc_link(url) && own_scheme(url)) {
        ipa_open_in_app(url, ^(NSError* error) { reply(!error, error); });
        return;
    }
    const BOOL opened = !file && open_on_pc(url);
    reply(opened, opened ? nil : no_app());
}

- (void)getURLOverrideForURL:(NSURL*)url completionHandler:(void (^)(NSURL*, NSError*))reply { reply(url, nil); }
- (void)getiCloudHostNamesWithCompletionHandler:(void (^)(NSSet*))reply { reply([NSSet set]); }
- (void)updateRestrictionKnowledgeWithCompletionHandler:(Reply)reply { reply(NO, no_app()); }
- (void)failedToOpenApplication:(NSString*)app withURL:(NSURL*)url completionHandler:(Reply)reply { reply(NO, no_app()); }
- (void)openAppLink:(id)link state:(id)state completionHandler:(Reply)reply { reply(NO, no_app()); }
- (void)openApplicationWithIdentifier:(NSString*)app options:(NSDictionary*)options useClientProcessHandle:(BOOL)handle
                    completionHandler:(Reply)reply {
    reply(NO, no_app());
}
- (void)openUserActivityWithUniqueIdentifier:(NSUUID*)activity activityData:(NSData*)data activityType:(NSString*)type
                            bundleIdentifier:(NSString*)app options:(NSDictionary*)options completionHandler:(Reply)reply {
    reply(NO, no_app());
}
- (void)performOpenOperationWithURL:(NSURL*)url fileHandle:(NSFileHandle*)file bundleIdentifier:(NSString*)app
                 documentIdentifier:(NSString*)document isContentManaged:(BOOL)managed
                   sourceAuditToken:(const void*)token userInfo:(NSDictionary*)info options:(NSDictionary*)options
                           delegate:(id)delegate completionHandler:(Reply)reply {
    reply(NO, no_app());
}
@end

void ipa_start_open_links(void) {
    dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_NOW);
    static NSXPCListener* listener;
    static IPALinkOpener* opener;
    opener = [IPALinkOpener new];
    listener = ((id (*)(id, SEL, id))objc_msgSend)([NSXPCListener alloc], sel_registerName("initWithMachServiceName:"), kOpenService);
    listener.delegate = opener;
    [listener resume];
}
