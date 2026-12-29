// Media and presentation services that apps reach from a button rather than
// at start: text to speech (language and reading apps), recording from the
// microphone (voice chat in games, voice messages), the audio engine's input,
// ARKit's support query, PDF generation and drawing, the share sheet, an
// in-app Safari view, the image picker's sources, the Sign in with Apple
// button, screen recording, system sounds and feedback generators. Each step
// prints a line before it starts and one with its answer, so that a stop names
// the service. Asynchronous answers are awaited for at most 10 seconds each.
#import <ARKit/ARKit.h>
#import <AVFoundation/AVFoundation.h>
#import <AudioToolbox/AudioToolbox.h>
#import <AuthenticationServices/AuthenticationServices.h>
#import <PDFKit/PDFKit.h>
#import <ReplayKit/ReplayKit.h>
#import <SafariServices/SafariServices.h>
#import <UIKit/UIKit.h>
#include <stdio.h>

static void step(const char* name) {
    printf("step %s\n", name);
    fflush(stdout);
}

// Runs the main run loop until `done` is set or `seconds` pass.
static BOOL await_for(BOOL* done, double seconds) {
    NSDate* limit = [NSDate dateWithTimeIntervalSinceNow:seconds];
    while (!*done && [limit timeIntervalSinceNow] > 0)
        [NSRunLoop.mainRunLoop runMode:NSDefaultRunLoopMode beforeDate:[NSDate dateWithTimeIntervalSinceNow:0.05]];
    return *done;
}

static void spin(double seconds) {
    BOOL never = NO;
    await_for(&never, seconds);
}

@interface MediaServicesDelegate : UIResponder <UIApplicationDelegate, AVSpeechSynthesizerDelegate>
@property(nonatomic, strong) UIWindow* window;
@property(nonatomic) BOOL spoken, started;
@end

@implementation MediaServicesDelegate
- (BOOL)application:(UIApplication*)application didFinishLaunchingWithOptions:(NSDictionary*)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    self.window.backgroundColor = UIColor.blackColor;
    [self.window makeKeyAndVisible];
    // Not from a block of the main queue: until that returned, nothing else on the queue would run, and the share sheet waits
    // there for its service.
    [self performSelector:@selector(run) withObject:nil afterDelay:0];
    return YES;
}

- (void)speechSynthesizer:(AVSpeechSynthesizer*)s didStartSpeechUtterance:(AVSpeechUtterance*)u { self.started = YES; }
- (void)speechSynthesizer:(AVSpeechSynthesizer*)s didFinishSpeechUtterance:(AVSpeechUtterance*)u { self.spoken = YES; }

// Presents `controller` over the root view controller, waits for it to appear,
// then dismisses it. Prints whether both completions ran.
- (void)present:(UIViewController*)controller name:(const char*)name {
    __block BOOL shown = NO, dismissed = NO;
    UIViewController* root = self.window.rootViewController;
    [root presentViewController:controller animated:NO completion:^{ shown = YES; }];
    await_for(&shown, 10);
    BOOL visible = shown && root.presentedViewController == controller;
    spin(0.5);
    [root dismissViewControllerAnimated:NO completion:^{ dismissed = YES; }];
    await_for(&dismissed, 10);
    printf("%s presented %d dismissed %d\n", name, visible, dismissed);
    fflush(stdout);
}

- (void)run {
    step("speech");
    NSArray<AVSpeechSynthesisVoice*>* voices = AVSpeechSynthesisVoice.speechVoices;
    AVSpeechSynthesisVoice* voice = [AVSpeechSynthesisVoice voiceWithLanguage:@"en-US"];
    printf("speech voices %d en-US %d\n", voices.count > 0, voice != nil);
    AVSpeechSynthesizer* synthesizer = [AVSpeechSynthesizer new];
    synthesizer.delegate = self;
    AVSpeechUtterance* utterance = [AVSpeechUtterance speechUtteranceWithString:@"Hello"];
    utterance.voice = voice;
    [synthesizer speakUtterance:utterance];
    BOOL finished = NO;
    NSDate* limit = [NSDate dateWithTimeIntervalSinceNow:10];
    while (!self.spoken && [limit timeIntervalSinceNow] > 0) spin(0.1);
    finished = self.spoken;
    printf("speech started %d finished %d\n", self.started, finished);
    if (!finished) [synthesizer stopSpeakingAtBoundary:AVSpeechBoundaryImmediate];

    step("recorder");
    AVAudioSession* session = AVAudioSession.sharedInstance;
    NSError* error = nil;
    BOOL category = [session setCategory:AVAudioSessionCategoryPlayAndRecord
                             withOptions:AVAudioSessionCategoryOptionDefaultToSpeaker error:&error];
    BOOL active = [session setActive:YES error:&error];
    printf("record category %d active %d input available %d\n", category, active, session.isInputAvailable);
    NSURL* file = [NSURL fileURLWithPath:[NSTemporaryDirectory() stringByAppendingPathComponent:@"voice.m4a"]];
    AVAudioRecorder* recorder = [[AVAudioRecorder alloc] initWithURL:file settings:@{
        AVFormatIDKey: @(kAudioFormatMPEG4AAC), AVSampleRateKey: @44100, AVNumberOfChannelsKey: @1} error:&error];
    BOOL prepared = [recorder prepareToRecord];
    BOOL recording = [recorder record];
    spin(1);
    NSTimeInterval seconds = recorder.currentTime;
    [recorder stop];
    printf("recorder created %d prepared %d recording %d time %d error %ld\n", recorder != nil, prepared, recording,
           seconds > 0.5, (long)error.code);

    step("audio engine input");
    AVAudioEngine* engine = [AVAudioEngine new];
    AVAudioFormat* input = [engine.inputNode inputFormatForBus:0];
    printf("engine input rate %d channels %u\n", input.sampleRate > 0, (unsigned)input.channelCount);

    step("arkit");
    printf("arkit world %d face %d\n", ARWorldTrackingConfiguration.isSupported, ARFaceTrackingConfiguration.isSupported);

    step("pdf");
    UIGraphicsPDFRenderer* pdfRenderer = [[UIGraphicsPDFRenderer alloc] initWithBounds:CGRectMake(0, 0, 200, 200)];
    NSData* pdf = [pdfRenderer PDFDataWithActions:^(UIGraphicsPDFRendererContext* context) {
        [context beginPage];
        [UIColor.redColor setFill];
        UIRectFill(CGRectMake(0, 0, 200, 200));
        [@"PDF" drawAtPoint:CGPointMake(20, 20) withAttributes:@{NSFontAttributeName: [UIFont systemFontOfSize:30]}];
    }];
    PDFDocument* document = [[PDFDocument alloc] initWithData:pdf];
    PDFPage* page = [document pageAtIndex:0];
    UIImage* thumbnail = [page thumbnailOfSize:CGSizeMake(50, 50) forBox:kPDFDisplayBoxMediaBox];
    unsigned red = 0;
    if (thumbnail.CGImage) {
        uint8_t pixel[4] = {0};
        CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
        CGContextRef bitmap = CGBitmapContextCreate(pixel, 1, 1, 8, 4, space, kCGImageAlphaPremultipliedLast);
        CGContextDrawImage(bitmap, CGRectMake(-10, -10, 50, 50), thumbnail.CGImage);
        red = pixel[0] > 200 && pixel[1] < 60 && pixel[2] < 60;
        CGContextRelease(bitmap);
        CGColorSpaceRelease(space);
    }
    printf("pdf bytes %d pages %lu text %d thumbnail red %u\n", pdf.length > 100, (unsigned long)document.pageCount,
           [page.string containsString:@"PDF"], red);

    step("share sheet");
    [self present:[[UIActivityViewController alloc] initWithActivityItems:@[@"Hello", [NSURL URLWithString:@"https://example.com"]]
                                                    applicationActivities:nil] name:"share sheet"];

    step("safari view");
    [self present:[[SFSafariViewController alloc] initWithURL:[NSURL URLWithString:@"https://example.com"]] name:"safari view"];

    step("image picker");
    printf("image picker camera %d library %d\n", [UIImagePickerController isSourceTypeAvailable:UIImagePickerControllerSourceTypeCamera],
           [UIImagePickerController isSourceTypeAvailable:UIImagePickerControllerSourceTypePhotoLibrary]);

    step("apple id button");
    ASAuthorizationAppleIDButton* button = [ASAuthorizationAppleIDButton buttonWithType:ASAuthorizationAppleIDButtonTypeSignIn
                                                                                  style:ASAuthorizationAppleIDButtonStyleBlack];
    button.frame = CGRectMake(20, 100, 200, 44);
    [self.window.rootViewController.view addSubview:button];
    [button layoutIfNeeded];
    spin(0.3);
    printf("apple id button %d\n", button != nil && button.window != nil);

    step("replaykit");
    printf("replaykit available %d\n", RPScreenRecorder.sharedRecorder.available);

    step("feedback");
    UIImpactFeedbackGenerator* impact = [[UIImpactFeedbackGenerator alloc] initWithStyle:UIImpactFeedbackStyleMedium];
    [impact prepare];
    [impact impactOccurred];
    UINotificationFeedbackGenerator* notification = [UINotificationFeedbackGenerator new];
    [notification notificationOccurred:UINotificationFeedbackTypeSuccess];
    [[UISelectionFeedbackGenerator new] selectionChanged];
    __block BOOL sound = NO;
    AudioServicesPlaySystemSoundWithCompletion(1104, ^{ sound = YES; });
    await_for(&sound, 10);
    printf("feedback done system sound completed %d\n", sound);

    printf("media services finished\n");
    fflush(stdout);
    exit(0);
}
@end

int main(int argc, char* argv[]) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(MediaServicesDelegate.class)); }
}
