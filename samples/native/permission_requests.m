// What Apps ask the system for and then wait on: permissions, links, the photo library, pickers. On a device every one
// of these answers, if only with "no". Each step prints its answer and how long it took; a missing callback is printed.
#import <AppTrackingTransparency/AppTrackingTransparency.h>
#import <AuthenticationServices/AuthenticationServices.h>
#import <AVFoundation/AVFoundation.h>
#import <Contacts/Contacts.h>
#import <CoreBluetooth/CoreBluetooth.h>
#import <CoreLocation/CoreLocation.h>
#import <CoreMotion/CoreMotion.h>
#import <CoreTelephony/CTCellularData.h>
#import <EventKit/EventKit.h>
#import <LocalAuthentication/LocalAuthentication.h>
#import <Photos/Photos.h>
#import <PhotosUI/PhotosUI.h>
#import <Speech/Speech.h>
#import <StoreKit/StoreKit.h>
#import <UIKit/UIKit.h>
#import <UserNotifications/UserNotifications.h>
#include <stdio.h>

static const char* g_step;
static NSDate* g_began;
static BOOL g_answered;

static void answer(NSString* what) {
    dispatch_block_t say = ^{
        printf("%s: %s, %.0f ms%s\n", g_step, what.UTF8String, -g_began.timeIntervalSinceNow * 1000, g_answered ? " (again)" : "");
        fflush(stdout);
        g_answered = YES;
    };
    NSThread.isMainThread ? say() : dispatch_async(dispatch_get_main_queue(), say);
}

static int g_locations;

static void ask(const char* name, dispatch_block_t question) {
    g_step = name;
    g_began = [NSDate date];
    g_answered = NO;
    question();
    NSDate* limit = [NSDate dateWithTimeIntervalSinceNow:6];
    while (!g_answered && limit.timeIntervalSinceNow > 0)
        [NSRunLoop.mainRunLoop runMode:NSDefaultRunLoopMode beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.02]];
    if (!g_answered) answer(@"no callback");
}

static NSString* said(NSError* error) { return error ? [NSString stringWithFormat:@"%@ %ld", error.domain, (long)error.code] : @"no error"; }

@interface RequestsDelegate : UIResponder <UIApplicationDelegate, CLLocationManagerDelegate, CBCentralManagerDelegate, SKRequestDelegate,
                                           ASAuthorizationControllerDelegate, ASAuthorizationControllerPresentationContextProviding>
@property(nonatomic, strong) UIWindow* window;
@property(nonatomic, strong) NSMutableArray* kept;
@end

@implementation RequestsDelegate
- (BOOL)application:(UIApplication*)application didFinishLaunchingWithOptions:(NSDictionary*)options {
    self.kept = [NSMutableArray array];
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    self.window.backgroundColor = UIColor.whiteColor;
    [self.window makeKeyAndVisible];
    [self performSelector:@selector(run) withObject:nil afterDelay:0.5]; // not a block of the main queue: the answers arrive there
    return YES;
}
- (void)application:(UIApplication*)application didRegisterForRemoteNotificationsWithDeviceToken:(NSData*)token { answer(@"token"); }
- (void)application:(UIApplication*)application didFailToRegisterForRemoteNotificationsWithError:(NSError*)error { answer(said(error)); }
- (void)locationManagerDidChangeAuthorization:(CLLocationManager*)manager {
    answer([NSString stringWithFormat:@"authorization %d", manager.authorizationStatus]);
}
- (void)locationManager:(CLLocationManager*)manager didUpdateLocations:(NSArray<CLLocation*>*)locations {
    CLLocation* at = locations.lastObject;
    ++g_locations;
    answer([NSString stringWithFormat:@"%.4f %.4f within %.0f m, altitude accuracy %.0f, speed %.0f, course %.0f, floor %@, simulated %d, new %d",
                                      at.coordinate.latitude, at.coordinate.longitude, at.horizontalAccuracy, at.verticalAccuracy, at.speed,
                                      at.course, at.floor, [[at valueForKeyPath:@"sourceInformation.isSimulatedBySoftware"] boolValue], -at.timestamp.timeIntervalSinceNow < 1]);
}
- (void)locationManager:(CLLocationManager*)manager didFailWithError:(NSError*)error { answer(said(error)); }
- (void)centralManagerDidUpdateState:(CBCentralManager*)central { answer([NSString stringWithFormat:@"state %ld", (long)central.state]); }
- (void)requestDidFinish:(SKRequest*)request { answer(@"finished"); }
- (void)request:(SKRequest*)request didFailWithError:(NSError*)error { answer(said(error)); }
- (ASPresentationAnchor)presentationAnchorForAuthorizationController:(ASAuthorizationController*)controller { return self.window; }
- (void)authorizationController:(ASAuthorizationController*)controller didCompleteWithError:(NSError*)error { answer(said(error)); }
- (void)image:(UIImage*)image didFinishSavingWithError:(NSError*)error contextInfo:(void*)context { answer(said(error)); }

- (void)present:(UIViewController*)controller {
    [self.window.rootViewController presentViewController:controller animated:NO completion:^{
        answer(@"presented");
        [self.window.rootViewController dismissViewControllerAnimated:NO completion:nil];
    }];
}

- (void)run {
    ask("tracking", ^{ [ATTrackingManager requestTrackingAuthorizationWithCompletionHandler:^(ATTrackingManagerAuthorizationStatus status) {
        answer([NSString stringWithFormat:@"status %lu", (unsigned long)status]); }]; });
    ask("notifications", ^{ [UNUserNotificationCenter.currentNotificationCenter requestAuthorizationWithOptions:UNAuthorizationOptionAlert
        completionHandler:^(BOOL granted, NSError* error) { answer([NSString stringWithFormat:@"granted %d %@", granted, said(error)]); }]; });
    ask("remote notifications", ^{ [UIApplication.sharedApplication registerForRemoteNotifications]; });
    CTCellularData* cellular = [CTCellularData new];
    ask("cellular data", ^{ cellular.cellularDataRestrictionDidUpdateNotifier = ^(CTCellularDataRestrictedState state) {
        answer([NSString stringWithFormat:@"restricted state %lu", (unsigned long)state]); }; });
    cellular.cellularDataRestrictionDidUpdateNotifier = nil;
    CLLocationManager* location = [CLLocationManager new];
    ask("location delegate", ^{ location.delegate = self; });
    [location requestWhenInUseAuthorization]; // decided already: no second answer, as on a device
    printf("location services %d, precise %d, last %d\n", CLLocationManager.locationServicesEnabled,
           location.accuracyAuthorization == CLAccuracyAuthorizationFullAccuracy, location.location != nil);
    ask("location once", ^{ [location requestLocation]; });
    g_locations = 0;
    [location startUpdatingLocation];
    [NSRunLoop.mainRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:2.5]];
    [location stopUpdatingLocation];
    const int while_on = g_locations;
    [NSRunLoop.mainRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:1.5]];
    printf("location updates %d, after stop %d\n", while_on, g_locations - while_on);
    location.delegate = nil;
    ask("place name", ^{ [[CLGeocoder new] reverseGeocodeLocation:[[CLLocation alloc] initWithLatitude:35.68 longitude:139.76]
        completionHandler:^(NSArray* places, NSError* error) { answer([NSString stringWithFormat:@"%lu places %@", (unsigned long)places.count, said(error)]); }]; });
    ask("camera", ^{ [AVCaptureDevice requestAccessForMediaType:AVMediaTypeVideo completionHandler:^(BOOL granted) {
        answer([NSString stringWithFormat:@"granted %d", granted]); }]; });
    ask("microphone", ^{ [AVAudioSession.sharedInstance requestRecordPermission:^(BOOL granted) {
        answer([NSString stringWithFormat:@"granted %d", granted]); }]; });
    ask("photos", ^{ [PHPhotoLibrary requestAuthorizationForAccessLevel:PHAccessLevelReadWrite handler:^(PHAuthorizationStatus status) {
        answer([NSString stringWithFormat:@"status %ld", (long)status]); }]; });
    ask("photos to add", ^{ [PHPhotoLibrary requestAuthorizationForAccessLevel:PHAccessLevelAddOnly handler:^(PHAuthorizationStatus status) {
        answer([NSString stringWithFormat:@"status %ld", (long)status]); }]; });
    UIImage* image = [[[UIGraphicsImageRenderer alloc] initWithSize:CGSizeMake(8, 8)] imageWithActions:^(UIGraphicsImageRendererContext* context) {
        [UIColor.redColor setFill];
        [context fillRect:CGRectMake(0, 0, 8, 8)]; }];
    ask("save a picture", ^{ UIImageWriteToSavedPhotosAlbum(image, self, @selector(image:didFinishSavingWithError:contextInfo:), NULL); });
    ask("contacts", ^{ [[CNContactStore new] requestAccessForEntityType:CNEntityTypeContacts completionHandler:^(BOOL granted, NSError* error) {
        answer([NSString stringWithFormat:@"granted %d %@", granted, said(error)]); }]; });
    ask("calendars", ^{ [[EKEventStore new] requestAccessToEntityType:EKEntityTypeEvent completion:^(BOOL granted, NSError* error) {
        answer([NSString stringWithFormat:@"granted %d %@", granted, said(error)]); }]; });
    ask("speech", ^{ [SFSpeechRecognizer requestAuthorization:^(SFSpeechRecognizerAuthorizationStatus status) {
        answer([NSString stringWithFormat:@"status %ld", (long)status]); }]; });
    ask("bluetooth", ^{ [self.kept addObject:[[CBCentralManager alloc] initWithDelegate:self queue:nil options:@{CBCentralManagerOptionShowPowerAlertKey : @NO}]]; });
    ask("face", ^{ [[LAContext new] evaluatePolicy:LAPolicyDeviceOwnerAuthentication localizedReason:@"sample" reply:^(BOOL success, NSError* error) {
        answer([NSString stringWithFormat:@"success %d %@", success, said(error)]); }]; });
    CMPedometer* steps = [CMPedometer new];
    ask("steps", ^{ [steps queryPedometerDataFromDate:[NSDate dateWithTimeIntervalSinceNow:-3600] toDate:[NSDate date] withHandler:^(CMPedometerData* data, NSError* error) {
        answer([NSString stringWithFormat:@"data %d %@", data != nil, said(error)]); }]; });
    ask("receipt", ^{ SKReceiptRefreshRequest* request = [SKReceiptRefreshRequest new]; request.delegate = self; [self.kept addObject:request]; [request start]; });
    ask("sign in with apple", ^{
        ASAuthorizationController* controller = [[ASAuthorizationController alloc] initWithAuthorizationRequests:@[ [[ASAuthorizationAppleIDProvider new] createRequest] ]];
        controller.delegate = self;
        controller.presentationContextProvider = self;
        [self.kept addObject:controller];
        [controller performRequests]; });
    printf("can open https %d, weixin %d, settings %d\n", [UIApplication.sharedApplication canOpenURL:[NSURL URLWithString:@"https://example.com"]],
           [UIApplication.sharedApplication canOpenURL:[NSURL URLWithString:@"weixin://"]],
           [UIApplication.sharedApplication canOpenURL:[NSURL URLWithString:UIApplicationOpenSettingsURLString]]);
    for (NSString* link in @[ @"weixin://dl", @"https://user@example.com/a?b=c", @"mailto:someone@example.com",
                             @"itms-apps://itunes.apple.com/app/id1", @"https:nohost", UIApplicationOpenSettingsURLString, @"tel:10086" ])
        ask([@"open " stringByAppendingString:link].UTF8String, ^{ [UIApplication.sharedApplication openURL:[NSURL URLWithString:link] options:@{}
            completionHandler:^(BOOL opened) { answer([NSString stringWithFormat:@"opened %d", opened]); }]; });
    ask("photo picker", ^{ [self present:[[PHPickerViewController alloc] initWithConfiguration:[PHPickerConfiguration new]]]; });
    ask("document picker", ^{ [self present:[[UIDocumentPickerViewController alloc] initForOpeningContentTypes:@[ [NSClassFromString(@"UTType") performSelector:@selector(typeWithIdentifier:) withObject:@"public.data"] ]]]; });
    UIDevice.currentDevice.batteryMonitoringEnabled = YES;
    printf("battery state %ld level %.2f\n", (long)UIDevice.currentDevice.batteryState, UIDevice.currentDevice.batteryLevel);
    puts("requests finished");
    fflush(stdout);
    exit(0);
}
@end

int main(int argc, char** argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass([RequestsDelegate class])); }
}
