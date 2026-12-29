// Services that games query while they start: controllers, haptics, motion,
// in-app purchases, Game Center, photos, location, notifications, tracking,
// audio, battery and iCloud key-value storage. Each step prints a line
// before it starts and one with its answer, so that a stop names the service.
// Asynchronous answers are awaited for at most 10 seconds each; a missing
// callback is printed, not treated as an answer.
#import <AVFoundation/AVFoundation.h>
#import <AppTrackingTransparency/AppTrackingTransparency.h>
#import <CoreHaptics/CoreHaptics.h>
#import <CoreLocation/CoreLocation.h>
#import <CoreMotion/CoreMotion.h>
#import <GameController/GameController.h>
#import <GameKit/GameKit.h>
#import <Photos/Photos.h>
#import <StoreKit/StoreKit.h>
#import <UIKit/UIKit.h>
#import <UserNotifications/UserNotifications.h>
#include <stdio.h>

static void step(const char* name) {
    printf("step %s\n", name);
    fflush(stdout);
}

// Runs the main run loop until `done` is set or 10 seconds pass.
static BOOL await(BOOL* done) {
    NSDate* limit = [NSDate dateWithTimeIntervalSinceNow:10];
    while (!*done && [limit timeIntervalSinceNow] > 0)
        [NSRunLoop.mainRunLoop runMode:NSDefaultRunLoopMode beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.05]];
    return *done;
}

@interface GameServicesDelegate : UIResponder <UIApplicationDelegate, SKProductsRequestDelegate, SKPaymentTransactionObserver>
@property(nonatomic, strong) UIWindow* window;
@property(nonatomic) BOOL productsAnswered;
@end

@implementation GameServicesDelegate
- (void)productsRequest:(SKProductsRequest*)request didReceiveResponse:(SKProductsResponse*)response {
    printf("storekit products %lu invalid %lu\n", (unsigned long)response.products.count,
           (unsigned long)response.invalidProductIdentifiers.count);
    self.productsAnswered = YES;
}
- (void)request:(SKRequest*)request didFailWithError:(NSError*)error {
    printf("storekit request failed %s %ld\n", error.domain.UTF8String, (long)error.code);
    self.productsAnswered = YES;
}
- (void)paymentQueue:(SKPaymentQueue*)queue updatedTransactions:(NSArray<SKPaymentTransaction*>*)transactions {
    printf("storekit transactions %lu\n", (unsigned long)transactions.count);
}

- (BOOL)application:(UIApplication*)application didFinishLaunchingWithOptions:(NSDictionary*)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    self.window.backgroundColor = UIColor.blackColor;
    [self.window makeKeyAndVisible];
    [self performSelector:@selector(run) withObject:nil afterDelay:0]; // not a block of the main queue: the callbacks arrive there
    return YES;
}

- (void)run {
    step("controllers");
    [GCController startWirelessControllerDiscoveryWithCompletionHandler:nil];
    printf("controllers %lu keyboard %d mouse %lu\n", (unsigned long)GCController.controllers.count,
           GCKeyboard.coalescedKeyboard != nil, (unsigned long)GCMouse.mice.count);
    [GCController stopWirelessControllerDiscovery];

    step("haptics");
    id<CHHapticDeviceCapability> capability = [CHHapticEngine capabilitiesForHardware];
    printf("haptics supported %d\n", capability.supportsHaptics);
    NSError* error = nil;
    CHHapticEngine* engine = [[CHHapticEngine alloc] initAndReturnError:&error];
    printf("haptic engine %d %ld\n", engine != nil, (long)error.code);
    if (engine) {
        __block BOOL started = NO;
        [engine startWithCompletionHandler:^(NSError* startError) {
            printf("haptic engine started %ld\n", (long)startError.code);
            started = YES;
        }];
        if (!await(&started)) puts("haptic engine start: no callback");
        [engine stopWithCompletionHandler:nil];
    }
    UIImpactFeedbackGenerator* impact = [[UIImpactFeedbackGenerator alloc] initWithStyle:UIImpactFeedbackStyleMedium];
    [impact prepare];
    [impact impactOccurred];
    puts("impact feedback");

    step("motion");
    CMMotionManager* motion = [CMMotionManager new];
    printf("motion accelerometer %d gyro %d device %d\n", motion.accelerometerAvailable, motion.gyroAvailable,
           motion.deviceMotionAvailable);
    if (motion.deviceMotionAvailable) {
        __block BOOL updated = NO;
        motion.deviceMotionUpdateInterval = 1.0 / 60;
        [motion startDeviceMotionUpdatesToQueue:NSOperationQueue.mainQueue withHandler:^(CMDeviceMotion* data, NSError* motionError) {
            if (!updated) printf("device motion gravity z %.2f error %ld\n", data.gravity.z, (long)motionError.code);
            updated = YES;
        }];
        if (!await(&updated)) puts("device motion: no update");
        [motion stopDeviceMotionUpdates];
    }

    step("storekit");
    printf("storekit can pay %d\n", SKPaymentQueue.canMakePayments);
    [SKPaymentQueue.defaultQueue addTransactionObserver:self];
    SKProductsRequest* products = [[SKProductsRequest alloc] initWithProductIdentifiers:[NSSet setWithObject:@"dev.ipaworkbench.coins"]];
    products.delegate = self;
    [products start];
    BOOL answered = NO;
    NSDate* limit = [NSDate dateWithTimeIntervalSinceNow:10];
    while (!self.productsAnswered && [limit timeIntervalSinceNow] > 0)
        [NSRunLoop.mainRunLoop runMode:NSDefaultRunLoopMode beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.05]];
    answered = self.productsAnswered;
    if (!answered) puts("storekit products: no callback");

    step("gamekit");
    __block BOOL authenticated = NO;
    GKLocalPlayer.localPlayer.authenticateHandler = ^(UIViewController* controller, NSError* gameError) {
        if (!authenticated)
            printf("gamekit authenticate controller %d error %s %ld\n", controller != nil,
                   gameError ? gameError.domain.UTF8String : "none", (long)gameError.code);
        authenticated = YES;
    };
    if (!await(&authenticated)) puts("gamekit authenticate: no callback");

    step("photos");
    printf("photos status %ld\n", (long)[PHPhotoLibrary authorizationStatusForAccessLevel:PHAccessLevelReadWrite]);

    step("location");
    CLLocationManager* location = [CLLocationManager new];
    printf("location status %d services %d\n", location.authorizationStatus, CLLocationManager.locationServicesEnabled);

    step("notifications");
    __block BOOL settings = NO;
    [UNUserNotificationCenter.currentNotificationCenter getNotificationSettingsWithCompletionHandler:^(UNNotificationSettings* s) {
        printf("notifications status %ld\n", (long)s.authorizationStatus);
        settings = YES;
    }];
    if (!await(&settings)) puts("notifications settings: no callback");

    step("tracking");
    printf("tracking status %lu\n", (unsigned long)ATTrackingManager.trackingAuthorizationStatus);

    step("audio");
    AVAudioSession* session = AVAudioSession.sharedInstance;
    BOOL category = [session setCategory:AVAudioSessionCategoryAmbient error:&error];
    BOOL active = [session setActive:YES error:&error];
    printf("audio category %d active %d other audio %d\n", category, active, session.otherAudioPlaying);

    step("device");
    UIDevice.currentDevice.batteryMonitoringEnabled = YES;
    printf("battery state %ld level %.2f thermal %ld low power %d\n", (long)UIDevice.currentDevice.batteryState,
           UIDevice.currentDevice.batteryLevel, (long)NSProcessInfo.processInfo.thermalState,
           NSProcessInfo.processInfo.lowPowerModeEnabled);

    step("icloud");
    NSUbiquitousKeyValueStore* store = NSUbiquitousKeyValueStore.defaultStore;
    [store setLongLong:7 forKey:@"level"];
    printf("icloud kvs synchronize %d token %d\n", [store synchronize], NSFileManager.defaultManager.ubiquityIdentityToken != nil);

    puts("game services finished");
    fflush(stdout);
    exit(0);
}
@end

int main(int argc, char** argv) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass([GameServicesDelegate class]));
    }
}
