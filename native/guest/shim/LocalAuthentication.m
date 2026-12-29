// The service behind LAContext, for a device without a passcode.
//
// coreauthd answers LAContext on a device. It does not run here, so -canEvaluatePolicy:error: and -evaluatePolicy:... gave
// NSCocoaErrorDomain 4099 with biometryType 0: no App expects an error of that domain from this class. The rest of this device
// already says that it has no passcode (PasteClient.m, Keychain.m), and coreauthd has an answer for that state. Before it looks
// for an enrolled face, a finger or a code to enter, -[MechanismManager _canLoadPlugin:className:userId:request:error:] (21D61
// ModuleBase 0x205f57a9c, 0x205f57b2c, 0x205f57bd0) asks -[LAPasscodeHelper isPasscodeSetForUser:error:], whose error is
// LAErrorPasscodeNotSet, -5, with the text "Passcode not set." (SharedUtils 0x1bc8e52a0). So every policy and every access control
// ends there. The App then takes the way that it has for such a phone: usually its own password.
//
// LAContext reads the kind of biometry out of the error as well (LocalAuthentication 0x1bc996c64).
#import <Foundation/Foundation.h>
#import <objc/runtime.h>

#include "local_service.h"

extern bool MGGetBoolAnswer(CFStringRef question);
extern uint64_t ipa_bridge(uint64_t, uint64_t, uint64_t, uint64_t);

@interface NSObject (IPALocalAuthentication)
+ (NSXPCInterface *)interfaceWithInternalProtocol:(Protocol *)protocol;
@end

static NSError *passcodeNotSet(void) {
    // LABiometryType: 1 is Touch ID, 2 is Face ID.
    NSNumber *kind = MGGetBoolAnswer(CFSTR("PearlIDCapability")) ? @2 : MGGetBoolAnswer(CFSTR("touch-id")) ? @1 : @0;
    return [NSError errorWithDomain:@"com.apple.LocalAuthentication" code:-5
                           userInfo:@{NSDebugDescriptionErrorKey : @"Passcode not set.", @"BiometryType" : kind}];
}

// One LAContext as coreauthd keeps it: LAContextXPC and the protocols that it adopts.
@interface IPAAuthenticationContext : NSObject
@property(nonatomic) NSUUID *uuid;
@property(nonatomic) NSMutableDictionary<NSNumber *, id> *properties, *options, *credentials;
@end

@implementation IPAAuthenticationContext
- (instancetype)initWithUUID:(NSUUID *)uuid {
    if (!(self = [super init])) return nil;
    _uuid = uuid;
    _properties = [NSMutableDictionary new];
    _options = [NSMutableDictionary new];
    _credentials = [NSMutableDictionary new];
    return self;
}
- (NSData *)external {
    uuid_t bytes;
    [self.uuid getUUIDBytes:bytes];
    return [NSData dataWithBytes:bytes length:sizeof bytes];
}

// LAContextClientEvaluationProt
- (void)evaluatePolicy:(NSInteger)policy options:(NSDictionary *)options uiDelegate:(id)delegate reply:(void (^)(NSDictionary *, NSError *))reply {
    reply(nil, passcodeNotSet());
}
- (void)evaluateACL:(NSData *)control operation:(id)operation options:(NSDictionary *)options uiDelegate:(id)delegate
              reply:(void (^)(NSDictionary *, NSError *))reply {
    reply(nil, passcodeNotSet());
}
- (void)setCredential:(NSData *)credential type:(NSInteger)type reply:(void (^)(BOOL, NSError *))reply {
    @synchronized(self) { self.credentials[@(type)] = credential; }
    reply(YES, nil);
}
- (void)isCredentialSet:(NSInteger)type reply:(void (^)(BOOL, NSError *))reply {
    @synchronized(self) { reply(self.credentials[@(type)] != nil, nil); }
}
- (void)credentialOfType:(NSInteger)type reply:(void (^)(NSData *, NSError *))reply {
    @synchronized(self) { reply(self.credentials[@(type)], nil); }
}
- (void)setOptions:(id)options forInternalOperation:(NSInteger)operation reply:(void (^)(BOOL, NSError *))reply {
    @synchronized(self) { self.options[@(operation)] = options; }
    reply(YES, nil);
}
- (void)optionsForInternalOperation:(NSInteger)operation reply:(void (^)(id, NSError *))reply {
    @synchronized(self) { reply(self.options[@(operation)], nil); }
}
- (void)invalidateWithReply:(void (^)(BOOL, NSError *))reply { reply(YES, nil); }

// LAContextPropertiesProt
- (void)serverPropertyForOption:(NSInteger)option reply:(void (^)(id, NSError *))reply {
    @synchronized(self) { reply(self.properties[@(option)], nil); }
}
- (void)setServerPropertyForOption:(NSInteger)option value:(id)value reply:(void (^)(BOOL, NSError *))reply {
    @synchronized(self) { self.properties[@(option)] = value; }
    reply(YES, nil);
}

// LAContextExternalizationProt, LAContextXPC: another process, or SecItem, names the context by these bytes.
- (void)externalizedContextWithReply:(void (^)(NSData *, NSError *))reply { reply(self.external, nil); }
- (void)authMethodWithReply:(void (^)(NSData *, NSError *))reply { reply(nil, passcodeNotSet()); }
- (void)tokenForTransferToUnknownProcess:(void (^)(NSData *, NSError *))reply { reply(self.external, nil); }
- (void)allowTransferToProcess:(int)process receiverAuditTokenData:(NSData *)token reply:(void (^)(BOOL, NSError *))reply { reply(YES, nil); }
@end

// LADaemonXPC
@interface IPAAuthenticationService : NSObject
@end

@implementation IPAAuthenticationService
// The contexts of this process, as long as an LAContext has them.
static NSMapTable<NSUUID *, IPAAuthenticationContext *> *contexts;

static IPAAuthenticationContext *contextWithUUID(NSUUID *uuid) {
    @synchronized(IPAAuthenticationService.class) {
        if (!contexts) contexts = [NSMapTable strongToWeakObjectsMapTable];
        IPAAuthenticationContext *context = [contexts objectForKey:uuid];
        if (!context) [contexts setObject:context = [[IPAAuthenticationContext alloc] initWithUUID:uuid] forKey:uuid];
        return context;
    }
}
- (void)connectToExistingContext:(NSData *)external callback:(id)callback clientId:(NSUInteger)client
                           reply:(void (^)(id, NSUUID *, NSString *, NSError *))reply {
    NSUUID *uuid = external.length == sizeof(uuid_t) ? [[NSUUID alloc] initWithUUIDBytes:external.bytes] : [NSUUID UUID];
    reply(contextWithUUID(uuid), uuid, uuid.UUIDString, nil);
}
- (void)connectToContextWithUUID:(NSUUID *)uuid callback:(id)callback clientId:(NSUInteger)client token:(NSData *)token
            senderAuditTokenData:(NSData *)sender reply:(void (^)(id, NSString *, NSError *))reply {
    reply(contextWithUUID(uuid), uuid.UUIDString, nil);
}
- (void)prearmTouchIdWithReply:(void (^)(id, NSError *))reply { reply(nil, passcodeNotSet()); }
- (void)notifyEvent:(NSInteger)event options:(NSDictionary *)options reply:(void (^)(BOOL, NSError *))reply { reply(YES, nil); }
- (void)postNotificationOfClassNamed:(NSString *)name newValue:(id)value oldValue:(id)old completionHandler:(void (^)(void))done { done(); }
@end

// +[LAClient createConnection:legacyService:] 0x1bc978e94 chooses the login session of the daemon with
// xpc_connection_set_target_user_session_uid, and libxpc stops the process for a connection without a Mach name. The rest of
// that method is a line in the log.
static NSString *const kService = @"com.apple.CoreAuthentication.daemon";
static NSXPCConnection *createConnection(Class client, SEL command, const void *user, BOOL legacy) {
    return ipa_connect_local_service(kService);
}

void ipa_install_local_authentication(void) {
    Class client = objc_lookUpClass("LAClient");
    if (!client) return; // LocalAuthentication comes with UIKit
    Method method = class_getClassMethod(client, sel_registerName("createConnection:legacyService:"));
    if (!method) {
        ipa_bridge(2, (uintptr_t)"+[LAClient createConnection:legacyService:]", 0, 0);
        return;
    }
    ipa_provide_local_service(kService, ^(NSXPCConnection *connection) {
        // The interface tells which arguments and results are objects to call back (SharedUtils 0x1bc8da340).
        connection.exportedInterface = [objc_lookUpClass("LAInternalProtocols") interfaceWithInternalProtocol:objc_getProtocol("LADaemonXPC")];
        connection.exportedObject = [IPAAuthenticationService new];
    });
    method_setImplementation(method, (IMP)createConnection);
}
