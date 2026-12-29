// 21D61 CMIO discovery in an isolated test App. Publish one video format,
// never grant stream access or acquire a frame. No device is added to the runner.
#import <UIKit/UIKit.h>
#import <AVFoundation/AVFoundation.h>
#include <dlfcn.h>

@interface NSObject (CMIO)
- (instancetype)initWithSource:(id)source clientQueue:(dispatch_queue_t)queue;
+ (void)startServiceWithProvider:(id)provider;
- (instancetype)initWithLocalizedName:(NSString *)name deviceID:(NSUUID *)uuid source:(id)source;
- (instancetype)initWithLocalizedName:(NSString *)name streamID:(NSUUID *)uuid direction:(NSInteger)direction
                            clockType:(NSInteger)clockType source:(id)source;
- (instancetype)initWithFormatDescription:(CMFormatDescriptionRef)format maxFrameDuration:(CMTime)max
                         minFrameDuration:(CMTime)min validFrameDurations:(NSArray *)values;
- (BOOL)addDevice:(id)device error:(NSError **)error;
- (BOOL)addStream:(id)stream error:(NSError **)error;
@end

static id key(const char *name) {
    NSString *const *symbol = (NSString *const *)dlsym(RTLD_DEFAULT, name);
    return symbol ? *symbol : nil;
}

@interface CameraStream : NSObject
@property(nonatomic, strong) NSArray *formats;
@end
@implementation CameraStream
- (NSSet *)availableProperties {
    return [NSSet setWithObjects:key("CMIOExtensionPropertyStreamActiveFormatIndex"),
        key("CMIOExtensionPropertyStreamFrameDuration"), key("CMIOExtensionPropertyStreamMaxFrameDuration"), nil];
}
- (id)streamPropertiesForProperties:(NSSet *)properties error:(NSError **)error {
    id p = [[NSClassFromString(@"CMIOExtensionStreamProperties") alloc] initWithDictionary:@{}];
    [p setValue:@0 forKey:@"activeFormatIndex"];
    NSDictionary *duration = CFBridgingRelease(CMTimeCopyAsDictionary(CMTimeMake(1, 30), NULL));
    [p setValue:duration forKey:@"frameDuration"];
    [p setValue:duration forKey:@"maxFrameDuration"];
    puts("CMIO stream properties");
    return p;
}
- (BOOL)setStreamProperties:(id)properties error:(NSError **)error { return NO; }
- (BOOL)authorizedToStartStreamForClient:(id)client { return NO; }
- (BOOL)startStreamAndReturnError:(NSError **)error { return NO; }
- (BOOL)stopStreamAndReturnError:(NSError **)error { return YES; }
@end

@interface CameraDevice : NSObject
@end
@implementation CameraDevice
- (NSSet *)availableProperties {
    return [NSSet setWithObjects:key("CMIOExtensionPropertyDeviceModel"),
            key("CMIOExtensionPropertyDeviceTransportType"), nil];
}
- (id)devicePropertiesForProperties:(NSSet *)properties error:(NSError **)error {
    id p = [[NSClassFromString(@"CMIOExtensionDeviceProperties") alloc] initWithDictionary:@{}];
    [p setValue:@"Discovery probe" forKey:@"model"];
    [p setValue:@((uint32_t)'virt') forKey:@"transportType"];
    puts("CMIO device properties");
    return p;
}
- (BOOL)setDeviceProperties:(id)properties error:(NSError **)error { return NO; }
@end

@interface Registration : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@property(nonatomic, strong) id provider;
@property(nonatomic, strong) CameraDevice *camera;
@property(nonatomic, strong) CameraStream *stream;
@property(nonatomic) BOOL connected;
@end

@implementation Registration
- (NSSet *)availableProperties { return [NSSet set]; }
- (id)providerPropertiesForProperties:(NSSet *)properties error:(NSError **)error {
    printf("CMIO properties %lu\n", (unsigned long)properties.count);
    return [[NSClassFromString(@"CMIOExtensionProviderProperties") alloc] initWithDictionary:@{}];
}
- (BOOL)setProviderProperties:(id)properties error:(NSError **)error { return NO; }
- (BOOL)connectClient:(id)client error:(NSError **)error {
    puts("CMIO connected");
    self.connected = YES;
    return YES;
}
- (void)disconnectClient:(id)client { puts("CMIO disconnect"); }

- (void)start {
    if (!dlopen("/System/Library/Frameworks/CoreMediaIO.framework/CoreMediaIO", RTLD_NOW)) exit(2);
    Class provider = NSClassFromString(@"CMIOExtensionProvider");
    self.provider = [[provider alloc] initWithSource:self clientQueue:dispatch_get_main_queue()];
    if (!self.provider) exit(3);
    CMVideoFormatDescriptionRef format = NULL;
    if (CMVideoFormatDescriptionCreate(NULL, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, 640, 480, NULL, &format)) exit(6);
    self.stream = [CameraStream new];
    self.camera = [CameraDevice new];
    self.stream.formats = @[[[NSClassFromString(@"CMIOExtensionStreamFormat") alloc]
        initWithFormatDescription:format maxFrameDuration:CMTimeMake(1, 30)
        minFrameDuration:CMTimeMake(1, 30) validFrameDurations:nil]];
    CFRelease(format);
    id device = [[NSClassFromString(@"CMIOExtensionDevice") alloc]
        initWithLocalizedName:@"Discovery probe" deviceID:NSUUID.UUID source:self.camera];
    id stream = [[NSClassFromString(@"CMIOExtensionStream") alloc]
        initWithLocalizedName:@"VGA" streamID:NSUUID.UUID direction:0 clockType:0 source:self.stream];
    NSError *error = nil;
    if (![device addStream:stream error:&error] || ![self.provider addDevice:device error:&error]) {
        printf("CMIO add error %s\n", error.description.UTF8String);
        exit(7);
    }
    puts("CMIO added");
    [provider startServiceWithProvider:self.provider];
    puts("CMIO service started");

    // CoreMediaIO 0x222007650, 0x2220086d0. libxpc xpc_set_event 0x1f1f30b7c.
    void *(*dictionary)(const char **, void **, size_t) = dlsym(RTLD_DEFAULT, "xpc_dictionary_create");
    void (*set)(void *, const char *, const char *) = dlsym(RTLD_DEFAULT, "xpc_dictionary_set_string");
    void (*event)(const char *, const char *, void *) = dlsym(RTLD_DEFAULT, "xpc_set_event");
    void (*release)(void *) = dlsym(RTLD_DEFAULT, "xpc_release");
    if (!dictionary || !set || !event || !release) exit(4);
    const char *name = NSBundle.mainBundle.bundleIdentifier.UTF8String;
    void *descriptor = dictionary(NULL, NULL, 0);
    set(descriptor, "CMIOExtensionBundleIdentifier", name);
    event("com.apple.cmio.registerassistantservice.system-extensions.matching", name, descriptor);
    release(descriptor);
    puts("CMIO subscribed");
    AVCaptureDevice *initial = [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeVideo];
    printf("CMIO video=%d\n", initial != nil);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5*NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        NSArray *devices = [AVCaptureDeviceDiscoverySession discoverySessionWithDeviceTypes:@[key("AVCaptureDeviceTypeExternal")]
            mediaType:AVMediaTypeVideo position:AVCaptureDevicePositionUnspecified].devices;
        printf("CMIO connected=%d external=%lu\n", self.connected, (unsigned long)devices.count);
        for (AVCaptureDevice *camera in devices)
            printf("CMIO camera %s %s formats=%lu\n", camera.localizedName.UTF8String, camera.deviceType.UTF8String,
                   (unsigned long)camera.formats.count);
        exit(self.connected && devices.count == 1 ? 0 : 5);
    });
}
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    [self.window makeKeyAndVisible];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{ [self start]; });
    return YES;
}
@end
int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, @"Registration"); }
}
