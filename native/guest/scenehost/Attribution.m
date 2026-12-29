// The ad attribution service of promotedcontentd (com.apple.ap.promotedcontent.attributionservice).
//
// 21D61 +[AAAttribution attributionTokenWithError:] (AdServices 0x215181000) asks it for a token and waits: 1.5 seconds on
// the main thread, 10 seconds on others. The advertising libraries of many Apps call it as they start. A token is signed
// with the keys of a real device, and promotedcontentd answers at once when it cannot make one: -[APAttributionReceiver
// _continueAttribution:token:cached:requestTimestamp:error:constructionWithCompletionHandler:], usr/libexec/promotedcontentd
// 0x10005e700, error 2 "Error generating token". That is the answer to every App here.
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>

static NSString* const kAttributionService = @"com.apple.ap.promotedcontent.attributionservice";
enum { kInternalError = 2 }; // AAAttributionErrorCodeInternalError

@interface NSObject (IPAAttributionResult)
- (instancetype)initWithError:(NSError*)error; // AAAttributionResult
@end

@interface IPAAttribution : NSObject <NSXPCListenerDelegate>
@end

@implementation IPAAttribution {
    NSString* _domain;
}
- (BOOL)listener:(NSXPCListener*)listener shouldAcceptNewConnection:(NSXPCConnection*)connection {
    void* image = dlopen("/System/Library/Frameworks/AdServices.framework/AdServices", RTLD_NOW);
    void** domain = image ? dlsym(image, "AAAttributionErrorDomain") : NULL;
    Protocol* protocol = objc_getProtocol("AAAttribution_XPC");
    if (!domain || !protocol) return NO;
    _domain = (__bridge NSString*)*domain;
    connection.exportedInterface = [NSXPCInterface interfaceWithProtocol:protocol];
    connection.exportedObject = self;
    [connection resume];
    return YES;
}

- (void)attributionTokenRequestTimestamp:(NSDate*)time completionHandler:(void (^)(id result))reply {
    NSError* error = [NSError errorWithDomain:_domain code:kInternalError
                                     userInfo:@{NSLocalizedDescriptionKey: @"Error generating token"}];
    reply([[objc_getClass("AAAttributionResult") alloc] initWithError:error]);
}

// How long the App waited, for the statistics of Apple. The App closes the connection when it is answered (0x215181f74).
- (void)attributionAnalytics:(NSDate*)start end:(NSDate*)end Handler:(void (^)(BOOL, NSError*))reply {
    reply(YES, nil);
}
@end

void ipa_start_attribution(void) {
    static NSXPCListener* listener;
    static IPAAttribution* attribution;
    attribution = [IPAAttribution new];
    listener = ((id (*)(id, SEL, id))objc_msgSend)([NSXPCListener alloc], sel_registerName("initWithMachServiceName:"), kAttributionService);
    listener.delegate = attribution;
    [listener resume];
}
