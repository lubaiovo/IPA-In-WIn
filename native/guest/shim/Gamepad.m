// The controller service boundary in GameController 21D61. Supply the
// GCControllerServiceRemoteClientInterface messages and a local event
// source. The framework materializes its own controller and profile.
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <math.h>
#include <os/lock.h>
#include "gamepad_bridge.h"
#include "local_service.h"
#include "pointer_bridge.h"

extern uint64_t ipa_bridge(uint64_t, uint64_t, uint64_t, uint64_t);

@interface NSObject (IPAGamepadService)
+ (id)sharedInstance;
- (dispatch_queue_t)controllersQueue;
- (void)publishControllers:(NSArray *)descriptions;
- (void)unpublishControllersWithIdentifiers:(NSArray *)identifiers;
- (instancetype)initWithIdentifier:(id)identifier;
- (instancetype)initWithIdentifier:(id)identifier components:(NSArray *)components;
- (instancetype)initWithComponent:(id)component bindings:(NSArray *)bindings;
- (instancetype)initWithLevel:(float)level batteryState:(NSInteger)state;
- (instancetype)initWithIdentifier:(id)identifier initialBattery:(id)battery;
- (void)newBattery:(id)battery;
- (void)setPlayerIndex:(NSInteger)index;
- (void)setVendorName:(NSString *)vendorName;
- (void)setProductCategory:(NSString *)category;
- (instancetype)initWithIdentifier:(id)identifier hapticEnginesInfo:(NSArray *)actuators hapticCapabilityGraph:(id)graph;
- (instancetype)initWithLabel:(NSString *)label type:(NSInteger)type index:(NSUInteger)index;
- (instancetype)initWithJSONDictionaryRepresentation:(NSDictionary *)dictionary;
- (instancetype)initWithConnection:(NSXPCConnection *)connection;
- (BOOL)acceptNewConnection:(NSXPCConnection *)connection fromHapticsEnabledApp:(id)process;
+ (id)serviceFor:(id)kind client:(id)client;
- (id)initWithUserDefaults:(NSUserDefaults *)defaults;
- (instancetype)initWithTimeStamp:(uint64_t)time inputs:(const float *)values validMask:(uint64_t)mask;
@end

// _GCControllerComponentDescription -_applyBinding:toComponent:
// (0x20224fba0) tests the source protocol before binding the profile.
// The subscription is owned by the framework. Keep only a weak token
// here so the block cannot keep a detached profile alive.
@interface IPAGamepadSubscription : NSObject
@property(nonatomic, copy) void (^receive)(id);
@end
@implementation IPAGamepadSubscription
@end

@interface IPAGamepadSource : NSObject
@property(atomic, weak) IPAGamepadSubscription *subscription;
// The block at 0x2022978dc captures an unretained profile. Keep the
// receiver alive for the entire interval in which the source can emit.
@property(nonatomic, strong) id profile;
@property(nonatomic, copy) NSString *identifier;
@property(nonatomic, strong) id batteryEndpoint;
@property(nonatomic) int32_t batteryLevel;
@property(nonatomic) uint32_t slot;
- (void)detach; // another controller gets the slot
@end
@implementation IPAGamepadSource {
    float _motors[2];
    os_unfair_lock _motorLock;
    BOOL _detached;
}
// _GCDriverClientHapticInterfaceProvider and _GCDriverClientHapticInterface, called on the queue of
// _GCHapticServerManager for each change. For an actuator of the type ERM the strength comes in place of the
// frequency and the amplitude is 0 (0x202252d28). All four motors are set before enableHaptics (0x202252d94).
- (id)hapticDriver { return self; }
- (void)setHapticMotor:(NSUInteger)motor frequency:(float)strength amplitude:(float)amplitude {
    if (motor < 2) _motors[motor] = fminf(fmaxf(strength, 0), 1);
}
- (void)enqueueTransient:(id)event hapticMotor:(NSUInteger)motor {} // of an LRA only (0x20228e934)
- (void)enableHaptics {
    os_unfair_lock_lock(&_motorLock);
    if (!_detached) ipa_bridge(IPAGamepadMotors, self.slot,
        (uint64_t)lroundf(_motors[0] * 65535) << 16 | (uint64_t)lroundf(_motors[1] * 65535), 0);
    os_unfair_lock_unlock(&_motorLock);
}
- (void)detach {
    os_unfair_lock_lock(&_motorLock);
    _detached = YES;
    ipa_bridge(IPAGamepadMotors, self.slot, 0, 0); // set since the host saw it go
    os_unfair_lock_unlock(&_motorLock);
}
- (id)materializeWithContext:(id)context { return self; }
- (id)observeGamepadEvents:(void (^)(id))receive {
    IPAGamepadSubscription *token = [IPAGamepadSubscription new];
    token.receive = receive;
    self.subscription = token;
    return token;
}
@end

static float axis(int v) { return v < 0 ? v / 32768.f : v / 32767.f; }

static id inputEvent(IPAGamepadEvent e) {
    // XInput.h button bits. 21D61 _GCGamepadEventImpl setters
    // 0x202290710..0x2022909bc give the order and the valid bits.
    float lx = axis(e.lx), ly = axis(e.ly), rx = axis(e.rx), ry = axis(e.ry);
#define BUTTON(bit) ((e.buttons & (bit)) != 0)
    float inputs[45] = {
        BUTTON(1), BUTTON(2), BUTTON(4), BUTTON(8),
        BUTTON(0x1000), BUTTON(0x2000), BUTTON(0x4000), BUTTON(0x8000),
        BUTTON(0x100), BUTTON(0x200),
        fmaxf(0,ly), fmaxf(0,-ly), fmaxf(0,-lx), fmaxf(0,lx),
        fmaxf(0,ry), fmaxf(0,-ry), fmaxf(0,-rx), fmaxf(0,rx),
        e.lt / 255.f, e.rt / 255.f, BUTTON(0x40), BUTTON(0x80),
        0, BUTTON(0x10), BUTTON(0x20)
    };
#undef BUTTON
    // XInputGetState does not report Home (element 22).
    return [[objc_lookUpClass("_GCGamepadEventImpl") alloc] initWithTimeStamp:e.timestamp
        inputs:inputs validMask:((1u << 25) - 1) & ~(1u << 22)];
}

// State below belongs to the main run loop. Do not load GameController
// or start a client connection just because the window exists.
static id manager;
static IPAGamepadSource *devices[IPAGamepadCount];

// The haptic half of gamecontrollerd. GameController holds all of it: _GCHapticServerManager plays the patterns
// that CoreHaptics writes into shared memory, and drives the motors of a logical device. CHHapticEngine asks for the
// service by its Mach name (GCDeviceHaptics -createEngineWithLocality: 0x2022ad784, AVHapticClient
// -setupConnectionWithOptions:error: 0x1b8c36080), so the same server is given to it here. Its thread runs
// only while the App has an engine (-enterRunloop 0x20225378c).
static os_unfair_lock logicalLock = OS_UNFAIR_LOCK_INIT;
static NSDictionary *logicalDevices;
static NSDictionary *currentLogicalDevices(id self, SEL command) {
    os_unfair_lock_lock(&logicalLock);
    NSDictionary *now = logicalDevices;
    os_unfair_lock_unlock(&logicalLock);
    return now;
}
static void setLogicalDevice(NSString *identifier, IPAGamepadSource *device) {
    os_unfair_lock_lock(&logicalLock);
    NSMutableDictionary *next = [NSMutableDictionary dictionaryWithDictionary:logicalDevices];
    next[identifier] = device;
    logicalDevices = next;
    os_unfair_lock_unlock(&logicalLock);
}

static NSString *locality(const char *name) {
    NSString *const __unsafe_unretained *value = (NSString *const __unsafe_unretained *)dlsym(RTLD_DEFAULT, name);
    return value ? *value : nil;
}

// _GCHapticClientProxy -_initWithConnection:server:clientID: requires the settings of the daemon (_GCLookupService
// 0x2022c6bc0 raises without them) and takes the strength of the motors from their profile, 1 by default. The provider
// of an App (_GCControllerManagerAppClient +serviceFor:client: 0x202288110) only has the analytics, so ask it second.
@interface IPAGamepadServices : NSObject
@end
@implementation IPAGamepadServices
+ (id)serviceFor:(id)kind client:(id)client {
    if (kind != objc_getProtocol("GCSSettingsStoreService"))
        return [object_getClass(manager) serviceFor:kind client:client];
    static id store;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        store = [[objc_lookUpClass("GCSSettingsStore") alloc] initWithUserDefaults:
            [[NSUserDefaults alloc] initWithSuiteName:@"com.apple.GameController.Settings"]];
    });
    return store;
}
@end

// _GCMicrosoftXboxControllerProfile +physicalDeviceGetHapticCapabilities: (0x2022677e4) names the motors of an Xbox
// controller and their order. XInput has no access to those of the triggers, so neither they nor their localities
// are offered. The graph is that of -initWithJSONDictionaryRepresentation: (0x2022baf80).
static id hapticCapabilities(void) {
    static NSString *const low = @"Low Band", *const high = @"High Band";
    NSString *names[] = {locality("GCHapticsLocalityDefault"), locality("GCHapticsLocalityAll"),
        locality("GCHapticsLocalityHandles"), locality("GCHapticsLocalityLeftHandle"),
        locality("GCHapticsLocalityRightHandle")};
    Class kind = objc_lookUpClass("GCHapticCapabilities"), actuator = objc_lookUpClass("GCHapticActuator");
    Class server = objc_lookUpClass("_GCHapticServerManager"), process = objc_lookUpClass("_GCIPCRemoteProcess");
    Protocol *provider = objc_getProtocol("_GCDriverClientHapticInterfaceProvider");
    void (*setProvider)(id) = (void (*)(id))dlsym(RTLD_DEFAULT, "GCLookupSetFallbackProvider");
    if (!kind || !actuator || !provider || !setProvider || !objc_lookUpClass("GCSSettingsStore") || ![process instancesRespondToSelector:@selector(initWithConnection:)] ||
        ![server instancesRespondToSelector:@selector(acceptNewConnection:fromHapticsEnabledApp:)]) return nil;
    NSMutableArray *nodes = [NSMutableArray new];
    for (int i = 0; i < 5; ++i) {
        if (!names[i]) return nil;
        // A leaf has exactly one actuator, the others have children (0x2022bb3f0).
        [nodes addObject:@{@"label": names[i], @"exposed": @YES,
                           @"children": i < 3 ? @[names[3], names[4]] : @[],
                           @"actuators": i == 3 ? @[low] : i == 4 ? @[high] : @[]}];
    }
    id graph = [[objc_lookUpClass("GCHapticCapabilityGraph") alloc] initWithJSONDictionaryRepresentation:@{
        @"actuators": @[@{@"label": low, @"type": @0, @"index": @0}, @{@"label": high, @"type": @0, @"index": @1}],
        @"nodes": nodes}];
    // GCDeviceHaptics is made by -initWithCoder: alone (0x202232360): the daemon sends this component archived.
    id sent = [[kind alloc] initWithIdentifier:@"HapticCapabilities" hapticEnginesInfo:@[
        [[actuator alloc] initWithLabel:low type:0 index:0], [[actuator alloc] initWithLabel:high type:0 index:1]]
        hapticCapabilityGraph:graph];
    NSData *data = sent ? [NSKeyedArchiver archivedDataWithRootObject:sent requiringSecureCoding:YES error:NULL] : nil;
    id received = data ? [NSKeyedUnarchiver unarchivedObjectOfClass:kind fromData:data error:NULL] : nil;
    if (!received) return nil;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        class_addProtocol(IPAGamepadSource.class, provider);
        setProvider(IPAGamepadServices.class);
        // -[_GCHapticLogicalDevice initWithIdentifier:clientConnection:] (0x2022a54d4) asks the manager of
        // the process, which is one of a daemon there. That of an App does not have the method.
        class_addMethod(object_getClass(manager), sel_registerName("logicalDevices"), (IMP)currentLogicalDevices, "@@:");
        ipa_provide_local_service(@"com.apple.GameController.gamecontrollerd.haptics", ^(NSXPCConnection *connection) {
            [[server sharedInstance] acceptNewConnection:connection
                fromHapticsEnabledApp:[[process alloc] initWithConnection:connection]];
            [connection suspend]; // the server has resumed it (0x202250b28), LocalService.m is about to
        });
    });
    return received;
}

static BOOL prepareClient(void) {
    if (manager) return YES;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        if (!dlopen("/System/Library/Frameworks/GameController.framework/GameController", RTLD_LAZY)) return;
        Protocol *protocol = objc_getProtocol("_GCGamepadEventSource");
        if (!protocol || !class_addProtocol(IPAGamepadSource.class, protocol)) return;
        id client = [objc_lookUpClass("_GCControllerManager") sharedInstance];
        if ([client respondsToSelector:@selector(publishControllers:)] &&
            [client respondsToSelector:@selector(unpublishControllersWithIdentifiers:)] &&
            [client respondsToSelector:@selector(controllersQueue)] &&
            [objc_lookUpClass("_GCGamepadEventImpl") instancesRespondToSelector:
                @selector(initWithTimeStamp:inputs:validMask:)]) manager = client;
    });
    return manager != nil;
}

// GCDeviceBattery.h: Discharging is 0. XInput gives only four buckets,
// not charging status. Do not claim a wired controller is a full battery.
static id battery(int32_t level) {
    return [[objc_lookUpClass("GCDeviceBattery") alloc] initWithLevel:level < 0 ? 0.f : level / 3.f
        batteryState:level < 0 ? -1 : 0];
}

static void sendInput(IPAGamepadSource *device, IPAGamepadEvent packet) {
    if (packet.connected && device.batteryLevel != packet.battery) {
        device.batteryLevel = packet.battery;
        [device.batteryEndpoint newBattery:battery(packet.battery)];
    }
    IPAGamepadSubscription *token = device.subscription;
    if (token) token.receive(inputEvent(packet));
}

static BOOL publish(IPAGamepadEvent first) {
    if (!prepareClient()) return NO;
    // The basic components of -[_GCDefaultLogicalDevice
    // makeControllerForClient:] (0x202276944). No motion
    // endpoint is advertised by this device.
    id product = [[objc_lookUpClass("GCProductInformation") alloc] initWithIdentifier:@"ProductInfo"];
    [product setVendorName:@"XInput Gamepad"];
    // _GCMicrosoftXboxControllerProfile 0x202265a34, constant 0x2359f60a8.
    [product setProductCategory:@"Xbox One"];
    id profile = [[objc_lookUpClass("GCExtendedGamepad") alloc] initWithIdentifier:@"PhysicalInput"];
    Class description = objc_lookUpClass("_GCControllerComponentDescription");
    IPAGamepadSource *device = [IPAGamepadSource new];
    id info = [[description alloc] initWithComponent:product bindings:nil];
    id pad = [[description alloc] initWithComponent:profile bindings:@[device]];
    if (!product || !profile || !info || !pad) return NO;
    NSMutableArray *components = [NSMutableArray arrayWithObjects:info,pad,nil];
    device.batteryLevel = first.battery;
    if (first.battery >= 0) {
        // 0x202218b00 and 0x202218f9c. Updates use the same endpoint
        // and retain the GCDeviceBattery object observed by the app.
        device.batteryEndpoint = [[objc_lookUpClass("GCBatteryXPCProxyClientEndpoint") alloc]
            initWithIdentifier:NSUUID.UUID initialBattery:battery(first.battery)];
        if (device.batteryEndpoint) [components addObject:[[description alloc]
            initWithComponent:device.batteryEndpoint bindings:nil]];
    }
    device.identifier = NSUUID.UUID.UUIDString; // CoreHaptics sends it to a service that takes property list types only
    device.profile = profile;
    device.slot = first.slot;
    id haptics = hapticCapabilities();
    if (haptics) {
        [components addObject:[[description alloc] initWithComponent:haptics bindings:nil]];
        setLogicalDevice(device.identifier, device);
    }
    // Its playerIndex stays unset, as on a device: the App gives them out (GCController.h).
    id controller = [[objc_lookUpClass("_GCControllerDescription") alloc]
        initWithIdentifier:device.identifier components:components];
    if (!controller) return NO;
    devices[first.slot - 1] = device;
    [manager publishControllers:@[controller]];
    // Two nested barrier submissions at 0x20228d3a4 and 0x20228d5a4.
    // Wait only for insertion, never for the notification: the framework
    // schedules setCurrentController: and notification on main (0x20228a6cc).
    dispatch_queue_t queue = [manager controllersQueue];
    dispatch_barrier_sync(queue, ^{});
    dispatch_barrier_sync(queue, ^{});
    return YES;
}

static void drain(void) {
    IPAGamepadEvent e;
    while (ipa_bridge(IPAGamepadNext,(uintptr_t)&e,sizeof e,0)) {
        if (!e.slot || e.slot > IPAGamepadCount) continue;
        unsigned index = e.slot - 1;
        IPAGamepadSource *device = devices[index];
        if (e.connected) {
            if (!device && !publish(e)) continue;
            sendInput(devices[index], e);
        } else if (device) {
            sendInput(device, e);
            [manager unpublishControllersWithIdentifiers:@[device.identifier]];
            devices[index] = nil;
            [device detach];
            setLogicalDevice(device.identifier, nil);
            // The engines of this controller stop, and their owners hear it (0x202251a14). The server
            // waits for its queue there, so not on the main thread.
            NSString *gone = locality("GCLogicalDeviceWasUnregisteredNotification");
            if (gone) dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                [NSNotificationCenter.defaultCenter postNotificationName:gone object:device];
            });
        }
    }
}

static void receiveGamepad(CFMachPortRef port, void *message, CFIndex size, void *info) {
    drain();
}

static void observe(void) {
    if (!(ipa_bridge(IPAPointerEnabled,sizeof(IPAGamepadEvent),0,0) & IPAGamepadAvailable)) return;
    CFMachPortContext context = {};
    CFMachPortRef port = CFMachPortCreate(NULL,receiveGamepad,&context,NULL);
    CFRunLoopSourceRef input = port ? CFMachPortCreateRunLoopSource(NULL,port,0) : NULL;
    if (input && ipa_bridge(IPAGamepadSubscribe,CFMachPortGetPort(port),0,0)) {
        drain();
        CFRunLoopAddSource(CFRunLoopGetMain(),input,kCFRunLoopCommonModes);
    }
    if (input) CFRelease(input);
    if (port) CFRelease(port);
}

// After the launch, where the controllers of a device come too: the framework asks gamecontrollerd over XPC and publishes
// what it answers (0x202288df8, 0x20228d9c0), and an App that listens from didFinishLaunching on hears of all of them.
// Never from the constructor of the shim: the Mach port of CoreFoundation has a dispatch source and the framework its
// queues, and an App has only its main thread before main (AudioOutput.m, register_output).
void ipa_install_gamepad(void) {
    __block id token = [NSNotificationCenter.defaultCenter addObserverForName:@"UIApplicationDidFinishLaunchingNotification"
        object:nil queue:nil usingBlock:^(NSNotification *note) {
            [NSNotificationCenter.defaultCenter removeObserver:token];
            token = nil;
            observe();
        }];
}
