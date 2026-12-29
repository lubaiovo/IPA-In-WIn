// The location service of locationd: com.apple.locationd.registration and com.apple.locationd.synchronous.
//
// A PC has no GPS. The user either enters a place for the Apps, which then stands still there, or leaves the setting
// off, which is the answer of a device whose user has denied the App its location. Without an answer CLLocationManager
// waits for ever: no authorization callback, no location, no error.
//
// 21D61 CoreLocation _CLClientCreateWithBundleIdentifierAndPathWithWebsiteOnSilo 0x194f45398 opens one connection per
// manager. A message is an XPC dictionary with its name and an archived property list (LocationSupport CLConnectionMessage,
// 0x1a6a15f30, createXPCObject 0x1a6a165fc); the names the client understands are the table at 0x1df178ed8.
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <limits.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The public libxpc interface (macOS SDK xpc/xpc.h, xpc/connection.h); see RunningBoard.m.
typedef void* xpc_object_t;
typedef void* xpc_connection_t;
typedef const struct _xpc_type_s* xpc_type_t;
extern const struct _xpc_type_s _xpc_type_connection, _xpc_type_dictionary, _xpc_type_error;
typedef void (^xpc_handler_t)(xpc_object_t);
xpc_connection_t xpc_connection_create_mach_service(const char* name, dispatch_queue_t queue, uint64_t flags);
void xpc_connection_set_event_handler(xpc_connection_t connection, xpc_handler_t handler);
void xpc_connection_set_target_queue(xpc_connection_t connection, dispatch_queue_t queue);
void xpc_connection_resume(xpc_connection_t connection);
void xpc_connection_send_message(xpc_connection_t connection, xpc_object_t message);
xpc_type_t xpc_get_type(xpc_object_t object);
xpc_object_t xpc_retain(xpc_object_t object);
void xpc_release(xpc_object_t object);
xpc_object_t xpc_dictionary_create(const char* const* keys, const xpc_object_t* values, size_t count);
xpc_object_t xpc_dictionary_create_reply(xpc_object_t original);
const char* xpc_dictionary_get_string(xpc_object_t dictionary, const char* key);
const void* xpc_dictionary_get_data(xpc_object_t dictionary, const char* key, size_t* length);
int64_t xpc_dictionary_get_int64(xpc_object_t dictionary, const char* key);
void xpc_dictionary_set_string(xpc_object_t dictionary, const char* key, const char* value);
void xpc_dictionary_set_data(xpc_object_t dictionary, const char* key, const void* bytes, size_t length);
void xpc_dictionary_set_int64(xpc_object_t dictionary, const char* key, int64_t value);
void xpc_dictionary_set_bool(xpc_object_t dictionary, const char* key, bool value);

static NSString* const kRegistration = @"LocationManager/kCLConnectionMessageRegistration";
static NSString* const kLocation = @"kCLConnectionMessageLocation";
enum { kDenied = 2, kWhenInUse = 4 };        // CLAuthorizationStatus
enum { kErrorUnknown = 0, kErrorDenied = 1 }; // CLError

static NSError* location_error(int code) { return [NSError errorWithDomain:@"kCLErrorDomain" code:code userInfo:nil]; }

// CLClientLocation, _CLClientGetLocation 0x194f44670 and the type of getLocationForBundleID:…replyBlock: below.
#pragma pack(push, 4)
typedef struct {
    int suitability;
    struct { double latitude, longitude; } coordinate;
    double horizontalAccuracy, altitude, verticalAccuracy, speed, speedAccuracy, course, courseAccuracy, timestamp;
    int confidence;
    double lifespan;
    int type;
    struct { double latitude, longitude; } rawCoordinate;
    double rawCourse;
    int floor;
    unsigned int integrity;
    int referenceFrame, rawReferenceFrame, signalEnvironment;
    double ellipsoidalAltitude;
    BOOL simulated;
} Location;
#pragma pack(pop)
_Static_assert(sizeof(Location) == 0x9c, "CLClientLocation");

static struct { BOOL set; double latitude, longitude; } g_place;
static NSString* g_bundle;

static Location here(void) {
    Location at = {0};
    at.coordinate.latitude = at.rawCoordinate.latitude = g_place.latitude;
    at.coordinate.longitude = at.rawCoordinate.longitude = g_place.longitude;
    at.horizontalAccuracy = g_place.set ? 10 : -1; // CLLocation.h: a negative accuracy says that there is no location
    at.verticalAccuracy = at.speedAccuracy = at.courseAccuracy = at.course = at.rawCourse = -1;
    at.timestamp = CFAbsoluteTimeGetCurrent();
    at.confidence = 100;
    at.type = 1;                                  // GPS
    at.floor = INT_MAX;                           // no floor
    at.referenceFrame = at.rawReferenceFrame = 1; // WGS84
    at.simulated = YES;                           // CLLocationSourceInformation.isSimulatedBySoftware
    return at;
}

static void put_info(xpc_object_t message, NSString* name, NSDictionary* info) {
    NSData* archive = info ? [NSKeyedArchiver archivedDataWithRootObject:info requiringSecureCoding:YES error:NULL] : nil;
    xpc_dictionary_set_string(message, "kCLConnectionMessageNameKey", name.UTF8String);
    xpc_dictionary_set_data(message, "kCLConnectionMessageInfoKey", archive.bytes, archive.length);
}

static void send(xpc_connection_t client, NSString* name, NSDictionary* info) {
    xpc_object_t message = xpc_dictionary_create(NULL, NULL, 0);
    put_info(message, name, info);
    xpc_connection_send_message(client, message);
    xpc_release(message);
}

static void send_location(xpc_connection_t client) {
    const Location at = here();
    send(client, kLocation, @{@"Locations" : [NSData dataWithBytes:&at length:sizeof(at)], @"LocationCount" : @1});
}

// One connection: a CLLocationManager, or a client of another part of locationd.
@interface IPALocationClient : NSObject {
@public
    xpc_connection_t connection;
    dispatch_source_t updates;
}
@end

@implementation IPALocationClient
- (void)updateWith:(NSDictionary*)info {
    if (updates) dispatch_source_cancel(updates);
    updates = nil;
    if (![info[@"kCLConnectionMessageSubscribeKey"] boolValue]) return;
    if (!g_place.set) {
        send(connection, @"kCLConnectionMessageError", @{@"kCLConnectionMessageErrorKey" : @(kErrorDenied)});
        return;
    }
    send_location(connection);
    // A manager with a distance filter hears nothing more from a device that stands still.
    if ([info[@"kCLConnectionMessageDistanceFilterKey"] doubleValue] > 0) return;
    xpc_connection_t client = connection;
    updates = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_main_queue());
    dispatch_source_set_timer(updates, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), NSEC_PER_SEC, NSEC_PER_SEC / 10);
    dispatch_source_set_event_handler(updates, ^{ send_location(client); });
    dispatch_resume(updates);
}

- (void)handle:(xpc_object_t)message {
    size_t length = 0;
    const char* text = xpc_dictionary_get_string(message, "kCLConnectionMessageNameKey");
    const void* bytes = xpc_dictionary_get_data(message, "kCLConnectionMessageInfoKey", &length);
    NSString* name = text ? @(text) : @"";
    NSSet* types = [NSSet setWithObjects:NSDictionary.class, NSString.class, NSNumber.class, NSData.class, nil];
    NSDictionary* info = length ? [NSKeyedUnarchiver unarchivedObjectOfClasses:types fromData:[NSData dataWithBytes:bytes length:length]
                                                                          error:NULL] : nil;
    if (![info isKindOfClass:NSDictionary.class]) info = nil;
    if ([name isEqual:kRegistration]) {
        // -[CLLocationManager onClientEventRegistration:] 0x194f6be14 and onClientEventAuthStatus: 0x194f6c1e0
        send(connection, name, @{@"kCLConnectionMessageClientKeyForIdentityValidation" : [NSString stringWithFormat:@"i%@:", g_bundle]});
        send(connection, @"kCLConnectionMessageAuthorizationStatus", @{
            @"kCLConnectionMessageStatusKey" : @(g_place.set ? kWhenInUse : kDenied),
            @"kCLConnectionMessageCompensationKey" : @NO, // not reduced to an approximate location
            @"kCLConnectionMessageAuthorizedForWidgetUpdatesKey" : @NO
        });
    } else if ([name isEqual:kLocation]) [self updateWith:info];
    // CLConnection::sendMessage with a block waits for an answer in one of two ways. Everything else locationd does
    // (motion, regions, beacons) is not here: the answer is empty.
    xpc_object_t reply = xpc_dictionary_create_reply(message);
    const int64_t waiting = xpc_dictionary_get_int64(message, "kCLConnectionMessageReplyHandlerIdentifierKey");
    if (!reply && !waiting) return;
    if (!reply) reply = xpc_dictionary_create(NULL, NULL, 0);
    put_info(reply, name, nil);
    if (waiting) xpc_dictionary_set_int64(reply, "kCLConnectionMessageReplyHandlerIdentifierKey", waiting);
    xpc_dictionary_set_bool(reply, "kCLConnectionMessageIsReplyingKey", true);
    xpc_connection_send_message(connection, reply);
    xpc_release(reply);
}
@end

extern const char* _Block_signature(id block); // Block_private.h

// The calls that wait for their answer (CLLocationInternalClient, protocol CLLocationInternalServiceProtocol).
@interface IPALocationService : NSObject <NSXPCListenerDelegate>
@end

@implementation IPALocationService
- (BOOL)listener:(NSXPCListener*)listener shouldAcceptNewConnection:(NSXPCConnection*)connection {
    connection.exportedInterface = [NSXPCInterface interfaceWithProtocol:objc_getProtocol("CLLocationInternalServiceProtocol")];
    connection.exportedObject = self;
    [connection resume];
    return YES;
}

- (void)getLocationServicesEnabledWithReplyBlock:(void (^)(NSError*, int))reply { reply(nil, 1); }
- (void)getAuthorizationStatusForBundleID:(NSString*)app orBundlePath:(NSString*)path replyBlock:(void (^)(NSError*, int))reply {
    reply(nil, g_place.set ? kWhenInUse : kDenied);
}
- (void)getPrecisionPermissionForBundleID:(NSString*)app orBundlePath:(NSString*)path replyBlock:(void (^)(NSError*, BOOL))reply {
    reply(nil, YES);
}
- (void)getLocationForBundleID:(NSString*)app orBundlePath:(NSString*)path dynamicAccuracyReductionEnabled:(BOOL)reduced
    allowsAlteredAccessoryLocations:(BOOL)altered replyBlock:(void (^)(NSError*, Location))reply {
    reply(g_place.set ? nil : location_error(kErrorDenied), here());
}

// The rest of locationd is not here: each method fails with an error instead of leaving its caller waiting.
- (NSMethodSignature*)methodSignatureForSelector:(SEL)method {
    const char* types = protocol_getMethodDescription(objc_getProtocol("CLLocationInternalServiceProtocol"), method, YES, YES).types;
    return types ? [NSMethodSignature signatureWithObjCTypes:types] : [super methodSignatureForSelector:method];
}
- (BOOL)respondsToSelector:(SEL)method { return [self methodSignatureForSelector:method] != nil; }
- (void)forwardInvocation:(NSInvocation*)call {
    __unsafe_unretained id reply = nil;
    const NSUInteger last = call.methodSignature.numberOfArguments - 1;
    if (strcmp([call.methodSignature getArgumentTypeAtIndex:last], "@?")) return; // expects no answer
    [call getArgument:&reply atIndex:last];
    NSMethodSignature* types = reply ? [NSMethodSignature signatureWithObjCTypes:_Block_signature(reply)] : nil;
    if (!types) return;
    NSInvocation* answer = [NSInvocation invocationWithMethodSignature:types];
    NSError* error = location_error(kErrorUnknown);
    for (NSUInteger i = 1; i < types.numberOfArguments; ++i) {
        NSUInteger size = 0;
        const char* type = [types getArgumentTypeAtIndex:i];
        NSGetSizeAndAlignment(type, &size, NULL);
        void* zero = calloc(1, size);
        [answer setArgument:!strncmp(type, "@\"NSError\"", 10) ? (void*)&error : zero atIndex:i];
        free(zero);
    }
    [answer invokeWithTarget:reply];
}
@end

void ipa_start_location(NSString* foreground_bundle) {
    g_bundle = foreground_bundle;
    const char* place = getenv("IPA_LOCATION"); // "latitude,longitude", the setting of the user
    g_place.set = place && sscanf(place, "%lf,%lf", &g_place.latitude, &g_place.longitude) == 2;
    static xpc_connection_t listener;
    listener = xpc_connection_create_mach_service("com.apple.locationd.registration", dispatch_get_main_queue(), 1); // a listener
    xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
        if (xpc_get_type(peer) != &_xpc_type_connection) return;
        IPALocationClient* client = [IPALocationClient new];
        client->connection = xpc_retain(peer);
        xpc_connection_set_target_queue(peer, dispatch_get_main_queue());
        xpc_connection_set_event_handler(peer, ^(xpc_object_t event) {
            if (xpc_get_type(event) == &_xpc_type_dictionary) [client handle:event];
            else if (client->connection) { // the App or its manager is gone
                [client updateWith:nil];
                xpc_release(client->connection);
                client->connection = NULL;
            }
        });
        xpc_connection_resume(peer);
    });
    xpc_connection_resume(listener);

    dlopen("/System/Library/Frameworks/CoreLocation.framework/CoreLocation", RTLD_NOW); // the protocol of the service
    static NSXPCListener* calls;
    static IPALocationService* service;
    service = [IPALocationService new];
    calls = ((id (*)(id, SEL, id))objc_msgSend)([NSXPCListener alloc], sel_registerName("initWithMachServiceName:"),
                                                @"com.apple.locationd.synchronous");
    calls.delegate = service;
    [calls resume];
}
