// What Apps ask the services of iOS for and then wait on: a download that goes on in the background, purchases, local
// notifications, the panels for a file, a mail, a printer and the store, the Wi-Fi network, widgets, background tasks,
// search, haptics, motion, Game Center, the passcode, speech. A device without the hardware, or on which nobody has signed
// in, still answers each of these. Each step prints its answer and how long it took; a missing callback is printed, and so
// is a main thread that does not come back. STEPS="a,b" asks only what begins with a or b.
#import <AVFoundation/AVFoundation.h>
#import <BackgroundTasks/BackgroundTasks.h>
#import <CoreHaptics/CoreHaptics.h>
#import <CoreMotion/CoreMotion.h>
#import <CoreSpotlight/CoreSpotlight.h>
#import <GameKit/GameKit.h>
#import <LocalAuthentication/LocalAuthentication.h>
#import <MessageUI/MessageUI.h>
#import <NetworkExtension/NetworkExtension.h>
#import <QuickLook/QuickLook.h>
#import <StoreKit/StoreKit.h>
#import <SystemConfiguration/CaptiveNetwork.h>
#import <UIKit/UIKit.h>
#import <UserNotifications/UserNotifications.h>
#include <dlfcn.h>
#include <stdio.h>

static const double kLimit = 10;
static const char* volatile g_step = "start";
static NSDate* g_began;
static BOOL g_answered;
static volatile double g_alive; // when the main thread was last seen

static double now(void) { return NSProcessInfo.processInfo.systemUptime; }

static void answer(NSString* what) {
    dispatch_block_t say = ^{
        printf("%s: %s, %.0f ms%s\n", g_step, what.UTF8String, -g_began.timeIntervalSinceNow * 1000, g_answered ? " (again)" : "");
        fflush(stdout);
        g_answered = YES;
    };
    NSThread.isMainThread ? say() : dispatch_async(dispatch_get_main_queue(), say);
}

static void turn(double seconds) {
    NSDate* until = [NSDate dateWithTimeIntervalSinceNow:seconds];
    while (until.timeIntervalSinceNow > 0) {
        g_alive = now();
        [NSRunLoop.mainRunLoop runMode:NSDefaultRunLoopMode beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.02]];
    }
}

static BOOL wanted(const char* name) {
    static NSArray<NSString*>* steps;
    if (!steps) {
        const char* list = getenv("STEPS");
        steps = list && *list ? [@(list) componentsSeparatedByString:@","] : @[ @"" ];
    }
    for (NSString* each in steps)
        if (!each.length || [@(name) hasPrefix:each]) return YES;
    return NO;
}

static void ask(const char* name, dispatch_block_t question) {
    if (!wanted(name)) return;
    g_step = name;
    g_began = [NSDate date];
    g_alive = now();
    g_answered = NO;
    @try {
        question();
    } @catch (NSException* e) { answer([NSString stringWithFormat:@"exception %@ %@", e.name, e.reason]); }
    if (-g_began.timeIntervalSinceNow > 1) printf("%s: the call itself took %.0f ms\n", name, -g_began.timeIntervalSinceNow * 1000);
    NSDate* limit = [NSDate dateWithTimeIntervalSinceNow:kLimit];
    while (!g_answered && limit.timeIntervalSinceNow > 0) turn(0.02);
    if (!g_answered) answer(@"no callback");
}

static NSString* said(NSError* error) {
    if (!error) return @"no error";
    NSError* under = error.userInfo[NSUnderlyingErrorKey];
    return under ? [NSString stringWithFormat:@"%@ %ld (%@ %ld)", error.domain, (long)error.code, under.domain, (long)under.code]
                 : [NSString stringWithFormat:@"%@ %ld", error.domain, (long)error.code];
}

@interface AnswersDelegate : UIResponder <UIApplicationDelegate, NSURLSessionDownloadDelegate, NSURLSessionDataDelegate, SKProductsRequestDelegate,
                                          SKPaymentTransactionObserver, SKStoreProductViewControllerDelegate, QLPreviewControllerDataSource,
                                          UIDocumentInteractionControllerDelegate, MFMailComposeViewControllerDelegate,
                                          MFMessageComposeViewControllerDelegate, AVSpeechSynthesizerDelegate>
@property(nonatomic, strong) UIWindow* window;
@property(nonatomic, strong) NSMutableArray* kept;
@property(nonatomic, strong) NSURL* file;
@property(nonatomic) BOOL taskRegistered;
@property(nonatomic) long long written;
@end

@implementation AnswersDelegate
- (BOOL)application:(UIApplication*)application didFinishLaunchingWithOptions:(NSDictionary*)options {
    self.kept = [NSMutableArray array];
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    self.window.rootViewController.view.backgroundColor = UIColor.whiteColor;
    [self.window makeKeyAndVisible];
    if (wanted("background task")) // allowed only until the launch is over
        self.taskRegistered = [BGTaskScheduler.sharedScheduler registerForTaskWithIdentifier:@"sample.refresh" usingQueue:nil launchHandler:^(BGTask* task) {
            [task setTaskCompletedWithSuccess:YES]; }];
    g_alive = now();
    [NSThread detachNewThreadWithBlock:^{
        for (;;) {
            [NSThread sleepForTimeInterval:1];
            if (now() - g_alive < kLimit + 5) continue;
            printf("%s: the main thread does not come back\n", g_step);
            fflush(stdout);
            _exit(3);
        }
    }];
    [self performSelector:@selector(run) withObject:nil afterDelay:0.5]; // not a block of the main queue: the answers arrive there
    return YES;
}

// URLSession
- (void)URLSession:(NSURLSession*)session downloadTask:(NSURLSessionDownloadTask*)task didWriteData:(int64_t)bytes totalBytesWritten:(int64_t)total totalBytesExpectedToWrite:(int64_t)expected {
    self.written = total;
}
- (void)URLSession:(NSURLSession*)session downloadTask:(NSURLSessionDownloadTask*)task didFinishDownloadingToURL:(NSURL*)url {
    NSData* data = [NSData dataWithContentsOfURL:url];
    printf("%s: file of %lu bytes, progress said %lld, status %ld, first bytes %.12s\n", g_step, (unsigned long)data.length, self.written,
           (long)((NSHTTPURLResponse*)task.response).statusCode, data.length >= 12 ? (const char*)data.bytes : "");
}
- (void)URLSession:(NSURLSession*)session task:(NSURLSessionTask*)task didCompleteWithError:(NSError*)error {
    answer([NSString stringWithFormat:@"completed %@", said(error)]);
}
- (void)URLSessionDidFinishEventsForBackgroundURLSession:(NSURLSession*)session { printf("%s: finished events\n", g_step); }
- (void)URLSession:(NSURLSession*)session didBecomeInvalidWithError:(NSError*)error { printf("%s: invalid %s\n", g_step, said(error).UTF8String); }

// Store
- (void)productsRequest:(SKProductsRequest*)request didReceiveResponse:(SKProductsResponse*)response {
    answer([NSString stringWithFormat:@"%lu products, %lu unknown", (unsigned long)response.products.count, (unsigned long)response.invalidProductIdentifiers.count]);
}
- (void)requestDidFinish:(SKRequest*)request { answer(@"finished"); }
- (void)request:(SKRequest*)request didFailWithError:(NSError*)error { answer(said(error)); }
- (void)paymentQueue:(SKPaymentQueue*)queue updatedTransactions:(NSArray<SKPaymentTransaction*>*)transactions {
    for (SKPaymentTransaction* each in transactions) {
        if (each.transactionState == SKPaymentTransactionStatePurchasing) {
            printf("%s: purchasing\n", g_step);
            continue;
        }
        answer([NSString stringWithFormat:@"state %ld %@", (long)each.transactionState, said(each.error)]);
        [queue finishTransaction:each];
    }
}
- (void)paymentQueue:(SKPaymentQueue*)queue removedTransactions:(NSArray<SKPaymentTransaction*>*)transactions { printf("%s: removed %lu\n", g_step, (unsigned long)transactions.count); }
- (void)paymentQueueRestoreCompletedTransactionsFinished:(SKPaymentQueue*)queue { answer(@"restored"); }
- (void)paymentQueue:(SKPaymentQueue*)queue restoreCompletedTransactionsFailedWithError:(NSError*)error { answer(said(error)); }
- (void)productViewControllerDidFinish:(SKStoreProductViewController*)controller { printf("%s: finished\n", g_step); }

// Files, mail
- (NSInteger)numberOfPreviewItemsInPreviewController:(QLPreviewController*)controller { return 1; }
- (id<QLPreviewItem>)previewController:(QLPreviewController*)controller previewItemAtIndex:(NSInteger)index { return self.file; }
- (UIViewController*)documentInteractionControllerViewControllerForPreview:(UIDocumentInteractionController*)controller { return self.window.rootViewController; }
- (void)documentInteractionControllerWillBeginPreview:(UIDocumentInteractionController*)controller { answer(@"begins"); }
- (void)mailComposeController:(MFMailComposeViewController*)controller didFinishWithResult:(MFMailComposeResult)result error:(NSError*)error { printf("%s: result %ld %s\n", g_step, (long)result, said(error).UTF8String); }
- (void)messageComposeViewController:(MFMessageComposeViewController*)controller didFinishWithResult:(MessageComposeResult)result { printf("%s: result %ld\n", g_step, (long)result); }

// Speech
- (void)speechSynthesizer:(AVSpeechSynthesizer*)synthesizer didStartSpeechUtterance:(AVSpeechUtterance*)utterance { printf("%s: started\n", g_step); }
- (void)speechSynthesizer:(AVSpeechSynthesizer*)synthesizer didFinishSpeechUtterance:(AVSpeechUtterance*)utterance { answer(@"finished"); }
- (void)speechSynthesizer:(AVSpeechSynthesizer*)synthesizer didCancelSpeechUtterance:(AVSpeechUtterance*)utterance { answer(@"cancelled"); }

// How a panel comes up, what it is made of, and that it goes away.
- (void)panel:(const char*)name make:(UIViewController* (^)(void))make {
    if (!wanted(name)) return;
    __block UIViewController* controller = nil;
    ask(name, ^{
        controller = make();
        if (!controller) { answer(@"no controller"); return; }
        [self.window.rootViewController presentViewController:controller animated:YES completion:^{ answer(@"presented"); }];
    });
    if (controller) [self close:name];
}
- (void)close:(const char*)name {
    turn(getenv("LOOK") ? atof(getenv("LOOK")) : 1.5);
    UIViewController* shown = self.window.rootViewController.presentedViewController;
    printf("%s: shows %s, inside %s\n", name, shown ? object_getClassName(shown) : "nothing", shown.childViewControllers.count ? object_getClassName(shown.childViewControllers.firstObject) : "nothing");
    static char step[80];
    snprintf(step, sizeof step, "%s closes", name);
    g_step = step;
    g_began = [NSDate date];
    g_answered = NO;
    if (!shown) { answer(@"gone already"); return; }
    [shown.presentingViewController dismissViewControllerAnimated:YES completion:^{ answer(@"dismissed"); }];
    NSDate* limit = [NSDate dateWithTimeIntervalSinceNow:kLimit];
    while (!g_answered && limit.timeIntervalSinceNow > 0) turn(0.02);
    if (!g_answered) answer(@"no callback");
}

- (void)download {
    const char* where = getenv("DOWNLOAD_URL");
    NSURL* url = [NSURL URLWithString:where ? @(where) : @"http://127.0.0.1:9/file"];
    __block NSURLSession* session = nil;
    ask("plain download", ^{
        session = [NSURLSession sessionWithConfiguration:NSURLSessionConfiguration.ephemeralSessionConfiguration delegate:self delegateQueue:NSOperationQueue.mainQueue];
        [[session downloadTaskWithURL:url] resume]; });
    [session invalidateAndCancel];
    session = nil;
    self.written = 0;
    ask("background download", ^{
        session = [NSURLSession sessionWithConfiguration:[NSURLSessionConfiguration backgroundSessionConfigurationWithIdentifier:@"sample.download"] delegate:self delegateQueue:NSOperationQueue.mainQueue];
        NSURLSessionDownloadTask* task = [session downloadTaskWithURL:url];
        printf("%s: task %s\n", g_step, task ? object_getClassName(task) : "nil");
        if (task) [task resume]; else answer(@"no task"); });
    ask("background tasks", ^{ [session getAllTasksWithCompletionHandler:^(NSArray<NSURLSessionTask*>* tasks) {
        answer([NSString stringWithFormat:@"%lu tasks, first in state %ld", (unsigned long)tasks.count, tasks.count ? (long)tasks[0].state : -1]); }]; });
    self.written = 0;
    ask("background upload", ^{
        NSMutableURLRequest* request = [NSMutableURLRequest requestWithURL:url];
        request.HTTPMethod = @"POST";
        [[session uploadTaskWithRequest:request fromFile:self.file] resume]; });
    ask("background cancel", ^{
        NSURLSessionDownloadTask* task = [session downloadTaskWithURL:url];
        [task resume];
        [task cancel]; });
    [session finishTasksAndInvalidate];
    if (session) turn(1);
}

- (void)store {
    if (wanted("store")) printf("store: can pay %d, storefront %s\n", SKPaymentQueue.canMakePayments, SKPaymentQueue.defaultQueue.storefront.countryCode.UTF8String ?: "none");
    [SKPaymentQueue.defaultQueue addTransactionObserver:self];
    ask("store products", ^{
        SKProductsRequest* request = [[SKProductsRequest alloc] initWithProductIdentifiers:[NSSet setWithObject:@"sample.coins"]];
        request.delegate = self;
        [self.kept addObject:request];
        [request start]; });
    ask("store pay", ^{
        SKMutablePayment* payment = [SKMutablePayment new];
        payment.productIdentifier = @"sample.coins";
        [SKPaymentQueue.defaultQueue addPayment:payment]; });
    ask("store restore", ^{ [SKPaymentQueue.defaultQueue restoreCompletedTransactions]; });
    ask("store receipt", ^{
        SKReceiptRefreshRequest* request = [SKReceiptRefreshRequest new];
        request.delegate = self;
        [self.kept addObject:request];
        [request start]; });
    [SKPaymentQueue.defaultQueue removeTransactionObserver:self];
    __block SKStoreProductViewController* product = nil;
    ask("store product", ^{
        product = [SKStoreProductViewController new];
        product.delegate = self;
        [product loadProductWithParameters:@{SKStoreProductParameterITunesItemIdentifier : @1} completionBlock:^(BOOL result, NSError* error) {
            answer([NSString stringWithFormat:@"loaded %d %@", result, said(error)]); }]; });
    [self panel:"store product panel" make:^{ return (UIViewController*)(product ?: [SKStoreProductViewController new]); }];
    ask("store review", ^{ [SKStoreReviewController requestReview]; turn(1); answer(@"returned"); });
}

- (void)notifications {
    UNUserNotificationCenter* center = UNUserNotificationCenter.currentNotificationCenter;
    ask("notification permission", ^{ [center requestAuthorizationWithOptions:UNAuthorizationOptionAlert | UNAuthorizationOptionBadge completionHandler:^(BOOL granted, NSError* error) {
        answer([NSString stringWithFormat:@"granted %d %@", granted, said(error)]); }]; });
    ask("notification settings", ^{ [center getNotificationSettingsWithCompletionHandler:^(UNNotificationSettings* settings) {
        answer([NSString stringWithFormat:@"status %ld", (long)settings.authorizationStatus]); }]; });
    ask("notification add", ^{
        UNMutableNotificationContent* content = [UNMutableNotificationContent new];
        content.title = @"title";
        content.body = @"body";
        [center addNotificationRequest:[UNNotificationRequest requestWithIdentifier:@"one" content:content trigger:[UNTimeIntervalNotificationTrigger triggerWithTimeInterval:3600 repeats:NO]]
                 withCompletionHandler:^(NSError* error) { answer(said(error)); }]; });
    ask("notification pending", ^{ [center getPendingNotificationRequestsWithCompletionHandler:^(NSArray* requests) { answer([NSString stringWithFormat:@"%lu", (unsigned long)requests.count]); }]; });
    ask("notification without a time", ^{
        [center addNotificationRequest:[UNNotificationRequest requestWithIdentifier:@"now" content:[UNNotificationContent new] trigger:nil]
                 withCompletionHandler:^(NSError* error) { answer(said(error)); }]; });
    ask("notification settings afterwards", ^{ [center getNotificationSettingsWithCompletionHandler:^(UNNotificationSettings* s) {
        answer([NSString stringWithFormat:@"status %ld alert %ld", (long)s.authorizationStatus, (long)s.alertSetting]); }]; });
    ask("notification delivered", ^{ [center getDeliveredNotificationsWithCompletionHandler:^(NSArray* requests) { answer([NSString stringWithFormat:@"%lu", (unsigned long)requests.count]); }]; });
    ask("notification categories set", ^{
        [center setNotificationCategories:[NSSet setWithObject:[UNNotificationCategory categoryWithIdentifier:@"c" actions:@[] intentIdentifiers:@[] options:0]]];
        answer(@"returned"); });
    ask("notification categories", ^{ [center getNotificationCategoriesWithCompletionHandler:^(NSSet* all) { answer([NSString stringWithFormat:@"%lu", (unsigned long)all.count]); }]; });
    ask("notification soon", ^{
        [center addNotificationRequest:[UNNotificationRequest requestWithIdentifier:@"soon" content:[UNNotificationContent new] trigger:[UNTimeIntervalNotificationTrigger triggerWithTimeInterval:1 repeats:NO]]
                 withCompletionHandler:^(NSError* error) { answer(said(error)); }]; });
    ask("notification pending with it", ^{ [center getPendingNotificationRequestsWithCompletionHandler:^(NSArray* requests) { answer([NSString stringWithFormat:@"%lu", (unsigned long)requests.count]); }]; });
    ask("notification pending later", ^{ dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 1500 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
        [center getPendingNotificationRequestsWithCompletionHandler:^(NSArray* requests) { answer([NSString stringWithFormat:@"%lu", (unsigned long)requests.count]); }]; }); });
    ask("notification remove", ^{ [center removeAllPendingNotificationRequests]; answer(@"returned"); });
    ask("notification badge", ^{ UIApplication.sharedApplication.applicationIconBadgeNumber = 3; answer([NSString stringWithFormat:@"%ld", (long)UIApplication.sharedApplication.applicationIconBadgeNumber]); });
}

- (void)panels {
    [self panel:"file preview" make:^{ QLPreviewController* c = [QLPreviewController new]; c.dataSource = self; return (UIViewController*)c; }];
    __block UIDocumentInteractionController* document = nil;
    ask("document preview", ^{
        document = [UIDocumentInteractionController interactionControllerWithURL:self.file];
        document.delegate = self;
        if (![document presentPreviewAnimated:YES]) answer(@"refused"); });
    if (document) [self close:"document preview"];
    if (wanted("mail")) printf("mail: can send %d, text %d\n", MFMailComposeViewController.canSendMail, MFMessageComposeViewController.canSendText);
    [self panel:"mail" make:^{ MFMailComposeViewController* c = [MFMailComposeViewController new]; c.mailComposeDelegate = self; [c setSubject:@"subject"]; return (UIViewController*)c; }];
    [self panel:"message" make:^{ MFMessageComposeViewController* c = [MFMessageComposeViewController new]; c.messageComposeDelegate = self; return (UIViewController*)c; }];
    __block BOOL shown = NO;
    ask("print", ^{
        UIPrintInteractionController* print = UIPrintInteractionController.sharedPrintController;
        printf("print: available %d, takes the file %d\n", UIPrintInteractionController.printingAvailable, [UIPrintInteractionController canPrintURL:self.file]);
        print.printingItem = self.file;
        shown = [print presentAnimated:YES completionHandler:^(UIPrintInteractionController* controller, BOOL completed, NSError* error) {
            answer([NSString stringWithFormat:@"completed %d %@", completed, said(error)]); }];
        printf("print: presents %d\n", shown);
        turn(2);
        if (shown) [print dismissAnimated:YES]; });
}

- (void)network {
    ask("hotspot current", ^{ [NEHotspotNetwork fetchCurrentWithCompletionHandler:^(NEHotspotNetwork* network) { answer(network ? @"a network" : @"none"); }]; });
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    ask("wifi name", ^{
        CFArrayRef names = CNCopySupportedInterfaces();
        CFDictionaryRef info = CNCopyCurrentNetworkInfo(CFSTR("en0"));
        answer([NSString stringWithFormat:@"interfaces %@, info %@", [(__bridge NSArray*)names componentsJoinedByString:@" "] ?: @"none", info ? @"yes" : @"none"]);
        if (names) CFRelease(names);
        if (info) CFRelease(info); });
#pragma clang diagnostic pop
    ask("hotspot names", ^{ [NEHotspotConfigurationManager.sharedManager getConfiguredSSIDsWithCompletionHandler:^(NSArray* names) { answer([NSString stringWithFormat:@"%lu", (unsigned long)names.count]); }]; });
    ask("vpn load", ^{ [NEVPNManager.sharedManager loadFromPreferencesWithCompletionHandler:^(NSError* error) { answer(said(error)); }]; });
    ask("vpn tunnels", ^{ [NETunnelProviderManager loadAllFromPreferencesWithCompletionHandler:^(NSArray* managers, NSError* error) {
        answer([NSString stringWithFormat:@"%lu %@", (unsigned long)managers.count, said(error)]); }]; });
}

// WidgetCenter has only a Swift interface: self travels in x20, a closure as its function and its context.
typedef __attribute__((swiftcall)) void* (*SwiftStatic)(__attribute__((swift_context)) void* type);
typedef __attribute__((swiftcall)) void (*SwiftVoid)(__attribute__((swift_context)) void* self);
typedef __attribute__((swiftcall)) void (*SwiftClosure)(void* function, void* context, __attribute__((swift_context)) void* self);
static __attribute__((swiftcall)) void widgets(void* result, uint8_t failed, __attribute__((swift_context)) void* context) {
    answer(failed ? @"an error" : [NSString stringWithFormat:@"%ld widgets", result ? ((long*)result)[2] : -1L]); // _ContiguousArrayStorage.count
}

- (void)extras {
    void* kit = wanted("widget") ? dlopen("/System/Library/Frameworks/WidgetKit.framework/WidgetKit", RTLD_LAZY) : NULL;
    SwiftStatic shared = kit ? (SwiftStatic)dlsym(kit, "$s9WidgetKit0A6CenterC6sharedACvgZ") : NULL;
    SwiftVoid reload = kit ? (SwiftVoid)dlsym(kit, "$s9WidgetKit0A6CenterC18reloadAllTimelinesyyFTj") : NULL;
    SwiftClosure current = kit ? (SwiftClosure)dlsym(kit, "$s9WidgetKit0A6CenterC24getCurrentConfigurationsyyys6ResultOySayAA0A4InfoVGs5Error_pGcFTj") : NULL;
    if (kit) printf("widget: found %d %d %d\n", shared != NULL, reload != NULL, current != NULL);
    if (shared && reload) ask("widget reload", ^{ reload(shared(NULL)); answer(@"returned"); });
    if (shared && current) ask("widget list", ^{ current((void*)widgets, NULL, shared(NULL)); });
    ask("background task", ^{
        NSError* error = nil;
        BGAppRefreshTaskRequest* request = [[BGAppRefreshTaskRequest alloc] initWithIdentifier:@"sample.refresh"];
        const BOOL submitted = [BGTaskScheduler.sharedScheduler submitTaskRequest:request error:&error];
        answer([NSString stringWithFormat:@"registered %d, submitted %d %@", self.taskRegistered, submitted, said(error)]); });
    ask("background task list", ^{ [BGTaskScheduler.sharedScheduler getPendingTaskRequestsWithCompletionHandler:^(NSArray* requests) { answer([NSString stringWithFormat:@"%lu", (unsigned long)requests.count]); }]; });
    ask("search index", ^{
        CSSearchableItemAttributeSet* set = [[CSSearchableItemAttributeSet alloc] initWithItemContentType:@"public.text"];
        set.title = @"title";
        CSSearchableItem* item = [[CSSearchableItem alloc] initWithUniqueIdentifier:@"one" domainIdentifier:@"d" attributeSet:set];
        printf("%s: available %d\n", g_step, CSSearchableIndex.isIndexingAvailable);
        [CSSearchableIndex.defaultSearchableIndex indexSearchableItems:@[ item ] completionHandler:^(NSError* error) { answer(said(error)); }]; });
    ask("search delete", ^{ [CSSearchableIndex.defaultSearchableIndex deleteAllSearchableItemsWithCompletionHandler:^(NSError* error) { answer(said(error)); }]; });
}

- (void)hardware {
    __block CHHapticEngine* engine = nil;
    ask("haptic engine", ^{
        NSError* error = nil;
        engine = [[CHHapticEngine alloc] initAndReturnError:&error];
        answer([NSString stringWithFormat:@"supported %d, engine %d %@", CHHapticEngine.capabilitiesForHardware.supportsHaptics, engine != nil, said(error)]); });
    if (engine) ask("haptic start", ^{ [engine startWithCompletionHandler:^(NSError* error) { answer(said(error)); }]; });
    if (engine) ask("haptic stop", ^{ [engine stopWithCompletionHandler:^(NSError* error) { answer(said(error)); }]; });
    ask("feedback", ^{
        [[UINotificationFeedbackGenerator new] notificationOccurred:UINotificationFeedbackTypeSuccess];
        [[[UIImpactFeedbackGenerator alloc] initWithStyle:UIImpactFeedbackStyleMedium] impactOccurred];
        answer(@"returned"); });
    CMMotionManager* motion = [CMMotionManager new];
    if (wanted("motion")) printf("motion: accelerometer %d, gyro %d, magnetometer %d, device %d, frames %lu\n", motion.accelerometerAvailable, motion.gyroAvailable, motion.magnetometerAvailable,
           motion.deviceMotionAvailable, (unsigned long)CMMotionManager.availableAttitudeReferenceFrames);
    if (motion.accelerometerAvailable) ask("motion accelerometer", ^{ [motion startAccelerometerUpdatesToQueue:NSOperationQueue.mainQueue withHandler:^(CMAccelerometerData* data, NSError* error) {
        [motion stopAccelerometerUpdates]; answer([NSString stringWithFormat:@"data %d %@", data != nil, said(error)]); }]; });
    if (motion.gyroAvailable) ask("motion gyro", ^{ [motion startGyroUpdatesToQueue:NSOperationQueue.mainQueue withHandler:^(CMGyroData* data, NSError* error) {
        [motion stopGyroUpdates]; answer([NSString stringWithFormat:@"data %d %@", data != nil, said(error)]); }]; });
    if (motion.deviceMotionAvailable) ask("motion device", ^{ [motion startDeviceMotionUpdatesToQueue:NSOperationQueue.mainQueue withHandler:^(CMDeviceMotion* data, NSError* error) {
        [motion stopDeviceMotionUpdates]; answer([NSString stringWithFormat:@"data %d %@", data != nil, said(error)]); }]; });
    if (wanted("motion")) printf("motion: steps %d, activity %d, altitude %d\n", CMPedometer.isStepCountingAvailable, CMMotionActivityManager.isActivityAvailable, CMAltimeter.isRelativeAltitudeAvailable);
    CMMotionActivityManager* activity = [CMMotionActivityManager new];
    ask("motion activity", ^{ [activity queryActivityStartingFromDate:[NSDate dateWithTimeIntervalSinceNow:-60] toDate:[NSDate date] toQueue:NSOperationQueue.mainQueue
        withHandler:^(NSArray* activities, NSError* error) { answer([NSString stringWithFormat:@"%lu %@", (unsigned long)activities.count, said(error)]); }]; });
}

- (void)person {
    ask("passcode policy", ^{
        LAContext* context = [LAContext new];
        NSError *face = nil, *passcode = nil;
        const BOOL a = [context canEvaluatePolicy:LAPolicyDeviceOwnerAuthenticationWithBiometrics error:&face], b = [context canEvaluatePolicy:LAPolicyDeviceOwnerAuthentication error:&passcode];
        answer([NSString stringWithFormat:@"face %d %@, passcode %d %@, type %ld", a, said(face), b, said(passcode), (long)context.biometryType]); });
    LAContext* context = [LAContext new];
    ask("face", ^{ [context evaluatePolicy:LAPolicyDeviceOwnerAuthenticationWithBiometrics localizedReason:@"sample" reply:^(BOOL success, NSError* error) {
        answer([NSString stringWithFormat:@"success %d %@", success, said(error)]); }]; });
    ask("passcode", ^{ [context evaluatePolicy:LAPolicyDeviceOwnerAuthentication localizedReason:@"sample" reply:^(BOOL success, NSError* error) {
        answer([NSString stringWithFormat:@"success %d %@", success, said(error)]); }]; });
    ask("passcode for a key", ^{
        SecAccessControlRef control = SecAccessControlCreateWithFlags(NULL, kSecAttrAccessibleWhenUnlockedThisDeviceOnly, kSecAccessControlUserPresence, NULL);
        [context evaluateAccessControl:control operation:LAAccessControlOperationUseItem localizedReason:@"sample" reply:^(BOOL success, NSError* error) {
            answer([NSString stringWithFormat:@"success %d %@", success, said(error)]); }];
        CFRelease(control); });
    ask("game center", ^{ GKLocalPlayer.localPlayer.authenticateHandler = ^(UIViewController* controller, NSError* error) {
        answer([NSString stringWithFormat:@"controller %d, signed in %d, %@", controller != nil, GKLocalPlayer.localPlayer.authenticated, said(error)]); }; });
    ask("game center score", ^{ [GKLeaderboard submitScore:1 context:0 player:GKLocalPlayer.localPlayer leaderboardIDs:@[ @"board" ] completionHandler:^(NSError* error) { answer(said(error)); }]; });
    ask("game center awards", ^{ [GKAchievement loadAchievementsWithCompletionHandler:^(NSArray* all, NSError* error) { answer([NSString stringWithFormat:@"%lu %@", (unsigned long)all.count, said(error)]); }]; });
    ask("speech voices", ^{ answer([NSString stringWithFormat:@"%lu, English %d, usual language %@", (unsigned long)AVSpeechSynthesisVoice.speechVoices.count,
        [AVSpeechSynthesisVoice voiceWithLanguage:@"en-US"] != nil, AVSpeechSynthesisVoice.currentLanguageCode]); });
    AVSpeechSynthesizer* synthesizer = [AVSpeechSynthesizer new];
    synthesizer.delegate = self;
    ask("speech", ^{
        [synthesizer speakUtterance:[AVSpeechUtterance speechUtteranceWithString:@"Hello"]];
        printf("speech: speaking %d\n", synthesizer.speaking); });
    if (wanted("speech")) printf("speech: speaking afterwards %d\n", synthesizer.speaking);
    ask("speech with a voice", ^{
        AVSpeechUtterance* utterance = [AVSpeechUtterance speechUtteranceWithString:@"Hello, this is a sentence that takes a few seconds to say."];
        utterance.voice = [AVSpeechSynthesisVoice voiceWithLanguage:@"en-US"];
        printf("speech with a voice: %s\n", utterance.voice.identifier.UTF8String);
        [synthesizer speakUtterance:utterance]; });
    AVSpeechSynthesizer* writer = [AVSpeechSynthesizer new];
    writer.delegate = self;
    __block long frames = 0;
    __block float loudest = 0;
    ask("speech samples", ^{
        AVSpeechUtterance* utterance = [AVSpeechUtterance speechUtteranceWithString:@"Hello"];
        utterance.voice = [AVSpeechSynthesisVoice voiceWithLanguage:@"en-US"];
        [writer writeUtterance:utterance toBufferCallback:^(AVAudioBuffer* buffer) {
            AVAudioPCMBuffer* pcm = (AVAudioPCMBuffer*)buffer;
            frames += pcm.frameLength;
            for (AVAudioFrameCount i = 0; i < pcm.frameLength; ++i)
                loudest = MAX(loudest, pcm.floatChannelData ? fabsf(pcm.floatChannelData[0][i]) : pcm.int16ChannelData ? abs(pcm.int16ChannelData[0][i]) / 32768.f : 0); }]; });
    if (wanted("speech samples")) printf("speech samples: %ld frames, loudest %.2f\n", frames, loudest);
    if (synthesizer.speaking) ask("speech stop", ^{ [synthesizer stopSpeakingAtBoundary:AVSpeechBoundaryImmediate]; });
}

- (void)run {
    self.file = [NSURL fileURLWithPath:[NSTemporaryDirectory() stringByAppendingPathComponent:@"sample.txt"]];
    [@"Hello, preview\n" writeToURL:self.file atomically:YES encoding:NSUTF8StringEncoding error:NULL];
    [self download];
    [self store];
    [self notifications];
    [self panels];
    [self network];
    [self extras];
    [self hardware];
    [self person];
    g_alive = now() + 3600;
    puts("answers finished");
    fflush(stdout);
    exit(0);
}
@end

int main(int argc, char** argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass([AnswersDelegate class])); }
}
