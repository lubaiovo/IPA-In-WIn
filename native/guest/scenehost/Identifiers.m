// The identifier service of lsd (com.apple.lsd.advertisingidentifiers).
//
// 21D61 -[ASIdentifierManager advertisingIdentifier] 0x2034918b4 asks for it through -[LSApplicationWorkspace
// deviceIdentifierForAdvertising] 0x187c05c2c, and its header promises a value: Swift Apps stop at nil. lsd gives an App
// that may not track the null identifier (-[_LSDDeviceIdentifierClient getIdentifierOfType:completionHandler:] 0x187c591dc,
// canAccessAdvertisingIdentifier 0x187c5848c). That is every App here: tccd (Privacy.m) allows tracking to none.
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>

static NSString* const kIdentifierService = @"com.apple.lsd.advertisingidentifiers";
enum { kAdvertising = 1 }; // deviceIdentifierForAdvertising, 0x187c05e34

@interface NSObject (IPAIdentifierService)
+ (NSXPCInterface*)XPCInterface; // _LSDDeviceIdentifierService
@end

@interface IPAIdentifiers : NSObject <NSXPCListenerDelegate>
@end

@implementation IPAIdentifiers
- (BOOL)listener:(NSXPCListener*)listener shouldAcceptNewConnection:(NSXPCConnection*)connection {
    connection.exportedInterface = [objc_getClass("_LSDDeviceIdentifierService") XPCInterface];
    connection.exportedObject = self;
    [connection resume];
    return YES;
}

// The vendor identifier does not come this way: ../shim/VendorIdentifier.m.
- (void)getIdentifierOfType:(long)type completionHandler:(void (^)(NSUUID*))reply {
    reply(type == kAdvertising ? [[NSUUID alloc] initWithUUIDBytes:(uuid_t){0}] : nil);
}

// For installd and the Settings App, which show an entitlement that no App has.
- (void)getIdentifierOfType:(long)type vendorName:(NSString*)vendor bundleIdentifier:(NSString*)app
          completionHandler:(void (^)(NSUUID*))reply {
    reply(nil);
}
- (void)generateIdentifiersWithVendorName:(NSString*)vendor bundleIdentifier:(NSString*)app {}
- (void)clearIdentifiersForUninstallationWithVendorName:(NSString*)vendor bundleIdentifier:(NSString*)app {}
- (void)clearAllIdentifiersOfType:(long)type {}
@end

void ipa_start_identifiers(void) {
    dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_NOW);
    static NSXPCListener* listener;
    static IPAIdentifiers* identifiers;
    identifiers = [IPAIdentifiers new];
    listener = ((id (*)(id, SEL, id))objc_msgSend)([NSXPCListener alloc], sel_registerName("initWithMachServiceName:"), kIdentifierService);
    listener.delegate = identifiers;
    [listener resume];
}
