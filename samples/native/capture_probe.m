// Everything an App does with the microphone, for tests/verify_capture.py.
#import <AVFoundation/AVFoundation.h>
#import <UIKit/UIKit.h>
#import <AudioToolbox/AudioToolbox.h>
#include <stdatomic.h>
#include <stdio.h>
#include <time.h>

static double now(void) {
    return clock_gettime_nsec_np(CLOCK_MONOTONIC) / 1e6;
}

static void pump(void) {
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, .01, false);
}

// Pump the main run loop too. The frameworks need not call back on the
// requesting thread. Keep each reply alive even after a timeout.
static void permission(AVAudioSession *session, AVMediaType type, const char *name) {
    double start = now();
    printf("begin %s\n", name);
    if (type) {
        long status = [AVCaptureDevice authorizationStatusForMediaType:type];
        printf("status %s=%ld ms=%.1f\n", name, status, now() - start);
        start = now();
    }
    __block atomic_int result = 0;
    void (^answer)(BOOL) = ^(BOOL allowed) { atomic_store(&result, allowed ? 2 : 1); };
    if (type) [AVCaptureDevice requestAccessForMediaType:type completionHandler:answer];
    else [session requestRecordPermission:answer];
    while (!atomic_load(&result) && now() - start < 5000) pump();
    int value = atomic_load(&result);
    printf("permission %s=%s ms=%.1f\n", name, value ? (value == 2 ? "allowed" : "denied") : "timeout", now() - start);
}

static atomic_uint callbacks, audible;
static void receive(void *context, AudioQueueRef queue, AudioQueueBufferRef buffer, const AudioTimeStamp *time,
                    UInt32 packets, const AudioStreamPacketDescription *descriptions) {
    const int16_t *samples = buffer->mAudioData;
    unsigned count = 0;
    for (unsigned i = 0; i < buffer->mAudioDataByteSize / 2; ++i)
        count += samples[i] > 64 || samples[i] < -64;
    atomic_fetch_add(&audible, count);
    atomic_fetch_add(&callbacks, 1);
    AudioQueueEnqueueBuffer(queue, buffer, 0, NULL);
}

static void input(void) {
    puts("begin queue");
    double start = now();
    AudioStreamBasicDescription format = {48000, kAudioFormatLinearPCM,
        kAudioFormatFlagIsSignedInteger | kAudioFormatFlagIsPacked, 2, 1, 2, 1, 16, 0};
    AudioQueueRef queue = NULL;
    OSStatus error = AudioQueueNewInput(&format, receive, NULL, NULL, NULL, 0, &queue);
    printf("queue new=%d ms=%.1f\n", (int)error, now() - start);
    if (error) return;
    start = now();
    for (int i = 0; !error && i < 3; ++i) {
        AudioQueueBufferRef buffer;
        error = AudioQueueAllocateBuffer(queue, 4096, &buffer);
        if (!error) error = AudioQueueEnqueueBuffer(queue, buffer, 0, NULL);
    }
    printf("queue buffers=%d ms=%.1f\n", (int)error, now() - start);
    if (!error) {
        start = now();
        error = AudioQueueStart(queue, NULL);
        printf("queue start=%d ms=%.1f\n", (int)error, now() - start);
        if (!error) {
            start = now();
            while (now() - start < 1500 && atomic_load(&callbacks) < 12) pump();
            error = AudioQueueStop(queue, true);
            printf("queue stop=%d callbacks=%u audible=%u ms=%.1f\n", (int)error,
                   atomic_load(&callbacks), atomic_load(&audible), now() - start);
        }
    }
    start = now();
    error = AudioQueueDispose(queue, true);
    printf("queue dispose=%d ms=%.1f\n", (int)error, now() - start);
}

static void recorder(void) {
    puts("begin recorder");
    NSURL *place = [[NSURL fileURLWithPath:NSTemporaryDirectory()] URLByAppendingPathComponent:@"probe.caf"];
    NSError *error = nil;
    AVAudioRecorder *recorder = [[AVAudioRecorder alloc] initWithURL:place settings:@{AVFormatIDKey: @(kAudioFormatLinearPCM),
        AVSampleRateKey: @44100, AVNumberOfChannelsKey: @1, AVLinearPCMBitDepthKey: @16} error:&error];
    recorder.meteringEnabled = YES;
    BOOL ok = [recorder record];
    for (double start = now(); ok && now() - start < 1000;) pump();
    [recorder updateMeters];
    double level = ok ? [recorder averagePowerForChannel:0] : -999;
    [recorder stop];
    AVAudioFile *file = [[AVAudioFile alloc] initForReading:place error:NULL];
    printf("recorder ok=%d error=%ld level=%.1f frames=%lld\n", ok, (long)error.code, level, file.length);
}

static void probe(void) {
    double start = now();
    puts("begin session");
    AVAudioSession *session = AVAudioSession.sharedInstance;
    printf("session present=%d ms=%.1f\n", session != nil, now() - start);
    permission(session, nil, "record");
    if (getenv("CAPTURE_DUPLEX")) {
        extern void capture_duplex(AVAudioSession *, const char *);
        capture_duplex(session, getenv("CAPTURE_DUPLEX"));
        return;
    }
    permission(session, AVMediaTypeAudio, "audio");
    permission(session, AVMediaTypeVideo, "video");
    puts("begin discovery");
    start = now();
    NSArray *types = @[AVCaptureDeviceTypeBuiltInMicrophone, AVCaptureDeviceTypeBuiltInWideAngleCamera];
    NSArray *devices = [AVCaptureDeviceDiscoverySession discoverySessionWithDeviceTypes:types
        mediaType:nil position:AVCaptureDevicePositionUnspecified].devices;
    printf("discovery count=%lu ms=%.1f\n", (unsigned long)devices.count, now() - start);
    for (AVCaptureDevice *device in devices) printf("device %s\n", device.deviceType.UTF8String);
    puts("begin category");
    start = now();
    NSError *error = nil;
    BOOL ok = [session setCategory:AVAudioSessionCategoryPlayAndRecord error:&error];
    printf("category ok=%d error=%ld is=%s ms=%.1f\n", ok, (long)error.code, session.category.UTF8String, now() - start);
    start = now();
    error = nil;
    ok = [session setActive:YES error:&error];
    printf("active ok=%d error=%ld ms=%.1f\n", ok, (long)error.code, now() - start);
    puts("begin engine");
    start = now();
    AVAudioEngine *engine = [AVAudioEngine new];
    AVAudioFormat *format = [engine.inputNode inputFormatForBus:0];
    printf("engine channels=%u rate=%.0f ms=%.1f\n", (unsigned)format.channelCount, format.sampleRate, now() - start);
    input();
    if (getenv("CAPTURE_HOLD")) { // until its window is closed
        NSURL *place = [[NSURL fileURLWithPath:NSTemporaryDirectory()] URLByAppendingPathComponent:@"held.caf"];
        static AVAudioRecorder *held;
        held = [[AVAudioRecorder alloc] initWithURL:place settings:@{AVFormatIDKey: @(kAudioFormatLinearPCM),
            AVSampleRateKey: @48000, AVNumberOfChannelsKey: @1} error:&error];
        printf("holding %d\n", [held record]);
        return;
    }
    recorder();
    ok = [session setCategory:AVAudioSessionCategoryPlayback error:&error] && [session setActive:NO error:&error];
    printf("playback ok=%d is=%s\n", ok, session.category.UTF8String);
    for (start = now(); now() - start < 1500;) pump(); // whatever still records is to be seen by now
    puts("capture done");
    exit(0);
}

@interface ProbeDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation ProbeDelegate
- (void)applicationDidEnterBackground:(UIApplication *)application {
    if (getenv("CAPTURE_DUPLEX")) puts("events background");
}

- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    self.window.rootViewController.view.backgroundColor = UIColor.systemTealColor;
    [self.window makeKeyAndVisible];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{ probe(); });
    return YES;
}
@end

int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, @"ProbeDelegate"); }
}
