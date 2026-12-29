// IPA Workbench scene host (guest side).
//
// On a device the system app (SpringBoard) is the FrontBoard server: it vends
// the application-support service and the workspace service on
// com.apple.frontboard.systemappservices and creates each App's scene. This
// host takes that role for one App, built entirely from the real 21D61
// BoardServices / FrontBoardServices / UIKitServices / UIKitCore classes, so
// every message the App receives is encoded by Apple's own code.
//
// Service domains come from this bundle's Info.plist (BSServiceDomains), the
// same mechanism SpringBoard.app/Info.plist uses (see native/README.md).
//
// argv[1]: bundle identifier of the App being hosted (names its scene).
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include "HostCall.h"

int proc_pidpath(int pid, void* buffer, uint32_t size); // libproc (macOS SDK libproc.h)
extern mach_port_t bootstrap_port;
kern_return_t bootstrap_look_up(mach_port_t bootstrap, const char* name, mach_port_t* service); // servers/bootstrap.h

// Selectors of the private classes used here (implemented by the real images).
@interface NSObject (SceneHostPrivate)
+ (id)sharedInstance;
+ (id)defaultContext;
+ (id)listenerWithConfigurator:(void (^)(id))configurator;
+ (id)interface;
+ (id)serviceQuality;
+ (NSString*)identifier;
+ (id)specification;
+ (id)transitionContext;
+ (id)identityForIdentifier:(NSString*)identifier;
+ (id)identityForIdentifier:(NSString*)identifier workspaceIdentifier:(NSString*)workspace
    internalWorkspaceIdentifier:(id)internal;
+ (id)endpointForMachName:(NSString*)name service:(NSString*)service instance:(NSString*)instance;
+ (id)interfaceWithIdentifier:(NSString*)identifier;
+ (id)protocolForProtocol:(Protocol*)protocol;
+ (id)userInteractive;
+ (id)sharedServiceWithDomainName:(NSString*)domain serviceName:(NSString*)service;
- (void)setEnabled:(BOOL)enabled;
+ (NSString*)serviceName;
- (id)initWithLink:(id)link;
- (void)activateClients;
- (void)resume;
- (void)setServer:(id)protocol;
- (id)displayConfiguration;
- (void)setDefaultContext:(id)context;
- (void)setMainDisplayContext:(id)context;
- (void)setLaunchDisplayContext:(id)context;
- (void)setDisplayContext:(id)context;
- (void)setDeviceContext:(id)context;
- (void)setPersistedSceneIdentifiers:(id)identifiers;
- (void)setSupportAppSceneRequests:(BOOL)value;
- (void)start;
- (void)setDomain:(NSString*)domain;
- (void)setService:(NSString*)service;
- (void)setDelegate:(id)delegate;
- (void)activate;
- (void)configureConnection:(void (^)(id))configurator;
- (void)setInterface:(id)interface;
- (void)setInterfaceTarget:(id)target;
- (void)setTargetQueue:(dispatch_queue_t)queue;
- (void)setServiceQuality:(id)quality;
- (void)setActivationHandler:(void (^)(id))handler;
- (void)setInterruptionHandler:(void (^)(id))handler;
- (void)setInvalidationHandler:(void (^)(id))handler;
- (id)remoteTarget;
- (id)initWithSpecification:(id)specification;
- (void)updateSettingsWithBlock:(void (^)(id))block;
- (void)setDisplayConfiguration:(id)configuration;
- (void)setFrame:(CGRect)frame;
- (void)setForeground:(BOOL)foreground;
- (void)setLevel:(double)level;
- (void)setInterfaceOrientation:(long)orientation;
- (void)setDeviceOrientation:(long)orientation;
- (void)setUserInterfaceStyle:(long)style;
- (void)setPersistenceIdentifier:(NSString*)identifier;
- (CGRect)bounds;
- (long)interfaceOrientation;
- (void)createSceneWithIdentity:(id)identity parameters:(id)parameters transitionContext:(id)context
                     completion:(void (^)(id, id))completion;
- (void)setWaitForBackgroundTaskCompletion:(BOOL)wait;
- (void)willTerminateWithTransitionContext:(id)context;
- (id)settings;
+ (id)diffFromSettings:(id)from toSettings:(id)to;
- (void)sceneID:(id)identity updateWithSettingsDiff:(id)diff transitionContext:(id)context
     completion:(void (^)(id, NSError*))completion;
- (id)settingsByApplyingToMutableCopyOfSettings:(id)settings;
- (NSUInteger)supportedInterfaceOrientations;
- (NSSet*)actions;
- (NSUInteger)requestedInterfaceOrientationMask;
- (BOOL)canSendResponse;
- (void)sendResponse:(id)response;
+ (id)response;
- (id)animationSettings;
- (void)setPayload:(NSDictionary*)payload;
- (void)setActions:(NSSet*)actions;
- (void)setAnimationSettings:(id)settings;
- (void)setInterfaceOrientationMode:(long)mode;
@end

typedef struct { double top, left, bottom, right; } IPAInsets; // UIEdgeInsets
@protocol IPASceneEdges // UIMutableApplicationSceneSettings
- (void)setDefaultStatusBarHeight:(double)height forOrientation:(long)orientation;
- (void)setSafeAreaInsetsPortrait:(IPAInsets)insets;
- (void)setPeripheryInsets:(IPAInsets)insets;
- (void)setHomeAffordanceOverlayAllowance:(double)allowance;
@end
// The same names, with objects (UISApplicationSupportDisplayEdgeInfo).
@protocol IPAEdgeInfo
- (id)initWithTop:(double)top left:(double)left bottom:(double)bottom right:(double)right;
- (void)setSafeAreaInsetsPortrait:(id)insets;
- (void)setPeripheryInsets:(id)insets;
- (void)setHomeAffordanceOverlayAllowance:(NSNumber*)allowance;
- (void)setDisplayEdgeInfo:(id)info;
@end

@protocol IPASceneToken // FBSSceneIdentityToken, UISMutableApplicationInitializationContext
- (id)initWithIdentifier:(NSString*)identifier workspace:(NSString*)workspace endpoint:(id)endpoint;
- (void)setDefaultSceneToken:(id)token;
@end

// The edges of the screen, as the display profile has them (display_settings.cpp).
typedef struct { double status_bar, top, bottom, cutout, home_bar; } IPAEdges;
static IPAEdges screen_edges(void) {
    IPAEdges edges = {0};
    const char* text = getenv("IPA_SCENE_EDGES");
    if (text) sscanf(text, "%lf,%lf,%lf,%lf,%lf", &edges.status_bar, &edges.top, &edges.bottom, &edges.cutout, &edges.home_bar);
    return edges;
}

// RunningBoard.m; the bundle identifier names the App with the foreground scene.
void ipa_start_runningboard(dispatch_queue_t queue, NSString* foreground_bundle);
void ipa_start_containers(NSString* app); // Containers.m
// LaunchServices.m: com.apple.lsd.mapdb, when this bundle has a database.
void ipa_start_launch_services(void);
// OpenLinks.m: com.apple.lsd.open.
void ipa_start_open_links(void);
void ipa_start_identifiers(void); // Identifiers.m: com.apple.lsd.advertisingidentifiers
void ipa_start_attribution(void); // Attribution.m: com.apple.ap.promotedcontent.attributionservice
NSDictionary* ipa_app_info(void);                              // Info.plist of the App
void ipa_open_in_app(NSURL* url, void (^done)(NSError* error)); // an address of the App's own, for OpenLinks.m
// Location.m: the services of locationd.
void ipa_start_location(NSString* foreground_bundle);
// Privacy.m: com.apple.tccd.
bool ipa_start_privacy(void);
void ipa_start_alerts(void); // Alerts.m
void ipa_start_share_sheet(void); // ShareSheet.m
int ipa_build_launch_services(void);

static Class require_class(const char* name) {
    Class cls = objc_getClass(name);
    if (!cls) {
        fprintf(stderr, "[scenehost] missing class %s\n", name);
        exit(70);
    }
    return cls;
}

static void log_line(NSString* text) {
    fprintf(stderr, "[scenehost] %s\n", text.UTF8String);
}

static NSString* g_bundle_id;
static dispatch_queue_t g_queue;

// 21D61 FrontBoardServices: FBSDisplayLayoutPublisher (0x1a02c6c70)
// owns the listener, checks the monitor entitlement (0x1a02c76ec) and
// distributes the layout to observers. All mutations are main-queue only.
@protocol IPALayout
+ (id)publisherWithConfiguration:(id)configuration;
- (void)setDomainIdentifier:(NSString*)domain;
- (void)setInstanceIdentifier:(NSString*)instance;
- (id)initWithIdentifier:(NSString*)identifier;
- (void)setBundleIdentifier:(NSString*)bundle;
- (void)setReferenceFrame:(CGRect)bounds;
- (void)setFrame:(CGRect)bounds;
- (void)setLevel:(NSInteger)level;
- (void)setUIApplicationElement:(BOOL)app;
- (void)setFillsDisplayBounds:(BOOL)fills;
- (void)setHasKeyboardFocus:(BOOL)focus;
- (id)addElement:(id)element;
- (void)invalidate;
@end
static id g_layout;
static id<IPALayout> g_visible;

static void start_layout(void) {
    id<IPALayout> config = [require_class("FBSDisplayLayoutPublisherConfiguration") new];
    [config setDomainIdentifier:@"com.apple.frontboard"];
    [config setInstanceIdentifier:@"com.apple.frontboard.main-display"];
    g_layout = [(Class<IPALayout>)require_class("FBSDisplayLayoutPublisher") publisherWithConfiguration:config];
    [g_layout activate];
}

static void publish_scene(NSString* scene, id display, CGRect bounds, long orientation) {
    if (!g_layout) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        [g_layout setDisplayConfiguration:display];
        [g_layout setInterfaceOrientation:orientation];
        id<IPALayout> element = [(id<IPALayout>)[require_class("FBSDisplayLayoutElement") alloc] initWithIdentifier:scene];
        [element setBundleIdentifier:g_bundle_id];
        [element setFrame:bounds];
        [element setReferenceFrame:bounds];
        [element setLevel:1];
        [element setUIApplicationElement:YES];
        [element setFillsDisplayBounds:YES];
        [element setHasKeyboardFocus:YES];
        g_visible = [(id<IPALayout>)g_layout addElement:element];
    });
}

static void report_exception(NSException* exception) {
    fprintf(stderr, "[scenehost] uncaught %s: %s\n%s\n", exception.name.UTF8String, exception.reason.UTF8String,
            [exception.callStackSymbols componentsJoinedByString:@"\n"].UTF8String);
    fflush(stderr);
}

// Host side of one App's workspace connection. Implements the methods the App
// calls on the host (FBSWorkspaceServiceClientInterface, FrontBoardServices).
@interface IPAWorkspaceClient : NSObject
@property(nonatomic, strong) id connection;
@property(nonatomic) BOOL sceneCreated;
@property(nonatomic, strong) id identity; // of that scene
@property(nonatomic, strong) id settings, clientSettings; // as last sent to the App and by it
@property(nonatomic) long held; // UIDeviceOrientation of the device in the hands of its user
@property(nonatomic) NSUInteger requested; // UIInterfaceOrientationMask of the App's last request, or 0
@end

NSDictionary* ipa_app_info(void) {
    char path[4096];
    if (proc_pidpath((int)ipa_host(IPADeviceApp, 0, 0, 0), path, sizeof path) <= 0) return nil;
    NSString* bundle = [NSString stringWithUTF8String:path].stringByDeletingLastPathComponent;
    return [NSDictionary dictionaryWithContentsOfFile:[bundle stringByAppendingPathComponent:@"Info.plist"]];
}

// Whether the App can have a part of the screen, on an iPad: it is made for one, does not ask for all of the screen and
// supports every orientation (21D61 SpringBoard -[SBApplication isMedusaCapable] 0x1d335c628).
static BOOL shares_screen(void) {
    // Not from UIDevice: it asks the service of this process, and waits.
    int (*answer)(CFStringRef, int) = (int (*)(CFStringRef, int))dlsym(RTLD_DEFAULT, "MGGetSInt32Answer");
    if (!answer || answer(CFSTR("DeviceClassNumber"), 1) != 3) return NO;
    NSDictionary* info = ipa_app_info();
    id (^value)(NSString*) = ^(NSString* key) { return info[[key stringByAppendingString:@"~ipad"]] ?: info[key]; };
    NSArray* families = value(@"UIDeviceFamily"), *orientations = value(@"UISupportedInterfaceOrientations");
    if (![families isKindOfClass:NSArray.class] || ![orientations isKindOfClass:NSArray.class]) return NO;
    BOOL tablet = NO;
    for (id family in families) tablet |= [family intValue] == 2;
    return tablet && ![value(@"UIRequiresFullScreen") boolValue] && [NSSet setWithArray:orientations].count == 4 &&
           (value(@"UILaunchStoryboardName") || value(@"UILaunchScreen") || value(@"UILaunchStoryboards"));
}

@implementation IPAWorkspaceClient
// The name of the scene an App starts with, and the workspace it is in.
// 21D61 FrontBoardServices 0x1a026ee70 (FBSSceneIdentity and its token)
// requires NSString identifier and workspace identifier plus an internal
// workspace identifier: a BSServiceConnectionEndpoint whose service is the
// workspace service. It is the endpoint this App connected to; the
// workspace name is SpringBoard's default workspace (BSServiceDomains
// Options.DefaultWorkspace in SpringBoard.app/Info.plist).
static NSString* default_scene(void) { return [NSString stringWithFormat:@"sceneID:%@-default", g_bundle_id]; }
static NSString* const kWorkspace = @"FBSceneManager";
static id workspace_endpoint(void) {
    return [require_class("BSServiceConnectionEndpoint")
        endpointForMachName:@"com.apple.frontboard.systemappservices"
                    service:[require_class("FBSWorkspaceServiceSpecification") identifier]
                   instance:nil];
}

- (void)createDefaultScene {
    if (self.sceneCreated) return;
    self.sceneCreated = YES;
    id display = [[require_class("UISDisplayContext") defaultContext] displayConfiguration];
    if (!display) {
        log_line(@"no display configuration (UISDisplayContext.defaultContext); scene not created");
        exit(71);
    }
    const CGRect bounds = [display bounds];
    const char *requested = getenv("IPA_SCENE_INTERFACE_ORIENTATION");
    long orientation = requested ? strtol(requested, NULL, 10) : 0;
    if (orientation < 1 || orientation > 4) orientation = bounds.size.width > bounds.size.height ? 3 : 1;
    // SpringBoard tells every scene whether the device is light or dark (UIApplicationSceneSettings).
    const char *dark = getenv("IPA_SCENE_INTERFACE_STYLE");
    const long style = dark && !strcmp(dark, "2") ? 2 : 1;
    id spec = [require_class("UIApplicationSceneSpecification") specification];
    id parameters = [[require_class("FBSMutableSceneParameters") alloc] initWithSpecification:spec];
    NSString* sceneID = default_scene();
    [parameters updateSettingsWithBlock:^(id settings) {
        [settings setDisplayConfiguration:display];
        [settings setFrame:bounds];
        [settings setForeground:YES];
        [(NSObject*)settings setLevel:1.0];
        [settings setInterfaceOrientation:orientation];
        // UIApplicationSceneSettings: 2 = alwaysAll, 1 = dynamic, the view controllers decide (0x1d32c4e20).
        [settings setInterfaceOrientationMode:shares_screen() ? 2 : 1];
        [settings setUserInterfaceStyle:style];
        // -[SBDeviceApplicationSceneHandle _populateSettingsWithDefaultStatusBarHeight:] 0x1d3744ef4: a phone on its side
        // has no status bar (UIKitCore 0x18a008848). UIKit turns the insets itself (0x18a0064ac), and where the screen
        // has none at the top it adds the bar, while there is one.
        const IPAEdges edges = screen_edges();
        const BOOL tablet = MIN(bounds.size.width, bounds.size.height) >= 744; // the narrowest iPad
        for (long side = 1; side <= 4; side++)
            [(id<IPASceneEdges>)settings setDefaultStatusBarHeight:side <= 2 || tablet ? edges.status_bar : 0 forOrientation:side];
        [(id<IPASceneEdges>)settings setSafeAreaInsetsPortrait:(IPAInsets){edges.top, 0, edges.bottom, 0}];
        [(id<IPASceneEdges>)settings setPeripheryInsets:(IPAInsets){edges.cutout, 0, 0, 0}];
        [(id<IPASceneEdges>)settings setHomeAffordanceOverlayAllowance:edges.home_bar];
        if ([settings respondsToSelector:@selector(setDeviceOrientation:)]) [settings setDeviceOrientation:orientation];
        if ([settings respondsToSelector:@selector(setPersistenceIdentifier:)]) [settings setPersistenceIdentifier:sceneID];
    }];
    id identity = [require_class("FBSSceneIdentity") identityForIdentifier:sceneID workspaceIdentifier:kWorkspace
                                               internalWorkspaceIdentifier:workspace_endpoint()];
    self.identity = identity;
    self.settings = [[parameters settings] copy];
    publish_scene(sceneID, display, bounds, orientation);
    self.held = orientation;
    id transition = [require_class("UIApplicationSceneTransitionContext") transitionContext];
    log_line([NSString stringWithFormat:@"creating scene %@ frame={{%g, %g}, {%g, %g}} orientation=%ld", sceneID,
              bounds.origin.x, bounds.origin.y, bounds.size.width, bounds.size.height, orientation]);
    [[self.connection remoteTarget] createSceneWithIdentity:identity parameters:parameters transitionContext:transition
                                                 completion:^(id first, id second) {
        log_line([NSString stringWithFormat:@"scene creation reply: %@ / %@", first, second]);
    }];
}

// --- FBSWorkspaceServiceClientInterface ---
- (void)handshakeWithRemnants:(id)remnants {
    log_line([NSString stringWithFormat:@"workspace handshake, remnants=%@", remnants]);
    [self createDefaultScene];
}
- (void)requestSceneWithOptions:(id)options completion:(void (^)(id, id))completion {
    log_line([NSString stringWithFormat:@"unimplemented: requestSceneWithOptions:%@", options]);
    exit(72);
}
- (void)createSceneWithOptions:(id)options completion:(void (^)(id, id))completion {
    log_line([NSString stringWithFormat:@"unimplemented: createSceneWithOptions:%@", options]);
    exit(72);
}
- (void)sceneID:(id)sceneID didUpdateClientSettingsWithDiff:(id)diff transitionContext:(id)context
     completion:(void (^)(id))completion {
    log_line([NSString stringWithFormat:@"client settings update %@: %@", sceneID, diff]);
    if (completion) completion(nil);
    if (diff) self.clientSettings = [diff settingsByApplyingToMutableCopyOfSettings:
        self.clientSettings ?: [require_class("UIApplicationSceneClientSettings") settings]];
    // -[UIWindowScene requestGeometryUpdateWithPreferences:errorHandler:] sends a _UIOrientationRequestAction along.
    // SpringBoard answers it at once (21D61 -[SBTraitsSceneOrientationRequestAssistant setUpForTransitionContextIfNeeded:]
    // 0x1d38e7744) and holds to it until the user turns the device (checkValidityAgainstUpdateReasons: 0x1d38e7550).
    for (id action in [context actions]) {
        if (![action respondsToSelector:@selector(requestedInterfaceOrientationMask)]) continue;
        self.requested = [action requestedInterfaceOrientationMask];
        if ([action canSendResponse]) [action sendResponse:[require_class("BSActionResponse") response]];
    }
    [self turnSceneAnimated:[context animationSettings]];
}
// The orientation of the scene follows the device, as far as the view controller on the screen supports it.
- (void)turnSceneAnimated:(id)animation {
    NSUInteger supported = [self.clientSettings supportedInterfaceOrientations];
    if (!supported) return; // the App has not said yet
    if (supported & self.requested) supported &= self.requested;
    const long now = [self.settings interfaceOrientation];
    const long order[] = {self.held, now, 1, 3, 4, 2};
    long next = now;
    for (size_t i = 0; i < sizeof order / sizeof *order; i++)
        if (supported & 1ul << order[i]) { next = order[i]; break; }
    if (next == now) return;
    id settings = [self.settings mutableCopy];
    [settings setInterfaceOrientation:next]; // the frame stays as it is: on the panel, which is upright in portrait
    if (g_layout) dispatch_async(dispatch_get_main_queue(), ^{ [g_layout setInterfaceOrientation:next]; });
    id diff = [require_class("FBSSceneSettingsDiff") diffFromSettings:self.settings toSettings:settings];
    self.settings = [settings copy];
    id transition = [require_class("UIApplicationSceneTransitionContext") transitionContext];
    [transition setAnimationSettings:animation]; // the App has said how long, and 0 before it is on the screen
    log_line([NSString stringWithFormat:@"the scene turns from %ld to %ld", now, next]);
    [[self.connection remoteTarget] sceneID:self.identity updateWithSettingsDiff:diff transitionContext:transition
                                 completion:^(id response, NSError* error) {
        if (error) log_line([NSString stringWithFormat:@"the scene could not turn: %@", error]);
    }];
}
- (void)sceneID:(id)sceneID sendMessage:(id)message withResponse:(void (^)(id))response {
    log_line([NSString stringWithFormat:@"unimplemented: scene message %@: %@", sceneID, message]);
    exit(72);
}
- (void)workspaceID:(id)workspaceID sendActions:(id)actions completion:(void (^)(id))completion {
    log_line([NSString stringWithFormat:@"workspace actions %@: %@", workspaceID, actions]);
    if (completion) completion(nil);
}
- (void)sceneID:(id)sceneID didReceiveActions:(id)actions forExtension:(id)extension {
    log_line([NSString stringWithFormat:@"scene actions %@ (%@): %@", sceneID, extension, actions]);
}
@end

// Host side of com.apple.uis.applicationSupportService
// (UISApplicationSupportXPCServerInterface). The shipped
// UISApplicationSupportService registers every client with FrontBoard's
// FBProcessManager, which requires RunningBoard (runningboardd); this object
// answers the same interface with the real UISApplicationInitializationContext.
@interface IPAApplicationSupport : NSObject
@property(nonatomic, strong) id context;
@end

@implementation IPAApplicationSupport
- (void)initializeClientWithParameters:(id)parameters completion:(void (^)(id, id))completion {
    // 21D61 -[UISApplicationSupportService initializeClientWithParameters:completion:]
    // calls completion(context, error) (0x196a70f18..0x196a70f2c).
    log_line([NSString stringWithFormat:@"initialize client, parameters=%@", parameters]);
    completion(self.context, nil);
}
- (void)destroyScenesPersistentIdentifiers:(id)identifiers animationType:(id)type destroySessions:(id)destroy
                                completion:(void (^)(id))completion {
    log_line([NSString stringWithFormat:@"unimplemented: destroy scenes %@", identifiers]);
    exit(72);
}
- (void)requestPasscodeUnlockUIWithCompletion:(void (^)(id))completion {
    log_line(@"unimplemented: requestPasscodeUnlockUI");
    exit(72);
}
@end

// _UIKeyboardArbiterLink, with the methods of the shipped _UIKeyboardArbiterHost
// (21D61 KeyboardArbiter 0x206eaaacc..0x206eab31c). That one creates the scene in
// which SpringBoard shows the keyboard window of an App over other Apps. Here
// the App shows its windows itself, so there is no such scene to attach to. The
// creation still succeeds: a failure is tried again for ever.
@interface IPAKeyboardLink : NSObject
@property(nonatomic, weak) id owner;
@end
@implementation IPAKeyboardLink
- (NSString*)serviceName { return [require_class("_UIRemoteKeyboards") serviceName]; }
- (void)connectWithQueue:(dispatch_queue_t)queue {}
- (void)createSceneWithCompletion:(void (^)(BOOL))completion {
    if (completion) completion(YES);
    [self.owner activateClients];
}
- (BOOL)isAvailable { return NO; } // the arbiter then attaches no layer (0x206e9dfe4)
- (void)attach:(id)layer {}
- (void)detach:(id)layer {}
- (void)updateSceneSettings {}
@end

@interface IPASceneHost : NSObject
@property(nonatomic, strong) NSMutableArray* clients;
@property(nonatomic, strong) id workspaceListener;
@property(nonatomic, strong) id supportListener;
@property(nonatomic, strong) IPAApplicationSupport* support;
@end

static IPASceneHost* g_host;

// An App opens an address of its own. SpringBoard brings it to the front with a UISOpenURLAction in the transition of its
// scene, and names who asked (21D61 UIKitCore +[UISceneOpenURLOptions _optionsFromPayload:sourceProcessHandle:]
// 0x18b2d0cc8). It is in the front already, so the settings stay as they are.
void ipa_open_in_app(NSURL* url, void (^done)(NSError* error)) {
    dispatch_async(g_queue, ^{
        IPAWorkspaceClient* client = g_host.clients.lastObject;
        if (!client.sceneCreated) return done([NSError errorWithDomain:NSOSStatusErrorDomain code:-10814 userInfo:nil]);
        id transition = [require_class("UIApplicationSceneTransitionContext") transitionContext];
        [transition setPayload:@{@"UIApplicationLaunchOptionsSourceApplicationKey" : g_bundle_id}];
        [transition setActions:[NSSet setWithObject:[[require_class("UISOpenURLAction") alloc] initWithURL:url]]];
        id diff = [require_class("FBSSceneSettingsDiff") diffFromSettings:client.settings toSettings:client.settings];
        log_line([NSString stringWithFormat:@"the App opens its own address, scheme %@", url.scheme]);
        [[client.connection remoteTarget] sceneID:client.identity updateWithSettingsDiff:diff transitionContext:transition
                                       completion:^(id response, NSError* error) { done(error); }];
    });
}

@implementation IPASceneHost
- (void)listener:(id)listener didReceiveConnection:(id)connection withContext:(id)context {
    if (listener == self.supportListener) {
        // Same configuration as the shipped service's handler (0x196a852f4):
        // interface "com.apple.uis.applicationSupportService" whose server
        // protocol is UISApplicationSupportXPCServerInterface, userInteractive.
        id interface = [require_class("BSMutableServiceInterface")
            interfaceWithIdentifier:@"com.apple.uis.applicationSupportService"];
        [interface setServer:[require_class("BSObjCProtocol")
                                 protocolForProtocol:objc_getProtocol("UISApplicationSupportXPCServerInterface")]];
        IPAApplicationSupport* support = self.support;
        [connection configureConnection:^(id config) {
            [config setServiceQuality:[require_class("BSServiceQuality") userInteractive]];
            [config setInterface:interface];
            [config setInterfaceTarget:support];
            [config setTargetQueue:g_queue];
            [config setInvalidationHandler:^(id c) { log_line(@"support connection invalidated"); }];
        }];
        [connection activate];
        log_line(@"application support connection activated");
        return;
    }
    log_line([NSString stringWithFormat:@"workspace connection %@", connection]);
    IPAWorkspaceClient* client = [IPAWorkspaceClient new];
    client.connection = connection;
    // The listener has its own delivery context. Serialize membership
    // with openURL and shutdown, before activation can deliver a handshake.
    dispatch_async(g_queue, ^{ [self.clients addObject:client]; });
    __weak IPAWorkspaceClient* weakClient = client;
    Class spec = require_class("FBSWorkspaceServiceSpecification");
    [connection configureConnection:^(id config) {
        [config setServiceQuality:[spec serviceQuality]];
        [config setInterface:[spec interface]];
        [config setInterfaceTarget:client];
        [config setTargetQueue:g_queue];
        [config setActivationHandler:^(id c) { log_line(@"workspace connection activated"); }];
        [config setInterruptionHandler:^(id c) { log_line(@"workspace connection interrupted"); }];
        [config setInvalidationHandler:^(id c) {
            log_line(@"workspace connection invalidated");
            dispatch_async(g_queue, ^{
                IPAWorkspaceClient* retired = weakClient;
                if (!retired) return;
                [g_host.clients removeObjectIdenticalTo:retired];
                retired.connection = nil;
            });
        }];
    }];
    [connection activate];
    // The lock screen and the search field of SpringBoard have started the input methods (kbd) long before an App shows
    // its first keyboard, which waits for them (-[UIKeyboardTaskQueue waitUntilAllTasksAreFinished] 0x18ac43b4c). A job
    // starts at the first lookup of one of its names. Later than the launch of the App, which needs the processor more.
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 8 * NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            mach_port_t input = MACH_PORT_NULL;
            if (bootstrap_look_up(bootstrap_port, "com.apple.TextInput", &input) == KERN_SUCCESS) mach_port_deallocate(mach_task_self(), input);
        });
    });
}
@end

// The user closed the App's window: the runner sends SIGTERM. As when an App is left on a device, its scene goes to
// the background first. Then the App is asked to end by itself (21D61 FrontBoard -[FBProcess
// _lock_consumeLock_performGracefulKill] 0x1a851bc90): UIKit waits for the background tasks, calls
// applicationWillTerminate: and exits (-[UIApplication workspaceShouldExit:withTransitionContext:] 0x18ade84e4). Some
// Apps never end a background task, so UIKit is asked again without the wait. The runner has the last word (main.cpp).
static const int64_t kBackgroundTasks = 2 * NSEC_PER_SEC;

static void ask_to_leave(IPAWorkspaceClient* client, BOOL wait) {
    id transition = [require_class("UIApplicationSceneTransitionContext") transitionContext];
    [transition setWaitForBackgroundTaskCompletion:wait];
    [[client.connection remoteTarget] willTerminateWithTransitionContext:transition];
}

static void close_app(IPASceneHost* host) {
    IPAWorkspaceClient* client = host.clients.lastObject;
    if (!client.sceneCreated) {
        log_line(@"closed before the App had a scene"); // nothing to save
        exit(0);
    }
    id settings = client.settings, background = [settings mutableCopy];
    [background setForeground:NO];
    if (g_layout) dispatch_async(dispatch_get_main_queue(), ^{
        [g_visible invalidate];
        g_visible = nil;
    });
    id diff = [require_class("FBSSceneSettingsDiff") diffFromSettings:settings toSettings:background];
    log_line(@"window closed; the App leaves the foreground");
    [[client.connection remoteTarget] sceneID:client.identity updateWithSettingsDiff:diff
                            transitionContext:[require_class("UIApplicationSceneTransitionContext") transitionContext]
                                   completion:^(id response, NSError* error) {
        dispatch_async(g_queue, ^{
            if (error) log_line([NSString stringWithFormat:@"the scene could not enter the background: %@", error]);
            ask_to_leave(client, YES);
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, kBackgroundTasks), g_queue, ^{ ask_to_leave(client, NO); });
        });
    }];
}

int main(int argc, char** argv) {
    @autoreleasepool {
        // First: the frameworks loaded below are RunningBoard clients that
        // make synchronous requests to this process's own service.
        NSString* app = argc > 1 ? [NSString stringWithUTF8String:argv[1]] : nil;
        ipa_start_runningboard(dispatch_queue_create("dev.ipaworkbench.runningboard", DISPATCH_QUEUE_SERIAL), app);
        if (getenv("IPA_BUILD_LAUNCH_SERVICES")) return ipa_build_launch_services();
        ipa_start_containers(app);
        ipa_start_launch_services();
        ipa_start_open_links();
        ipa_start_identifiers();
        ipa_start_attribution();
        ipa_start_location(app);
        const bool camera = ipa_start_privacy();
        ipa_start_alerts();
        ipa_start_share_sheet();
        static const char* images[] = {
            "/System/Library/PrivateFrameworks/BoardServices.framework/BoardServices",
            "/System/Library/PrivateFrameworks/FrontBoardServices.framework/FrontBoardServices",
            "/System/Library/PrivateFrameworks/UIKitServices.framework/UIKitServices",
            "/System/Library/PrivateFrameworks/UIKitCore.framework/UIKitCore",
        };
        for (size_t i = 0; i < sizeof images / sizeof *images; i++)
            if (!dlopen(images[i], RTLD_NOW)) {
                fprintf(stderr, "[scenehost] dlopen %s: %s\n", images[i], dlerror());
                return 70;
            }
        NSSetUncaughtExceptionHandler(report_exception);
        g_bundle_id = argc > 1 ? [NSString stringWithUTF8String:argv[1]] : @"unknown";
        g_queue = dispatch_queue_create("dev.ipaworkbench.scenehost", DISPATCH_QUEUE_SERIAL);
        class_addProtocol([IPAWorkspaceClient class], objc_getProtocol("FBSWorkspaceServiceClientInterface"));
        class_addProtocol([IPASceneHost class], objc_getProtocol("BSServiceConnectionListenerDelegate"));

        // Application initialization context: the display and device the App
        // starts on, from the same virtual display UIScreen reads.
        id display = [[require_class("UISDisplayContext") defaultContext] mutableCopy];
        const IPAEdges edges = screen_edges();
        id<IPAEdgeInfo> info = [[require_class("UISApplicationSupportDisplayEdgeInfo") alloc] init];
        id (^insets)(double, double) = ^id(double top, double bottom) {
            return [(id<IPAEdgeInfo>)[require_class("UISApplicationSupportDisplayEdgeInsetsWrapper") alloc]
                initWithTop:top left:0 bottom:bottom right:0];
        };
        [info setSafeAreaInsetsPortrait:insets(edges.top, edges.bottom)];
        [info setPeripheryInsets:insets(edges.cutout, 0)];
        [info setHomeAffordanceOverlayAllowance:@(edges.home_bar)];
        [(id<IPAEdgeInfo>)display setDisplayEdgeInfo:info];
        id device = [require_class("UISDeviceContext") defaultContext];
        if (!display || !device) {
            log_line([NSString stringWithFormat:@"initialization context incomplete: display=%@ device=%@", display, device]);
            return 71;
        }
        id context = [[require_class("UISMutableApplicationInitializationContext") alloc] init];
        [context setMainDisplayContext:display];
        [context setLaunchDisplayContext:display];
        [context setDeviceContext:device];
        // Which scene is the default one, for an App with a single window (SpringBoard 0x1d38a41a4). UIKit looks for it
        // (-[UIApplication _defaultSceneIfExists] 0x18a16ad88) to answer -statusBarFrame and the like.
        NSDictionary* manifest = ipa_app_info()[@"UIApplicationSceneManifest"];
        if (![manifest isKindOfClass:NSDictionary.class] || ![manifest[@"UIApplicationSupportsMultipleScenes"] boolValue])
            [(id<IPASceneToken>)context setDefaultSceneToken:
                [(id<IPASceneToken>)[require_class("FBSSceneIdentityToken") alloc] initWithIdentifier:default_scene()
                                                                                            workspace:kWorkspace
                                                                                             endpoint:workspace_endpoint()]];
        IPASceneHost* host = [IPASceneHost new];
        host.clients = [NSMutableArray array];
        g_host = host;
        static dispatch_source_t closed;
        closed = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, g_queue);
        dispatch_source_set_event_handler(closed, ^{ close_app(host); });
        dispatch_resume(closed);
        signal(SIGTERM, SIG_IGN); // the source gets it all the same
        host.support = [IPAApplicationSupport new];
        host.support.context = context;
        class_addProtocol([IPAApplicationSupport class], objc_getProtocol("UISApplicationSupportXPCServerInterface"));
        host.supportListener = [require_class("BSServiceConnectionListener") listenerWithConfigurator:^(id config) {
            [config setDomain:@"com.apple.frontboard"];
            [config setService:@"com.apple.uis.applicationSupportService"];
            [config setDelegate:(id)host];
        }];
        if (camera) start_layout();
        [host.supportListener activate];
        log_line(@"application support service listening");
        NSString* workspaceService = [require_class("FBSWorkspaceServiceSpecification") identifier];
        host.workspaceListener = [require_class("BSServiceConnectionListener") listenerWithConfigurator:^(id config) {
            [config setDomain:@"com.apple.frontboard"];
            [config setService:workspaceService];
            [config setDelegate:(id)host];
        }];
        [host.workspaceListener activate];
        log_line([NSString stringWithFormat:@"workspace service %@ listening", workspaceService]);
        fflush(stderr);
        // The role of InputUI.app for text fields: the shipped service class
        // keeps the sessions. It has no delegate, so nothing is suggested.
        void* text = dlopen("/System/Library/PrivateFrameworks/RemoteTextInput.framework/RemoteTextInput", RTLD_NOW);
        NSString* __unsafe_unretained* names[3] = {NULL};
        static const char* symbols[3] = {"RTIInputUIServiceMachNameiOS", "RTIInputUIServiceName", "RTIServiceAutoFillName"};
        static NSMutableArray* text_services;
        text_services = [NSMutableArray array];
        for (int i = 0; i < 3; i++)
            if (!text || !(names[i] = (NSString * __unsafe_unretained*)dlsym(text, symbols[i]))) {
                log_line([NSString stringWithFormat:@"missing %s", symbols[i]]);
                return 70;
            }
        for (int i = 1; i < 3; i++) {
            id service = [require_class("RTIInputSystemUIService") sharedServiceWithDomainName:*names[0] serviceName:*names[i]];
            [service setEnabled:YES];
            [text_services addObject:service];
            log_line([NSString stringWithFormat:@"text input service %@ %@ listening", *names[0], *names[i]]);
        }
        // SpringBoard's keyboard arbiter: which process shows the keyboard.
        if (!dlopen("/System/Library/PrivateFrameworks/KeyboardArbiter.framework/KeyboardArbiter", RTLD_NOW)) {
            log_line([NSString stringWithFormat:@"KeyboardArbiter: %s", dlerror()]);
            return 70;
        }
        static IPAKeyboardLink* link;
        static id arbiter;
        link = [IPAKeyboardLink new];
        // updateKeyboardSceneSettings changes that scene through FBSceneManager.
        Class shipped = require_class("_UIKeyboardArbiter");
        Class without_scene = objc_allocateClassPair(shipped, "IPAKeyboardArbiter", 0);
        SEL settings = sel_registerName("updateKeyboardSceneSettings");
        Method method = class_getInstanceMethod(shipped, settings);
        if (!method) { log_line(@"missing -[_UIKeyboardArbiter updateKeyboardSceneSettings]"); return 70; }
        class_addMethod(without_scene, settings, imp_implementationWithBlock(^(id self) {}), method_getTypeEncoding(method));
        objc_registerClassPair(without_scene);
        arbiter = [[without_scene alloc] initWithLink:link];
        if (!link.owner) link.owner = arbiter;
        [arbiter resume];
        log_line([NSString stringWithFormat:@"keyboard arbiter listening on %@", link.serviceName]);
        dispatch_main();
    }
}
