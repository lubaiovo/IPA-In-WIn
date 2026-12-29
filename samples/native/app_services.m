// Services that apps and their analytics, payment and sharing SDKs query
// while they start: the pasteboard (invite codes), URL schemes of other apps,
// carrier and radio, reachability, the advertising identifier, DeviceCheck,
// biometrics, camera and microphone permission, contacts, calendars, speech,
// on-device text and image analysis, the keyboard languages and the now
// playing center. Each step prints a line before it starts and one with its
// answer, so that a stop names the service. Asynchronous answers are awaited
// for at most 10 seconds each; a missing callback is printed, not an answer.
#import <AVFoundation/AVFoundation.h>
#import <AdSupport/AdSupport.h>
#import <Contacts/Contacts.h>
#import <CoreTelephony/CTCarrier.h>
#import <CoreTelephony/CTTelephonyNetworkInfo.h>
#import <DeviceCheck/DeviceCheck.h>
#import <EventKit/EventKit.h>
#import <LocalAuthentication/LocalAuthentication.h>
#import <MediaPlayer/MediaPlayer.h>
#import <NaturalLanguage/NaturalLanguage.h>
#import <Speech/Speech.h>
#import <SystemConfiguration/SystemConfiguration.h>
#import <UIKit/UIKit.h>
#import <Vision/Vision.h>
#include <dlfcn.h>
#include <netinet/in.h>
#include <objc/message.h>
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

@interface AppServicesDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow* window;
@end

@implementation AppServicesDelegate
- (BOOL)application:(UIApplication*)application didFinishLaunchingWithOptions:(NSDictionary*)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    self.window.backgroundColor = UIColor.blackColor;
    [self.window makeKeyAndVisible];
    dispatch_async(dispatch_get_main_queue(), ^{ [self run]; });
    return YES;
}

- (void)run {
    step("pasteboard");
    UIPasteboard* pasteboard = UIPasteboard.generalPasteboard;
    printf("pasteboard strings %d urls %d change %ld\n", pasteboard.hasStrings, pasteboard.hasURLs, (long)pasteboard.changeCount);
    pasteboard.string = @"ipaworkbench-invite";
    printf("pasteboard round trip %d\n", [pasteboard.string isEqualToString:@"ipaworkbench-invite"]);
    printf("pasteboard change after write %ld\n", (long)pasteboard.changeCount);
    // A named pasteboard, as OpenUDID-style identifiers keep one per app.
    UIPasteboard* named = [UIPasteboard pasteboardWithName:@"dev.ipaworkbench.slot" create:YES];
    named.string = @"slot-value";
    printf("named pasteboard round trip %d\n", [named.string isEqualToString:@"slot-value"]);

    step("url schemes");
    printf("can open weixin %d http %d\n", [UIApplication.sharedApplication canOpenURL:[NSURL URLWithString:@"weixin://"]],
           [UIApplication.sharedApplication canOpenURL:[NSURL URLWithString:@"https://example.com"]]);

    step("telephony");
    CTTelephonyNetworkInfo* telephony = [CTTelephonyNetworkInfo new];
    printf("telephony providers %lu radio %lu\n", (unsigned long)telephony.serviceSubscriberCellularProviders.count,
           (unsigned long)telephony.serviceCurrentRadioAccessTechnology.count);

    step("reachability");
    struct sockaddr_in zero = {.sin_len = sizeof zero, .sin_family = AF_INET};
    SCNetworkReachabilityRef reachability = SCNetworkReachabilityCreateWithAddress(NULL, (const struct sockaddr*)&zero);
    SCNetworkReachabilityFlags flags = 0;
    printf("reachability flags valid %d\n", reachability && SCNetworkReachabilityGetFlags(reachability, &flags));
    if (reachability) CFRelease(reachability);

    step("advertising");
    printf("advertising identifier zero %d\n",
           [ASIdentifierManager.sharedManager.advertisingIdentifier.UUIDString isEqualToString:@"00000000-0000-0000-0000-000000000000"]);
    printf("vendor identifier %d\n", UIDevice.currentDevice.identifierForVendor != nil);
    // AdServices waits 1.5 seconds on the main thread when nobody answers it
    dlopen("/System/Library/Frameworks/AdServices.framework/AdServices", RTLD_NOW);
    NSError* attribution = nil;
    CFAbsoluteTime asked = CFAbsoluteTimeGetCurrent();
    NSString* token = ((NSString* (*)(id, SEL, NSError**))objc_msgSend)(NSClassFromString(@"AAAttribution"),
                                                                       sel_registerName("attributionTokenWithError:"), &attribution);
    CFAbsoluteTime waited = CFAbsoluteTimeGetCurrent() - asked;
    printf("attribution token %d error %ld at once %d (%.0f ms)\n", token != nil, (long)attribution.code, waited < 1, waited * 1000);

    step("devicecheck");
    printf("devicecheck supported %d\n", DCDevice.currentDevice.supported);
    if (DCDevice.currentDevice.supported) {
        __block BOOL generated = NO;
        [DCDevice.currentDevice generateTokenWithCompletionHandler:^(NSData* token, NSError* error) {
            printf("devicecheck token %d error %s %ld\n", token != nil, error ? error.domain.UTF8String : "none", (long)error.code);
            generated = YES;
        }];
        if (!await(&generated)) puts("devicecheck token: no callback");
    }

    step("biometrics");
    LAContext* authentication = [LAContext new];
    NSError* error = nil;
    BOOL biometrics = [authentication canEvaluatePolicy:LAPolicyDeviceOwnerAuthenticationWithBiometrics error:&error];
    printf("biometrics %d type %ld error %ld\n", biometrics, (long)authentication.biometryType, (long)error.code);

    step("capture");
    printf("camera status %ld microphone status %ld\n", (long)[AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo],
           (long)[AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio]);
    printf("camera device %d\n", [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeVideo] != nil);

    step("contacts");
    printf("contacts status %ld\n", (long)[CNContactStore authorizationStatusForEntityType:CNEntityTypeContacts]);

    step("calendars");
    printf("calendar status %ld\n", (long)[EKEventStore authorizationStatusForEntityType:EKEntityTypeEvent]);

    step("speech");
    printf("speech status %ld\n", (long)SFSpeechRecognizer.authorizationStatus);

    step("language");
    printf("language %s\n", [NLLanguageRecognizer dominantLanguageForString:@"今天天气很好，我们一起去公园散步吧。"].UTF8String);
    NLTokenizer* tokenizer = [[NLTokenizer alloc] initWithUnit:NLTokenUnitWord];
    tokenizer.string = @"今天天气很好";
    printf("words %lu\n", (unsigned long)[tokenizer tokensForRange:NSMakeRange(0, tokenizer.string.length)].count);

    step("vision");
    CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
    CGContextRef bitmap = CGBitmapContextCreate(NULL, 256, 256, 8, 256 * 4, space, kCGImageAlphaPremultipliedLast);
    CGContextSetRGBFillColor(bitmap, 1, 1, 1, 1);
    CGContextFillRect(bitmap, CGRectMake(0, 0, 256, 256));
    CGContextSetRGBFillColor(bitmap, 0, 0, 0, 1);
    CGContextFillRect(bitmap, CGRectMake(64, 64, 128, 96));
    CGImageRef image = CGBitmapContextCreateImage(bitmap);
    VNDetectRectanglesRequest* rectangles = [VNDetectRectanglesRequest new];
    VNImageRequestHandler* handler = [[VNImageRequestHandler alloc] initWithCGImage:image options:@{}];
    BOOL performed = [handler performRequests:@[ rectangles ] error:&error];
    printf("vision rectangles %d count %lu error %ld\n", performed, (unsigned long)rectangles.results.count, (long)error.code);
    CGImageRelease(image);
    CGContextRelease(bitmap);
    CGColorSpaceRelease(space);

    step("keyboards");
    printf("input modes %lu\n", (unsigned long)UITextInputMode.activeInputModes.count);

    step("now playing");
    MPNowPlayingInfoCenter.defaultCenter.nowPlayingInfo = @{MPMediaItemPropertyTitle: @"ipaworkbench"};
    printf("now playing %d\n", MPNowPlayingInfoCenter.defaultCenter.nowPlayingInfo != nil);
    [MPRemoteCommandCenter.sharedCommandCenter.playCommand addTargetWithHandler:^MPRemoteCommandHandlerStatus(MPRemoteCommandEvent* event) {
        return MPRemoteCommandHandlerStatusSuccess;
    }];
    puts("remote commands");

    step("locale");
    printf("locale %s zone %s languages %lu\n", NSLocale.currentLocale.localeIdentifier.UTF8String,
           NSTimeZone.localTimeZone.name.UTF8String, (unsigned long)NSLocale.preferredLanguages.count);

    puts("app services finished");
    fflush(stdout);
    exit(0);
}
@end

int main(int argc, char** argv) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass([AppServicesDelegate class]));
    }
}
