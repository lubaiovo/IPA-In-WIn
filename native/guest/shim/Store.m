// The App Store service behind StoreKit, for a device that no Apple account is signed in on.
//
// storekitd answers StoreKit on a device. It does not run here, so products, purchases, restores and receipts ended with
// NSCocoaErrorDomain 4099, which -[SKPaymentQueue ...] and SKProductsRequest hand to the App as it is: _SKErrorFromNSError
// (21D61 StoreKit 0x1b068c978) translates only errors of the store. No App expects that domain from StoreKit.
//
// A purchase needs an account and the App Store's own signing of its requests. This device has neither, and it must not pretend
// that something was bought. For a request without an account storekitd has an error, "No active account", ASDErrorDomain 509
// (-[LoadInAppReceiptsTask main] 0x100006878, -[LoadSubscriptionStatusTask main] 0x100060228). StoreKit translates it, like all
// codes that it has no better word for, to SKErrorDomain 0, SKErrorUnknown, with its localized text and the original error as
// NSUnderlyingErrorKey. That is what an App gets on a phone whose store cannot be used.
//
// The transactions, subscriptions and receipts of this device are an empty list, which needs no account.
#import <Foundation/Foundation.h>
#import <objc/runtime.h>

#include "local_service.h"

extern const char *_protocol_getMethodTypeEncoding(Protocol *protocol, SEL selector, BOOL required, BOOL instance);

@interface NSObject (IPAStore)
+ (NSXPCInterface *)_storeKitServiceInterface;
@end

static NSError *noActiveAccount(void) {
    return [NSError errorWithDomain:@"ASDErrorDomain" code:509 userInfo:@{NSLocalizedDescriptionKey : @"No active account"}];
}

static const char *types(SEL selector) { // with the types of a reply block, @?<v@?@"NSArray"@"NSError">
    Protocol *service = objc_getProtocol("ServiceProtocol");
    return service ? _protocol_getMethodTypeEncoding(service, selector, YES, YES) : NULL;
}

// Every request of ServiceProtocol that has no method below is answered with the error.
@interface IPAStoreService : NSObject
@end

@implementation IPAStoreService
- (BOOL)respondsToSelector:(SEL)selector { return [super respondsToSelector:selector] || types(selector); }
- (NSMethodSignature *)methodSignatureForSelector:(SEL)selector {
    const char *all = types(selector);
    return all ? [NSMethodSignature signatureWithObjCTypes:all] : [super methodSignatureForSelector:selector];
}
- (void)forwardInvocation:(NSInvocation *)request {
    const char *start = strstr(types(request.selector), "@?<"), *end = start ? strchr(start, '>') : NULL;
    if (!end) return; // the client does not wait for an answer
    NSString *reply = [[NSString alloc] initWithBytes:start + 3 length:end - start - 3 encoding:NSUTF8StringEncoding];
    __unsafe_unretained id block = nil;
    [request getArgument:&block atIndex:request.methodSignature.numberOfArguments - 1];
    NSInvocation *answer = [NSInvocation invocationWithMethodSignature:[NSMethodSignature signatureWithObjCTypes:reply.UTF8String]];
    // nil, NO and 0 but for the error. The result and the block itself come first: v@?
    NSError *error = noActiveAccount();
    NSInteger index = 1;
    for (const char *type = reply.UTF8String + 3; *type; ++type, ++index) {
        if (type[0] != '@' || type[1] != '"') continue;
        if (!strncmp(type, "@\"NSError\"", 10)) [answer setArgument:&error atIndex:index];
        type = strchr(type + 2, '"');
    }
    [answer invokeWithTarget:block];
}

// What was bought before: nothing.
- (void)enumerateCurrentReceiptsForProductID:(NSString *)product withReceiver:(id)receiver reply:(void (^)(NSError *))reply { reply(nil); }
- (void)enumerateReceiptsForProductID:(NSString *)product withReceiver:(id)receiver reply:(void (^)(NSError *))reply { reply(nil); }
- (void)enumerateUnfinishedTransactionsWithReceiver:(id)receiver reply:(void (^)(NSError *))reply { reply(nil); }
- (void)enumerateSubscriptionStatusesWithReceiver:(id)receiver reply:(void (^)(NSError *))reply { reply(nil); }
- (void)finishPaymentWithIdentifier:(NSString *)identifier reply:(void (^)(NSError *))reply { reply(nil); }

// +[SKPaymentQueue canMakePayments] asks for restrictions on this device, not for an account. It says YES in the process of the App.
- (void)canMakePaymentsWithReply:(void (^)(BOOL, NSError *))reply { reply(YES, nil); }

// StoreKit testing in Xcode: this App was not started by Xcode.
- (void)xcodeTestCertificatesWithReply:(void (^)(NSArray *, NSError *))reply { reply(nil, nil); }
@end

void ipa_install_store(void) {
    ipa_provide_local_service(@"com.apple.storekitd", ^(NSXPCConnection *connection) { // StoreKit's SKServiceName
        connection.exportedInterface = [objc_lookUpClass("SKServiceBroker") _storeKitServiceInterface];
        connection.exportedObject = [IPAStoreService new];
    });
}
