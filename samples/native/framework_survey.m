// Offline, signed UIKit client. See tests/verify_frameworks.py for groups and entitlements.
#import <AVFoundation/AVFoundation.h>
#import <BackgroundTasks/BackgroundTasks.h>
#import <CoreData/CoreData.h>
#import <CoreHaptics/CoreHaptics.h>
#import <CoreImage/CoreImage.h>
#import <CoreMotion/CoreMotion.h>
#import <CoreSpotlight/CoreSpotlight.h>
#import <CoreTelephony/CTCarrier.h>
#import <CoreTelephony/CTTelephonyNetworkInfo.h>
#import <Intents/Intents.h>
#import <MediaPlayer/MediaPlayer.h>
#import <MessageUI/MessageUI.h>
#import <MetricKit/MetricKit.h>
#import <MultipeerConnectivity/MultipeerConnectivity.h>
#import <NaturalLanguage/NaturalLanguage.h>
#import <NetworkExtension/NetworkExtension.h>
#import <OSLog/OSLog.h>
#import <PDFKit/PDFKit.h>
#import <QuickLookThumbnailing/QuickLookThumbnailing.h>
#import <SafariServices/SafariServices.h>
#import <SceneKit/SceneKit.h>
#import <Security/Security.h>
#import <SpriteKit/SpriteKit.h>
#import <StoreKit/StoreKit.h>
#import <UIKit/UIKit.h>
#import <Vision/Vision.h>
#import <WatchConnectivity/WatchConnectivity.h>
#import <os/log.h>
#import "framework_steps.h"

// 21D61 DuetActivityScheduler 0x1b4e8c830..898 uses an asynchronous
// proxy. Also check the daemon's completion on the existing connection.
@interface NSObject (SurveyScheduler)
- (id)_scheduler;
- (id)_activity;
- (id)currentConnection;
- (id)remoteObjectProxyWithErrorHandler:(void (^)(NSError *))block;
- (void)submitTaskRequest:(id)request withHandler:(void (^)(NSError *))handler;
@end

static NSURL *file(NSString *name) {
    return [NSURL fileURLWithPath:[NSTemporaryDirectory() stringByAppendingPathComponent:name]];
}

#import "framework_video.h"

@interface Frames : SKScene
@end
@implementation Frames {
    int _count;
}
- (void)didFinishUpdate {
    if (++_count == 4) answer(@"sprite", fmt(@"frames=4 texture=%d", [self.view textureFromNode:self] != nil));
}
@end

@interface Survey : UIResponder <UIApplicationDelegate, SKPaymentTransactionObserver, WCSessionDelegate, MXMetricManagerSubscriber,
    MCNearbyServiceBrowserDelegate, MCNearbyServiceAdvertiserDelegate, NSURLSessionDownloadDelegate,
    UIDocumentInteractionControllerDelegate, SCNSceneRendererDelegate, SFSafariViewControllerDelegate, AVSpeechSynthesizerDelegate>
@property(nonatomic, strong) UIWindow *window;
@property(nonatomic, strong) NSMutableArray *keep;
@end

@implementation Survey {
    int _frames;
    AVAudioFile *_speech;
    long long _written;
    BOOL _ended;
}
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    self.window.rootViewController.view.backgroundColor = UIColor.whiteColor;
    [self.window makeKeyAndVisible];
    self.keep = [NSMutableArray new];
    starts = [NSMutableDictionary new];
    done = [NSMutableSet new];
    selected = [@(getenv("STEPS") ?: "") componentsSeparatedByString:@","];
    ask(@"register", ^{
        BOOL ok = [BGTaskScheduler.sharedScheduler registerForTaskWithIdentifier:@"sample.refresh" usingQueue:nil
            launchHandler:^(BGTask *task) { [task setTaskCompletedWithSuccess:YES]; }];
        if ([selected containsObject:@"bgLimit"])
            ok &= [BGTaskScheduler.sharedScheduler registerForTaskWithIdentifier:@"sample.second" usingQueue:nil
                launchHandler:^(BGTask *task) { [task setTaskCompletedWithSuccess:YES]; }];
        answer(@"register", fmt(@"registered=%d", ok));
    });
    ask(@"observer", ^{
        SKPaymentQueue *queue = SKPaymentQueue.defaultQueue;
        [queue addTransactionObserver:self];
        answer(@"observer", fmt(@"canPay=%d transactions=%lu", SKPaymentQueue.canMakePayments, (unsigned long)queue.transactions.count));
    });
    [self performSelector:@selector(run) withObject:nil afterDelay:0.4];
    return YES;
}
- (void)paymentQueue:(SKPaymentQueue *)queue updatedTransactions:(NSArray *)transactions {
    printf("transactions %lu\n", (unsigned long)transactions.count);
}
- (void)sessionDidBecomeInactive:(WCSession *)session {}
- (void)sessionDidDeactivate:(WCSession *)session {}
- (void)session:(WCSession *)session activationDidCompleteWithState:(WCSessionActivationState)state error:(NSError *)error {
    answer(@"watch", fmt(@"state=%ld paired=%d installed=%d reachable=%d %@", (long)state, session.paired,
                         session.watchAppInstalled, session.reachable, errorText(error)));
}
- (void)startup {
    ask(@"submit", ^{
        NSError *error = nil;
        BGAppRefreshTaskRequest *r = [[BGAppRefreshTaskRequest alloc] initWithIdentifier:@"sample.refresh"];
        r.earliestBeginDate = [NSDate dateWithTimeIntervalSinceNow:900];
        BOOL ok = [BGTaskScheduler.sharedScheduler submitTaskRequest:r error:&error];
        answer(@"submit", fmt(@"submitted=%d %@", ok, errorText(error)));
    });
    ask(@"bgLimit", ^{
        BGAppRefreshTaskRequest *first = [[BGAppRefreshTaskRequest alloc] initWithIdentifier:@"sample.refresh"];
        first.earliestBeginDate = [NSDate dateWithTimeIntervalSinceNow:1800];
        NSError *error = nil;
        BOOL replaced = [BGTaskScheduler.sharedScheduler submitTaskRequest:first error:&error];
        BGAppRefreshTaskRequest *second = [[BGAppRefreshTaskRequest alloc] initWithIdentifier:@"sample.second"];
        second.earliestBeginDate = first.earliestBeginDate;
        error = nil;
        BOOL added = [BGTaskScheduler.sharedScheduler submitTaskRequest:second error:&error];
        printf("submit second returned %d %s\n", added, errorText(error).UTF8String);
        // BackgroundTasks 0x1fe5c3c54..68 maps DAS code 4 to
        // BGTaskSchedulerErrorCodeTooManyPendingTaskRequests if the
        // asynchronous reply has already arrived.
        if (!added && (![error.domain isEqualToString:BGTaskSchedulerErrorDomain] ||
                       error.code != BGTaskSchedulerErrorCodeTooManyPendingTaskRequests)) {
            answer(@"bgLimit", errorText(error));
            return;
        }
        id connection = [[BGTaskScheduler.sharedScheduler _scheduler] currentConnection];
        id proxy = [connection remoteObjectProxyWithErrorHandler:^(NSError *failure) {
            answer(@"bgLimit", errorText(failure));
        }];
        [proxy submitTaskRequest:[second _activity] withHandler:^(NSError *failure) {
            answer(@"bgLimit", fmt(@"replaced=%d %@", replaced, errorText(failure)));
        }];
    });
    ask(@"pending", ^{
        [BGTaskScheduler.sharedScheduler getPendingTaskRequestsWithCompletionHandler:^(NSArray *requests) {
            BGTaskRequest *request = requests.firstObject;
            BOOL matches = [request.identifier isEqualToString:@"sample.refresh"];
            if ([selected containsObject:@"bgLimit"]) matches &= request.earliestBeginDate.timeIntervalSinceNow > 1200;
            answer(@"pending", fmt(@"pending=%lu match=%d", (unsigned long)requests.count, matches));
        }];
    });
    ask(@"cancel", ^{
        [BGTaskScheduler.sharedScheduler cancelTaskRequestWithIdentifier:@"sample.refresh"];
        [BGTaskScheduler.sharedScheduler getPendingTaskRequestsWithCompletionHandler:^(NSArray *requests) {
            answer(@"cancel", fmt(@"remaining=%lu", (unsigned long)requests.count));
        }];
    });
    ask(@"suite", ^{
        NSString *suite = @"group.dev.ipaworkbench.survey";
        NSUserDefaults *prefs = [[NSUserDefaults alloc] initWithSuiteName:suite];
        [prefs registerDefaults:@{@"page": @1}];
        NSInteger before = [prefs integerForKey:@"page"];
        [prefs setInteger:7 forKey:@"page"];
        NSUserDefaults *next = [[NSUserDefaults alloc] initWithSuiteName:suite];
        NSInteger saved = [next integerForKey:@"page"];
        [prefs removeObjectForKey:@"page"];
        answer(@"suite", fmt(@"before=%ld saved=%ld reset=%ld", (long)before, (long)saved, (long)[prefs integerForKey:@"page"]));
    });
    NSDictionary *query = @{(id)kSecClass: (id)kSecClassGenericPassword, (id)kSecAttrService: @"survey", (id)kSecAttrAccount: @"local"};
    for (NSString *op in @[@"add", @"read", @"update", @"reread", @"delete", @"absent"]) ask(op, ^{
        NSMutableDictionary *q = query.mutableCopy;
        NSData *data = [@"token" dataUsingEncoding:NSUTF8StringEncoding];
        NSData *replacement = [@"new" dataUsingEncoding:NSUTF8StringEncoding];
        CFTypeRef value = NULL;
        OSStatus status;
        if ([op isEqual:@"add"]) {
            q[(id)kSecValueData] = data;
            status = SecItemAdd((__bridge CFDictionaryRef)q, NULL);
        } else if ([op isEqual:@"update"]) {
            status = SecItemUpdate((__bridge CFDictionaryRef)q, (__bridge CFDictionaryRef)@{(id)kSecValueData: replacement});
        } else if ([op isEqual:@"delete"]) {
            status = SecItemDelete((__bridge CFDictionaryRef)q);
        } else {
            q[(id)kSecReturnData] = @YES;
            status = SecItemCopyMatching((__bridge CFDictionaryRef)q, &value);
        }
        id result = CFBridgingRelease(value);
        answer(op, fmt(@"OSStatus=%d value=%@", (int)status, !result ? @"none" : [result isEqual:data] ? @"first" :
                       [result isEqual:replacement] ? @"new" : @"other"));
    });
    ask(@"ubiquity", ^{
        NSUbiquitousKeyValueStore *store = NSUbiquitousKeyValueStore.defaultStore;
        BOOL sync = [store synchronize];
        [store setLongLong:13 forKey:@"page"];
        long long page = [store longLongForKey:@"page"];
        [store removeObjectForKey:@"page"];
        answer(@"ubiquity", fmt(@"sync=%d page=%lld removed=%d", sync, page, ![store objectForKey:@"page"]));
    });
    ask(@"carrier", ^{
        CTTelephonyNetworkInfo *info = [CTTelephonyNetworkInfo new];
        NSDictionary *providers = info.serviceSubscriberCellularProviders;
        CTCarrier *carrier = providers.allValues.firstObject ?: info.subscriberCellularProvider;
        answer(@"carrier", fmt(@"lines=%lu radios=%lu name=%@ mcc=%@ mnc=%@ iso=%@", (unsigned long)providers.count,
            (unsigned long)info.serviceCurrentRadioAccessTechnology.count, carrier.carrierName, carrier.mobileCountryCode,
            carrier.mobileNetworkCode, carrier.isoCountryCode));
    });
    ask(@"hotspot", ^{
        [NEHotspotNetwork fetchCurrentWithCompletionHandler:^(NEHotspotNetwork *network) {
            answer(@"hotspot", fmt(@"network=%d", network != nil));
        }];
    });
    ask(@"activity", ^{
        CMMotionActivityManager *manager = [CMMotionActivityManager new];
        [self.keep addObject:manager];
        BOOL available = CMMotionActivityManager.isActivityAvailable;
        [manager queryActivityStartingFromDate:[NSDate dateWithTimeIntervalSinceNow:-3600] toDate:NSDate.date
            toQueue:NSOperationQueue.mainQueue withHandler:^(NSArray *items, NSError *error) {
                answer(@"activity", fmt(@"available=%d items=%lu %@", available, (unsigned long)items.count, errorText(error)));
            }];
    });
    ask(@"battery", ^{
        UIDevice *device = UIDevice.currentDevice;
        device.batteryMonitoringEnabled = YES;
        device.proximityMonitoringEnabled = YES;
        answer(@"battery", fmt(@"state=%ld level=%.2f proximity=%d near=%d", (long)device.batteryState, device.batteryLevel,
                               device.proximityMonitoringEnabled, device.proximityState));
        device.proximityMonitoringEnabled = device.batteryMonitoringEnabled = NO;
    });
    ask(@"index", ^{
        CSSearchableItemAttributeSet *attributes = [[CSSearchableItemAttributeSet alloc] initWithItemContentType:@"public.text"];
        attributes.title = @"Notebook";
        CSSearchableItem *item = [[CSSearchableItem alloc] initWithUniqueIdentifier:@"one" domainIdentifier:@"notes" attributeSet:attributes];
        [CSSearchableIndex.defaultSearchableIndex indexSearchableItems:@[item] completionHandler:^(NSError *error) {
            answer(@"index", errorText(error));
        }];
    });
    ask(@"unindex", ^{
        [CSSearchableIndex.defaultSearchableIndex deleteSearchableItemsWithIdentifiers:@[@"one"] completionHandler:^(NSError *error) {
            answer(@"unindex", errorText(error));
        }];
    });
    ask(@"donate", ^{
        INPersonHandle *handle = [[INPersonHandle alloc] initWithValue:@"peer@example.invalid" type:INPersonHandleTypeEmailAddress];
        INPerson *peer = [[INPerson alloc] initWithPersonHandle:handle nameComponents:nil displayName:@"Peer" image:nil
                                              contactIdentifier:nil customIdentifier:@"peer"];
        INSendMessageIntent *intent = [[INSendMessageIntent alloc] initWithRecipients:@[peer] outgoingMessageType:INOutgoingMessageTypeOutgoingMessageText
            content:@"Hello" speakableGroupName:nil conversationIdentifier:@"local" serviceName:nil sender:nil attachments:nil];
        INInteraction *interaction = [[INInteraction alloc] initWithIntent:intent response:nil];
        interaction.direction = INInteractionDirectionOutgoing;
        [interaction donateInteractionWithCompletion:^(NSError *error) { answer(@"donate", errorText(error)); }];
    });
    ask(@"watch", ^{
        if (!WCSession.isSupported) return answer(@"watch", @"unsupported");
        WCSession.defaultSession.delegate = self;
        [WCSession.defaultSession activateSession];
    });
    ask(@"metrics", ^{
        MXMetricManager *manager = MXMetricManager.sharedManager;
        [manager addSubscriber:self];
        NSUInteger count = manager.pastPayloads.count;
        NSUInteger diagnostics = manager.pastDiagnosticPayloads.count;
        [manager removeSubscriber:self];
        answer(@"metrics", fmt(@"metrics=%lu diagnostics=%lu", (unsigned long)count, (unsigned long)diagnostics));
    });
    ask(@"logs", ^{
        os_log(OS_LOG_DEFAULT, "Survey log sample");
        NSError *error = nil;
        OSLogStore *store = [OSLogStore storeWithScope:OSLogStoreCurrentProcessIdentifier error:&error];
        OSLogEnumerator *entries = [store entriesEnumeratorAndReturnError:&error];
        answer(@"logs", fmt(@"store=%d enumerator=%d first=%d %@", store != nil, entries != nil, entries.nextObject != nil, errorText(error)));
    });
}

- (NSURL *)document {
    NSURL *url = file(@"note.pdf");
    CGRect bounds = CGRectMake(0, 0, 320, 240);
    UIGraphicsBeginPDFContextToFile(url.path, bounds, nil);
    UIGraphicsBeginPDFPage();
    [@"Offline notebook" drawAtPoint:CGPointMake(20, 20) withAttributes:@{NSFontAttributeName: [UIFont systemFontOfSize:24]}];
    UIGraphicsEndPDFContext();
    return url;
}
- (void)documents {
    ask(@"pdf", ^{
        PDFDocument *doc = [[PDFDocument alloc] initWithURL:self.document];
        PDFPage *page = [doc pageAtIndex:0];
        UIImage *picture = [page thumbnailOfSize:CGSizeMake(160, 120) forBox:kPDFDisplayBoxMediaBox];
        answer(@"pdf", fmt(@"pages=%lu text=%d pixels=%zu", (unsigned long)doc.pageCount,
                           [page.string containsString:@"Offline"], CGImageGetWidth(picture.CGImage)));
    });
    ask(@"thumbnail", ^{
        QLThumbnailGenerationRequest *request = [[QLThumbnailGenerationRequest alloc] initWithFileAtURL:self.document
            size:CGSizeMake(160, 120) scale:1 representationTypes:QLThumbnailGenerationRequestRepresentationTypeThumbnail];
        [QLThumbnailGenerator.sharedGenerator generateBestRepresentationForRequest:request completionHandler:
            ^(QLThumbnailRepresentation *thumbnail, NSError *error) {
                answer(@"thumbnail", fmt(@"thumbnail=%d %@", thumbnail.UIImage != nil, errorText(error)));
            }];
    });
    ask(@"language", ^{
        NSString *text = @"The train leaves the station early tomorrow morning.";
        NLLanguageRecognizer *recognizer = [NLLanguageRecognizer new];
        [recognizer processString:text];
        NLTokenizer *tokenizer = [[NLTokenizer alloc] initWithUnit:NLTokenUnitWord];
        tokenizer.string = text;
        NSArray *words = [tokenizer tokensForRange:NSMakeRange(0, text.length)];
        answer(@"language", fmt(@"language=%@ words=%lu", recognizer.dominantLanguage, (unsigned long)words.count));
    });
    __block UIImage *qr;
    ask(@"qr", ^{
        CIFilter *filter = [CIFilter filterWithName:@"CIQRCodeGenerator"];
        [filter setValue:[@"Offline" dataUsingEncoding:NSUTF8StringEncoding] forKey:@"inputMessage"];
        CIImage *image = [filter.outputImage imageByApplyingTransform:CGAffineTransformMakeScale(10, 10)];
        CGImageRef bits = [[CIContext contextWithOptions:nil] createCGImage:image fromRect:image.extent];
        if (bits) {
            qr = [UIImage imageWithCGImage:bits];
            CGImageRelease(bits);
        }
        answer(@"qr", fmt(@"width=%.0f", qr.size.width));
    });
    for (NSString *name in @[@"barcode", @"ocr"]) ask(name, ^{
        BOOL text = [name isEqual:@"ocr"];
        if (!text && !qr) return answer(name, @"missing QR input");
        UIGraphicsBeginImageContextWithOptions(CGSizeMake(480, 480), YES, 1);
        [UIColor.whiteColor setFill];
        UIRectFill(CGRectMake(0, 0, 480, 480));
        if (text) [@"Offline" drawAtPoint:CGPointMake(80, 160) withAttributes:@{NSFontAttributeName: [UIFont systemFontOfSize:80]}];
        else [qr drawAtPoint:CGPointMake(60, 60)];
        UIImage *input = UIGraphicsGetImageFromCurrentImageContext();
        UIGraphicsEndImageContext();
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            VNImageRequestHandler *handler = [[VNImageRequestHandler alloc] initWithCGImage:input.CGImage options:@{}];
            VNRequest *request = text ? (VNRequest *)[VNRecognizeTextRequest new] : [VNDetectBarcodesRequest new];
            NSError *error = nil;
            BOOL ok = [handler performRequests:@[request] error:&error];
            id first = request.results.firstObject;
            NSString *payload = text ? [[(VNRecognizedTextObservation *)first topCandidates:1].firstObject string]
                                     : [(VNBarcodeObservation *)first payloadStringValue];
            answer(name, fmt(@"performed=%d found=%lu value=%@ %@", ok, (unsigned long)request.results.count, payload, errorText(error)));
        });
    });
}

static NSManagedObjectModel *model(BOOL upgraded) {
    NSManagedObjectModel *m = [NSManagedObjectModel new];
    NSEntityDescription *note = [NSEntityDescription new];
    note.name = @"Note";
    note.managedObjectClassName = @"NSManagedObject";
    NSAttributeDescription *title = [NSAttributeDescription new];
    title.name = @"title";
    title.attributeType = NSStringAttributeType;
    NSAttributeDescription *tag = [NSAttributeDescription new];
    tag.name = @"tag";
    tag.attributeType = NSStringAttributeType;
    tag.optional = YES;
    note.properties = upgraded ? @[title, tag] : @[title];
    m.entities = @[note];
    return m;
}

- (void)database {
    __block NSPersistentContainer *container;
    __block NSManagedObjectModel *v1;
    NSURL *source = file(@"before.sqlite"), *target = file(@"after.sqlite");
    ask(@"sqlite", ^{
        v1 = model(NO);
        container = [[NSPersistentContainer alloc] initWithName:@"Notes" managedObjectModel:v1];
        container.persistentStoreDescriptions = @[[NSPersistentStoreDescription persistentStoreDescriptionWithURL:source]];
        [container loadPersistentStoresWithCompletionHandler:^(NSPersistentStoreDescription *store, NSError *error) {
            answer(@"sqlite", fmt(@"type=%@ %@", store.type, errorText(error)));
        }];
    });
    ask(@"save", ^{
        [container performBackgroundTask:^(NSManagedObjectContext *context) {
            NSManagedObject *note = [NSEntityDescription insertNewObjectForEntityForName:@"Note" inManagedObjectContext:context];
            [note setValue:@"first" forKey:@"title"];
            NSError *error = nil;
            BOOL ok = [context save:&error];
            answer(@"save", fmt(@"saved=%d %@", ok, errorText(error)));
        }];
    });
    ask(@"migrate", ^{
        NSError *error = nil;
        NSPersistentStoreCoordinator *coordinator = container.persistentStoreCoordinator;
        if (![coordinator.persistentStores count] || ![coordinator removePersistentStore:coordinator.persistentStores.firstObject error:&error])
            return answer(@"migrate", fmt(@"no store %@", errorText(error)));
        NSManagedObjectModel *v2 = model(YES);
        NSMappingModel *mapping = [NSMappingModel inferredMappingModelForSourceModel:v1 destinationModel:v2 error:&error];
        NSMigrationManager *migration = [[NSMigrationManager alloc] initWithSourceModel:v1 destinationModel:v2];
        BOOL ok = mapping && [migration migrateStoreFromURL:source type:NSSQLiteStoreType options:nil withMappingModel:mapping
                                          toDestinationURL:target destinationType:NSSQLiteStoreType destinationOptions:nil error:&error];
        NSManagedObjectContext *context = [[NSManagedObjectContext alloc] initWithConcurrencyType:NSMainQueueConcurrencyType];
        context.persistentStoreCoordinator = [[NSPersistentStoreCoordinator alloc] initWithManagedObjectModel:v2];
        NSArray *rows = nil;
        if (ok && [context.persistentStoreCoordinator addPersistentStoreWithType:NSSQLiteStoreType configuration:nil URL:target options:nil error:&error])
            rows = [context executeFetchRequest:[NSFetchRequest fetchRequestWithEntityName:@"Note"] error:&error];
        answer(@"migrate", fmt(@"migrated=%d rows=%lu title=%@ %@", ok, (unsigned long)rows.count,
                               [rows.firstObject valueForKey:@"title"], errorText(error)));
    });
}

- (void)browser:(MCNearbyServiceBrowser *)browser didNotStartBrowsingForPeers:(NSError *)error { answer(@"browse", errorText(error)); }
- (void)browser:(MCNearbyServiceBrowser *)browser foundPeer:(MCPeerID *)peer withDiscoveryInfo:(NSDictionary *)info {}
- (void)browser:(MCNearbyServiceBrowser *)browser lostPeer:(MCPeerID *)peer {}
- (void)advertiser:(MCNearbyServiceAdvertiser *)advertiser didNotStartAdvertisingPeer:(NSError *)error { answer(@"advertise", errorText(error)); }
- (void)advertiser:(MCNearbyServiceAdvertiser *)advertiser didReceiveInvitationFromPeer:(MCPeerID *)peer withContext:(NSData *)context
 invitationHandler:(void (^)(BOOL, MCSession *))handler { handler(NO, nil); }

- (void)URLSession:(NSURLSession *)session downloadTask:(NSURLSessionDownloadTask *)task didFinishDownloadingToURL:(NSURL *)location {
    answer(@"download", @"unexpected file");
}
- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task didCompleteWithError:(NSError *)error {
    answer(@"download", errorText(error));
    [session finishTasksAndInvalidate];
}
- (void)network {
    ask(@"background", ^{
        NSProcessInfo *info = NSProcessInfo.processInfo;
        id token = [info beginActivityWithOptions:NSActivityBackground reason:@"Finish local work"];
        if (token) [info endActivity:token];
        answer(@"background", fmt(@"token=%d", token != nil));
    });
    ask(@"download", ^{
        NSURLSessionConfiguration *config = [NSURLSessionConfiguration backgroundSessionConfigurationWithIdentifier:@"sample.files"];
        config.timeoutIntervalForResource = getenv("SHORT_RESOURCE") ? 2 : 4;
        NSURLSession *session = [NSURLSession sessionWithConfiguration:config delegate:self delegateQueue:nil];
        [[session downloadTaskWithURL:[NSURL URLWithString:@"https://example.invalid/offline"]] resume];
    });
    __block MCPeerID *peer;
    ask(@"advertise", ^{
        peer = [[MCPeerID alloc] initWithDisplayName:@"Offline"];
        MCSession *session = [[MCSession alloc] initWithPeer:peer securityIdentity:nil encryptionPreference:MCEncryptionRequired];
        [self.keep addObject:session];
        MCNearbyServiceAdvertiser *ad = [[MCNearbyServiceAdvertiser alloc] initWithPeer:peer discoveryInfo:nil serviceType:@"survey"];
        ad.delegate = self;
        [ad startAdvertisingPeer];
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{
            [ad stopAdvertisingPeer];
            if (![done containsObject:@"advertise"]) answer(@"advertise", fmt(@"connected=%lu", (unsigned long)session.connectedPeers.count));
        });
    });
    ask(@"browse", ^{
        if (!peer) peer = [[MCPeerID alloc] initWithDisplayName:@"Offline"];
        MCNearbyServiceBrowser *browser = [[MCNearbyServiceBrowser alloc] initWithPeer:peer serviceType:@"survey"];
        browser.delegate = self;
        [browser startBrowsingForPeers];
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{
            [browser stopBrowsingForPeers];
            if (![done containsObject:@"browse"]) answer(@"browse", @"stopped");
        });
    });
}

- (void)finishSpeech:(NSString *)result {
    @synchronized (self) {
        if (_ended) return;
        _ended = YES;
        _speech = nil;
        NSError *error = nil;
        AVAudioFile *check = [[AVAudioFile alloc] initForReading:file(@"speech.caf") error:&error];
        answer(@"speechFile", fmt(@"frames=%lld read=%lld %@ %@", _written, check.length, result, errorText(error)));
    }
}
- (void)speechSynthesizer:(AVSpeechSynthesizer *)synth didFinishSpeechUtterance:(AVSpeechUtterance *)utterance {
    [self finishSpeech:@"finished"];
}
- (void)speechSynthesizer:(AVSpeechSynthesizer *)synth didCancelSpeechUtterance:(AVSpeechUtterance *)utterance {
    [self finishSpeech:@"cancelled"];
}
- (void)media {
    ask(@"playing", ^{
        MPRemoteCommand *play = MPRemoteCommandCenter.sharedCommandCenter.playCommand;
        id target = [play addTargetWithHandler:^MPRemoteCommandHandlerStatus(MPRemoteCommandEvent *event) {
            return MPRemoteCommandHandlerStatusCommandFailed;
        }];
        play.enabled = YES;
        MPNowPlayingInfoCenter *center = MPNowPlayingInfoCenter.defaultCenter;
        center.nowPlayingInfo = @{MPMediaItemPropertyTitle: @"Offline", MPMediaItemPropertyPlaybackDuration: @20};
        NSString *title = center.nowPlayingInfo[MPMediaItemPropertyTitle];
        center.nowPlayingInfo = nil;
        [play removeTarget:target];
        answer(@"playing", fmt(@"target=%d title=%@", target != nil, title));
    });
    ask(@"permission", ^{
        [AVAudioSession.sharedInstance requestRecordPermission:^(BOOL granted) {
            answer(@"permission", fmt(@"granted=%d", granted));
        }];
    });
    ask(@"recorder", ^{
        NSError *error = nil;
        AVAudioRecorder *recorder = [[AVAudioRecorder alloc] initWithURL:file(@"sample.m4a")
            settings:@{AVFormatIDKey: @(kAudioFormatMPEG4AAC), AVSampleRateKey: @44100, AVNumberOfChannelsKey: @1} error:&error];
        BOOL prepared = [recorder prepareToRecord];
        BOOL started = prepared && [recorder recordForDuration:0.1];
        [recorder stop];
        answer(@"recorder", fmt(@"created=%d prepared=%d started=%d %@", recorder != nil, prepared, started, errorText(error)));
    });
    ask(@"speechFile", ^{
        AVSpeechSynthesizer *writer = [AVSpeechSynthesizer new];
        writer.delegate = self;
        [self.keep addObject:writer];
        AVSpeechUtterance *utterance = [AVSpeechUtterance speechUtteranceWithString:@"Hello"];
        utterance.voice = [AVSpeechSynthesisVoice voiceWithLanguage:@"en-US"];
        [writer writeUtterance:utterance toBufferCallback:^(AVAudioBuffer *buffer) {
            AVAudioPCMBuffer *pcm = (AVAudioPCMBuffer *)buffer;
            // 21D61 delivers a final one-frame buffer. Finish on the delegate
            // callback, not on an assumed zero-length end marker.
            @synchronized (self) {
                if (_ended || !pcm.frameLength) return;
                NSError *error = nil;
                if (!_speech) _speech = [[AVAudioFile alloc] initForWriting:file(@"speech.caf") settings:pcm.format.settings
                    commonFormat:pcm.format.commonFormat interleaved:pcm.format.interleaved error:&error];
                if ([_speech writeFromBuffer:pcm error:&error]) _written += pcm.frameLength;
                else [self finishSpeech:fmt(@"write failed %@", errorText(error))];
            }
        }];
    });
    ask(@"writer", ^{
        NSError *error = nil;
        double start = now();
        AVAssetWriter *writer = [[AVAssetWriter alloc] initWithURL:file(@"clip.mp4") fileType:AVFileTypeMPEG4 error:&error];
        printf("writer created %.1f ms\n", now() - start);
        AVAssetWriterInput *input = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo
            outputSettings:@{AVVideoCodecKey: AVVideoCodecTypeH264, AVVideoWidthKey: @128, AVVideoHeightKey: @128}];
        AVAssetWriterInputPixelBufferAdaptor *adaptor = [AVAssetWriterInputPixelBufferAdaptor
            assetWriterInputPixelBufferAdaptorWithAssetWriterInput:input sourcePixelBufferAttributes:
            @{(id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_32BGRA), (id)kCVPixelBufferWidthKey: @128,
              (id)kCVPixelBufferHeightKey: @128}];
        if (![writer canAddInput:input]) return answer(@"writer", fmt(@"cannot add %@", errorText(error ?: writer.error)));
        [writer addInput:input];
        printf("writer added %.1f ms\n", now() - start);
        if (![writer startWriting]) return answer(@"writer", fmt(@"start %@", errorText(writer.error)));
        [writer startSessionAtSourceTime:kCMTimeZero];
        __block int index = 0;
        [input requestMediaDataWhenReadyOnQueue:dispatch_queue_create("survey.writer", DISPATCH_QUEUE_SERIAL) usingBlock:^{
            while (input.readyForMoreMediaData && index < 4) {
                CVPixelBufferRef buffer = NULL;
                CVReturn rc = CVPixelBufferPoolCreatePixelBuffer(NULL, adaptor.pixelBufferPool, &buffer);
                if (buffer) {
                    CVPixelBufferLockBaseAddress(buffer, 0);
                    memset(CVPixelBufferGetBaseAddress(buffer), 60 * index, CVPixelBufferGetBytesPerRow(buffer) * 128);
                    CVPixelBufferUnlockBaseAddress(buffer, 0);
                }
                BOOL ok = buffer && [adaptor appendPixelBuffer:buffer withPresentationTime:CMTimeMake(index, 24)];
                if (buffer) CVPixelBufferRelease(buffer);
                if (!ok) {
                    [input markAsFinished];
                    answer(@"writer", fmt(@"append=%d cv=%d %@", index, (int)rc, errorText(writer.error)));
                    [writer cancelWriting];
                    return;
                }
                index++;
            }
            if (index == 4) {
                ++index;
                [input markAsFinished];
                [writer finishWritingWithCompletionHandler:^{
                    answer(@"writer", fmt(@"status=%ld bytes=%lu %@", (long)writer.status,
                        (unsigned long)[NSData dataWithContentsOfURL:writer.outputURL].length, errorText(writer.error)));
                }];
            }
        }];
    });
    videoSteps();
    ask(@"export", ^{
        NSURL *source = [NSBundle.mainBundle URLForResource:@"tone" withExtension:@"wav"];
        AVAssetExportSession *session = [[AVAssetExportSession alloc] initWithAsset:[AVURLAsset URLAssetWithURL:source options:nil]
                                                                         presetName:AVAssetExportPresetAppleM4A];
        if (!session) return answer(@"export", @"no exporter");
        session.outputURL = file(@"audio.m4a");
        session.outputFileType = AVFileTypeAppleM4A;
        [session exportAsynchronouslyWithCompletionHandler:^{
            answer(@"export", fmt(@"status=%ld bytes=%lu %@", (long)session.status,
                (unsigned long)[NSData dataWithContentsOfURL:session.outputURL].length, errorText(session.error)));
        }];
    });
    ask(@"haptics", ^{
        BOOL support = CHHapticEngine.capabilitiesForHardware.supportsHaptics;
        NSError *error = nil;
        CHHapticEngine *engine = [[CHHapticEngine alloc] initAndReturnError:&error];
        answer(@"haptics", fmt(@"supported=%d engine=%d %@", support, engine != nil, errorText(error)));
    });
}

- (UIViewController *)documentInteractionControllerViewControllerForPreview:(UIDocumentInteractionController *)controller {
    return self.window.rootViewController;
}
- (void)documentInteractionControllerDidEndPreview:(UIDocumentInteractionController *)controller {
    answer(@"document", @"closed");
}
- (void)safariViewController:(SFSafariViewController *)controller didCompleteInitialLoad:(BOOL)loaded {
    answer(@"safari", fmt(@"presented=%d loaded=%d", controller.presentingViewController != nil, loaded));
}
- (void)panels {
    UIViewController *root = self.window.rootViewController;
    ask(@"message", ^{
        answer(@"message", fmt(@"canSend=%d attachments=%d", MFMessageComposeViewController.canSendText,
                               MFMessageComposeViewController.canSendAttachments));
    });
    ask(@"print", ^{
        double start = now();
        UIPrintInteractionController *print = UIPrintInteractionController.sharedPrintController;
        printf("print controller %.1f ms\n", now() - start);
        NSURL *pdf = self.document;
        printf("print PDF %.1f ms\n", now() - start);
        print.printingItem = pdf;
        printf("print item %.1f ms\n", now() - start);
        BOOL shown = [print presentAnimated:NO completionHandler:^(UIPrintInteractionController *controller, BOOL completed, NSError *error) {
            answer(@"print", fmt(@"completed=%d %@", completed, errorText(error)));
        }];
        if (!shown) return answer(@"print", @"not presented");
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{ [print dismissAnimated:NO]; });
    });
    ask(@"share", ^{
        UIActivityViewController *share = [[UIActivityViewController alloc] initWithActivityItems:@[@"Offline note"] applicationActivities:nil];
        [root presentViewController:share animated:NO completion:^{
            BOOL shown = share.view.window != nil;
            [root dismissViewControllerAnimated:NO completion:^{ answer(@"share", fmt(@"visible=%d dismissed", shown)); }];
        }];
    });
    ask(@"safari", ^{
        SFSafariViewController *page = [[SFSafariViewController alloc] initWithURL:[NSURL URLWithString:@"https://example.invalid/"]];
        page.delegate = self;
        [root presentViewController:page animated:NO completion:nil];
    });
    ask(@"document", ^{
        UIDocumentInteractionController *preview = [UIDocumentInteractionController interactionControllerWithURL:self.document];
        preview.delegate = self;
        [self.keep addObject:preview];
        if (![preview presentPreviewAnimated:NO]) return answer(@"document", @"not presented");
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{ [preview dismissPreviewAnimated:NO]; });
    });
}

- (void)renderer:(id<SCNSceneRenderer>)renderer didRenderScene:(SCNScene *)scene atTime:(NSTimeInterval)time {
    if (++_frames == 4) answer(@"scene", @"frames=4");
}
- (void)run {
    [self startup];
    [self database];
    [self documents];
    [self network];
    [self media];
    [self panels];
    ask(@"sprite", ^{
        SKView *view = [[SKView alloc] initWithFrame:CGRectMake(0, 0, 200, 200)];
        [self.window.rootViewController.view addSubview:view];
        Frames *scene = [[Frames alloc] initWithSize:view.bounds.size];
        SKSpriteNode *node = [SKSpriteNode spriteNodeWithColor:UIColor.redColor size:CGSizeMake(40, 40)];
        node.position = CGPointMake(100, 100);
        [scene addChild:node];
        [node runAction:[SKAction rotateByAngle:1 duration:0.5]];
        [view presentScene:scene];
    });
    ask(@"scene", ^{
        SCNView *view = [[SCNView alloc] initWithFrame:CGRectMake(0, 0, 200, 200) options:nil];
        [self.window.rootViewController.view addSubview:view];
        SCNScene *scene = [SCNScene scene];
        SCNNode *box = [SCNNode nodeWithGeometry:[SCNBox boxWithWidth:1 height:1 length:1 chamferRadius:0]];
        [scene.rootNode addChildNode:box];
        SCNNode *camera = [SCNNode node];
        camera.camera = [SCNCamera camera];
        camera.position = SCNVector3Make(0, 0, 3);
        [scene.rootNode addChildNode:camera];
        [box runAction:[SCNAction rotateByX:0 y:1 z:0 duration:1]];
        view.autoenablesDefaultLighting = YES;
        view.delegate = self;
        view.rendersContinuously = YES;
        view.scene = scene;
    });
    puts("probe finished");
    exit(0);
}
@end

int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(Survey.class)); }
}
