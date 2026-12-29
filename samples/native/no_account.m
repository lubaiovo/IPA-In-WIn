// Independent UIKit client. A late callback must never satisfy the next request.
#import <AdSupport/AdSupport.h>
#import <AppTrackingTransparency/AppTrackingTransparency.h>
#import <AuthenticationServices/AuthenticationServices.h>
#import <CallKit/CallKit.h>
#import <CloudKit/CloudKit.h>
#import <Contacts/Contacts.h>
#import <CoreBluetooth/CoreBluetooth.h>
#import <CoreLocation/CoreLocation.h>
#import <CoreMotion/CoreMotion.h>
#import <CoreNFC/CoreNFC.h>
#import <DeviceCheck/DeviceCheck.h>
#import <EventKit/EventKit.h>
#import <GameKit/GameKit.h>
#import <HealthKit/HealthKit.h>
#import <HomeKit/HomeKit.h>
#import <Intents/Intents.h>
#import <LocalAuthentication/LocalAuthentication.h>
#import <Speech/Speech.h>
#import <StoreKit/StoreKit.h>
#import <UIKit/UIKit.h>
#import <UserNotifications/UserNotifications.h>
#import "framework_steps.h"

@interface Probe : UIResponder <UIApplicationDelegate, SKProductsRequestDelegate, SKPaymentTransactionObserver,
    ASAuthorizationControllerDelegate, ASAuthorizationControllerPresentationContextProviding,
    ASWebAuthenticationPresentationContextProviding, CBCentralManagerDelegate, CLLocationManagerDelegate, HMHomeManagerDelegate>
@property(nonatomic, strong) UIWindow *window;
@property(nonatomic, strong) NSMutableArray *keep;
@end

@implementation Probe
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    [self.window makeKeyAndVisible];
    self.keep = [NSMutableArray new];
    starts = [NSMutableDictionary new];
    done = [NSMutableSet new];
    selected = [NSBundle.mainBundle objectForInfoDictionaryKey:@"Probes"];
    if (!selected.count && getenv("STEPS")) selected = [@(getenv("STEPS")) componentsSeparatedByString:@","];
    [self performSelector:@selector(run) withObject:nil afterDelay:0.4];
    return YES;
}
- (void)productsRequest:(SKProductsRequest *)request didReceiveResponse:(SKProductsResponse *)response {
    answer(@"products", fmt(@"products=%lu invalid=%lu", (unsigned long)response.products.count,
                            (unsigned long)response.invalidProductIdentifiers.count));
}
- (void)requestDidFinish:(SKRequest *)request {
    if ([request isKindOfClass:SKReceiptRefreshRequest.class]) answer(@"refresh", @"finished");
}
- (void)request:(SKRequest *)request didFailWithError:(NSError *)error {
    answer([request isKindOfClass:SKReceiptRefreshRequest.class] ? @"refresh" : @"products", errorText(error));
}
- (void)paymentQueue:(SKPaymentQueue *)queue updatedTransactions:(NSArray *)transactions {
    printf("transactions %lu\n", (unsigned long)transactions.count);
}
- (void)paymentQueue:(SKPaymentQueue *)queue restoreCompletedTransactionsFailedWithError:(NSError *)error {
    answer(@"restore", errorText(error));
}
- (void)paymentQueueRestoreCompletedTransactionsFinished:(SKPaymentQueue *)queue {
    answer(@"restore", @"finished");
}
- (void)application:(UIApplication *)app didRegisterForRemoteNotificationsWithDeviceToken:(NSData *)token {
    answer(@"push", @"unexpected token");
}
- (void)application:(UIApplication *)app didFailToRegisterForRemoteNotificationsWithError:(NSError *)error {
    answer(@"push", errorText(error));
}
- (ASPresentationAnchor)presentationAnchorForAuthorizationController:(ASAuthorizationController *)controller { return self.window; }
- (ASPresentationAnchor)presentationAnchorForWebAuthenticationSession:(ASWebAuthenticationSession *)session { return self.window; }
- (void)authorizationController:(ASAuthorizationController *)controller didCompleteWithError:(NSError *)error {
    answer([controller.authorizationRequests.firstObject isKindOfClass:ASAuthorizationAppleIDRequest.class] ? @"apple" : @"passkey",
           errorText(error));
}
- (void)authorizationController:(ASAuthorizationController *)controller didCompleteWithAuthorization:(ASAuthorization *)authorization {
    answer([controller.authorizationRequests.firstObject isKindOfClass:ASAuthorizationAppleIDRequest.class] ? @"apple" : @"passkey",
           @"unexpected credential");
}
- (void)authorize:(ASAuthorizationRequest *)request {
    ASAuthorizationController *controller = [[ASAuthorizationController alloc] initWithAuthorizationRequests:@[request]];
    [self.keep addObject:controller];
    controller.delegate = self;
    controller.presentationContextProvider = self;
    [controller performRequests];
}
- (void)centralManagerDidUpdateState:(CBCentralManager *)central {
    answer(@"bluetooth", fmt(@"state=%ld auth=%ld", (long)central.state, (long)CBManager.authorization));
}
- (void)locationManagerDidChangeAuthorization:(CLLocationManager *)manager {
    if (manager.authorizationStatus == kCLAuthorizationStatusNotDetermined) return;
    answer(@"location", fmt(@"auth=%d enabled=%d", manager.authorizationStatus, CLLocationManager.locationServicesEnabled));
}
- (void)locationManager:(CLLocationManager *)manager didFailWithError:(NSError *)error { answer(@"locate", errorText(error)); }
- (void)locationManager:(CLLocationManager *)manager didUpdateLocations:(NSArray *)locations { answer(@"locate", @"unexpected location"); }
- (void)homeManagerDidUpdateHomes:(HMHomeManager *)manager {
    answer(@"home", fmt(@"auth=%lu homes=%lu", (unsigned long)manager.authorizationStatus, (unsigned long)manager.homes.count));
}
- (void)homeManager:(HMHomeManager *)manager didUpdateAuthorizationStatus:(HMHomeManagerAuthorizationStatus)status {
    printf("home authorization %lu\n", (unsigned long)status);
}
- (void)run {
    puts("probe ready");
    ask(@"pay", ^{ answer(@"pay", fmt(@"can=%d", SKPaymentQueue.canMakePayments)); });
    ask(@"products", ^{
        SKProductsRequest *request = [[SKProductsRequest alloc] initWithProductIdentifiers:[NSSet setWithObject:@"dev.ipaworkbench.coins"]];
        [self.keep addObject:request];
        request.delegate = self;
        [request start];
    });
    ask(@"restore", ^{
        [SKPaymentQueue.defaultQueue addTransactionObserver:self];
        [SKPaymentQueue.defaultQueue restoreCompletedTransactions];
    });
    ask(@"refresh", ^{
        SKReceiptRefreshRequest *request = [SKReceiptRefreshRequest new];
        [self.keep addObject:request];
        request.delegate = self;
        [request start];
    });
    ask(@"review", ^{
        [SKStoreReviewController requestReview];
        answer(@"review", @"returned");
    });
    ask(@"authenticate", ^{
        GKLocalPlayer.localPlayer.authenticateHandler = ^(UIViewController *page, NSError *error) {
            answer(@"authenticate", fmt(@"signedIn=%d page=%d %@", GKLocalPlayer.localPlayer.authenticated, page != nil, errorText(error)));
        };
    });
    ask(@"leaders", ^{
        [GKLeaderboard loadLeaderboardsWithIDs:nil completionHandler:^(NSArray *list, NSError *error) {
            answer(@"leaders", fmt(@"count=%lu %@", (unsigned long)list.count, errorText(error)));
        }];
    });
    ask(@"achievements", ^{
        [GKAchievement loadAchievementsWithCompletionHandler:^(NSArray *list, NSError *error) {
            answer(@"achievements", fmt(@"count=%lu %@", (unsigned long)list.count, errorText(error)));
        }];
    });
    ask(@"match", ^{
        GKMatchRequest *request = [GKMatchRequest new];
        request.minPlayers = request.maxPlayers = 2;
        [GKMatchmaker.sharedMatchmaker findMatchForRequest:request withCompletionHandler:^(GKMatch *match, NSError *error) {
            answer(@"match", fmt(@"match=%d %@", match != nil, errorText(error)));
        }];
    });
    ask(@"identity", ^{ answer(@"identity", fmt(@"token=%d", NSFileManager.defaultManager.ubiquityIdentityToken != nil)); });
    ask(@"kvs", ^{ answer(@"kvs", fmt(@"sync=%d", [NSUbiquitousKeyValueStore.defaultStore synchronize])); });
    ask(@"url", ^{
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
            NSURL *url = [NSFileManager.defaultManager URLForUbiquityContainerIdentifier:nil];
            answer(@"url", fmt(@"url=%d", url != nil));
        });
    });
    ask(@"account", ^{
        [CKContainer.defaultContainer accountStatusWithCompletionHandler:^(CKAccountStatus status, NSError *error) {
            answer(@"account", fmt(@"status=%ld %@", (long)status, errorText(error)));
        }];
    });
    ask(@"fetch", ^{
        [CKContainer.defaultContainer.privateCloudDatabase fetchRecordWithID:[[CKRecordID alloc] initWithRecordName:@"sample"]
            completionHandler:^(CKRecord *record, NSError *error) { answer(@"fetch", fmt(@"record=%d %@", record != nil, errorText(error))); }];
    });
    ask(@"apple", ^{ [self authorize:[[ASAuthorizationAppleIDProvider new] createRequest]]; });
    ask(@"passkey", ^{
        ASAuthorizationPlatformPublicKeyCredentialProvider *provider =
            [[ASAuthorizationPlatformPublicKeyCredentialProvider alloc] initWithRelyingPartyIdentifier:@"example.invalid"];
        [self authorize:[provider createCredentialAssertionRequestWithChallenge:[NSMutableData dataWithLength:32]]];
    });
    ask(@"web", ^{
        ASWebAuthenticationSession *session = [[ASWebAuthenticationSession alloc] initWithURL:[NSURL URLWithString:@"https://example.invalid/"]
            callbackURLScheme:@"sample" completionHandler:^(NSURL *url, NSError *error) {
                answer(@"web", fmt(@"url=%d %@", url != nil, errorText(error)));
            }];
        session.presentationContextProvider = self;
        [self.keep addObject:session];
        // The driver declines on the sheet. Programmatic cancellation need not call the handler.
        if (![session start]) answer(@"web", @"start failed");
    });

    ask(@"tracking", ^{
        [ATTrackingManager requestTrackingAuthorizationWithCompletionHandler:^(ATTrackingManagerAuthorizationStatus status) {
            answer(@"tracking", fmt(@"status=%lu", (unsigned long)status));
        }];
    });
    ask(@"idfa", ^{
        NSUUID *identifier = ASIdentifierManager.sharedManager.advertisingIdentifier;
        answer(@"idfa", fmt(@"zero=%d", [identifier.UUIDString isEqual:@"00000000-0000-0000-0000-000000000000"]));
    });
    ask(@"device", ^{
        DCDevice *device = DCDevice.currentDevice;
        BOOL supported = device.supported;
        [device generateTokenWithCompletionHandler:^(NSData *data, NSError *error) {
            answer(@"device", fmt(@"supported=%d token=%d %@", supported, data != nil, errorText(error)));
        }];
    });
    ask(@"attest", ^{
        DCAppAttestService *attest = DCAppAttestService.sharedService;
        BOOL supported = attest.supported;
        [attest generateKeyWithCompletionHandler:^(NSString *key, NSError *error) {
            answer(@"attest", fmt(@"supported=%d key=%d %@", supported, key != nil, errorText(error)));
        }];
    });
    ask(@"push", ^{ [UIApplication.sharedApplication registerForRemoteNotifications]; });
    ask(@"notify", ^{
        [UNUserNotificationCenter.currentNotificationCenter requestAuthorizationWithOptions:UNAuthorizationOptionAlert
            completionHandler:^(BOOL granted, NSError *error) { answer(@"notify", fmt(@"granted=%d %@", granted, errorText(error))); }];
    });
    ask(@"settings", ^{
        [UNUserNotificationCenter.currentNotificationCenter getNotificationSettingsWithCompletionHandler:^(UNNotificationSettings *settings) {
            answer(@"settings", fmt(@"status=%ld", (long)settings.authorizationStatus));
        }];
    });
    ask(@"schedule", ^{
        UNMutableNotificationContent *content = [UNMutableNotificationContent new];
        content.body = @"sample";
        UNNotificationRequest *request = [UNNotificationRequest requestWithIdentifier:@"later" content:content
            trigger:[UNTimeIntervalNotificationTrigger triggerWithTimeInterval:120 repeats:NO]];
        [UNUserNotificationCenter.currentNotificationCenter addNotificationRequest:request withCompletionHandler:^(NSError *error) {
            answer(@"schedule", errorText(error));
        }];
    });
    ask(@"pending", ^{
        [UNUserNotificationCenter.currentNotificationCenter getPendingNotificationRequestsWithCompletionHandler:^(NSArray *requests) {
            answer(@"pending", fmt(@"later=%d", [[requests valueForKey:@"identifier"] containsObject:@"later"]));
        }];
    });
    __block CLLocationManager *location;
    ask(@"location", ^{
        location = [CLLocationManager new];
        location.delegate = self;
        [location requestWhenInUseAuthorization];
    });
    ask(@"locate", ^{ [location requestLocation]; });
    ask(@"motion", ^{
        CMMotionManager *manager = [CMMotionManager new];
        answer(@"motion", fmt(@"accelerometer=%d gyro=%d device=%d steps=%d", manager.accelerometerAvailable,
                              manager.gyroAvailable, manager.deviceMotionAvailable, CMPedometer.isStepCountingAvailable));
    });
    ask(@"steps", ^{
        CMPedometer *steps = [CMPedometer new];
        [self.keep addObject:steps];
        [steps queryPedometerDataFromDate:[NSDate dateWithTimeIntervalSinceNow:-60] toDate:NSDate.date
            withHandler:^(CMPedometerData *data, NSError *error) {
                answer(@"steps", fmt(@"data=%d %@", data != nil, errorText(error)));
            }];
    });
    ask(@"health", ^{
        HKHealthStore *store = [HKHealthStore new];
        [self.keep addObject:store];
        HKQuantityType *steps = [HKObjectType quantityTypeForIdentifier:HKQuantityTypeIdentifierStepCount];
        BOOL available = HKHealthStore.isHealthDataAvailable;
        [store requestAuthorizationToShareTypes:nil readTypes:[NSSet setWithObject:steps] completion:^(BOOL success, NSError *error) {
            answer(@"health", fmt(@"available=%d completed=%d %@", available, success, errorText(error)));
        }];
    });
    ask(@"home", ^{
        HMHomeManager *home = [HMHomeManager new];
        [self.keep addObject:home];
        home.delegate = self;
        HMHomeManagerAuthorizationStatus status = home.authorizationStatus;
        // A change notification is not promised for an already denied client.
        if ((status & HMHomeManagerAuthorizationStatusDetermined) && !(status & HMHomeManagerAuthorizationStatusAuthorized))
            answer(@"home", fmt(@"auth=%lu homes=%lu", (unsigned long)status, (unsigned long)home.homes.count));
    });
    ask(@"contacts", ^{
        CNContactStore *store = [CNContactStore new];
        [self.keep addObject:store];
        [store requestAccessForEntityType:CNEntityTypeContacts completionHandler:^(BOOL granted, NSError *error) {
            answer(@"contacts", fmt(@"granted=%d %@", granted, errorText(error)));
        }];
    });
    ask(@"calendar", ^{
        EKEventStore *store = [EKEventStore new];
        [self.keep addObject:store];
        [store requestAccessToEntityType:EKEntityTypeEvent completion:^(BOOL granted, NSError *error) {
            answer(@"calendar", fmt(@"granted=%d %@", granted, errorText(error)));
        }];
    });
    ask(@"call", ^{
        // End a nonexistent call. Never place a call or register a provider.
        CXCallController *controller = [CXCallController new];
        [self.keep addObject:controller];
        CXEndCallAction *action = [[CXEndCallAction alloc] initWithCallUUID:NSUUID.UUID];
        [controller requestTransaction:[[CXTransaction alloc] initWithAction:action] completion:^(NSError *error) {
            answer(@"call", errorText(error));
        }];
    });
    ask(@"bluetooth", ^{
        [self.keep addObject:[[CBCentralManager alloc] initWithDelegate:self queue:nil options:@{CBCentralManagerOptionShowPowerAlertKey:@NO}]];
    });
    ask(@"nfc", ^{ answer(@"nfc", fmt(@"available=%d", NFCNDEFReaderSession.readingAvailable)); });
    ask(@"biometrics", ^{
        NSError *error = nil;
        BOOL can = [[LAContext new] canEvaluatePolicy:LAPolicyDeviceOwnerAuthenticationWithBiometrics error:&error];
        answer(@"biometrics", fmt(@"can=%d %@", can, errorText(error)));
    });
    ask(@"owner", ^{
        LAContext *context = [LAContext new];
        [self.keep addObject:context];
        [context evaluatePolicy:LAPolicyDeviceOwnerAuthentication localizedReason:@"sample" reply:^(BOOL success, NSError *error) {
            answer(@"owner", fmt(@"success=%d %@", success, errorText(error)));
        }];
    });
    ask(@"siri", ^{
        printf("siri initial %ld\n", (long)INPreferences.siriAuthorizationStatus);
        [INPreferences requestSiriAuthorization:^(INSiriAuthorizationStatus status) {
            answer(@"siri", fmt(@"status=%ld", (long)status));
        }];
    });
    ask(@"burst", ^{
        // Overlap both cold starts, then request again after the jobs have
        // had time to finish initialization or exit. Count on the main queue.
        __block NSMutableIndexSet *seen = [NSMutableIndexSet new];
        void (^finish)(int, BOOL) = ^(int index, BOOL expected) {
            dispatch_async(dispatch_get_main_queue(), ^{
                if (!expected || [seen containsIndex:index]) {
                    answer(@"burst", fmt(@"bad reply %d", index));
                    return;
                }
                [seen addIndex:index];
                if (seen.count == 16) answer(@"burst", @"16 denied");
            });
        };
        for (int i = 0; i < 8; ++i) {
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, i < 4 ? 0 : 3 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
                dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
                    finish(i, !NFCNDEFReaderSession.readingAvailable);
                });
                [INPreferences requestSiriAuthorization:^(INSiriAuthorizationStatus status) {
                    finish(i + 8, status == INSiriAuthorizationStatusDenied || status == INSiriAuthorizationStatusRestricted);
                }];
            });
        }
    });
    ask(@"speech", ^{
        [SFSpeechRecognizer requestAuthorization:^(SFSpeechRecognizerAuthorizationStatus status) {
            answer(@"speech", fmt(@"status=%ld", (long)status));
        }];
    });
#ifdef STORE_SWIFT
    extern void storeProbe(int, void (*)(const char *, const char *));
    extern void storeReply(const char *, const char *);
    NSArray *cases = @[@"products2", @"entitlements", @"appTransaction", @"updates"];
    for (int i = 0; i < 4; ++i) ask(cases[i], ^{ storeProbe(i, storeReply); });
#endif
    [NSRunLoop.mainRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.25]];
    puts("probe finished");
    exit(0);
}
@end

void storeReply(const char *name, const char *text) { answer(@(name), @(text)); }

int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(Probe.class)); }
}
