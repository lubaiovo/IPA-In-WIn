// Probe the actual 21D61 APIs in one app. Keep playback separate from
// capability queries: a VT hardware answer says nothing about software.
#import <AVFoundation/AVFoundation.h>
#import <VideoToolbox/VideoToolbox.h>
#import <UIKit/UIKit.h>
#import <WebKit/WebKit.h>
#include <stdatomic.h>
#include <stdio.h>

@interface Probe : UIResponder <UIApplicationDelegate, WKScriptMessageHandler>
@property(nonatomic, strong) UIWindow *window;
@property(nonatomic, strong) AVPlayer *player;
@property(nonatomic, strong) AVPlayerLayer *layer;
@property(nonatomic, strong) AVSampleBufferDisplayLayer *display;
@property(nonatomic, strong) AVAssetReader *reader;
@property(nonatomic, strong) AVAssetReaderTrackOutput *track;
@end

typedef struct { atomic_int count, bad; } Results;
static void decoded(void *context, void *key, OSStatus status, VTDecodeInfoFlags flags,
                    CVImageBufferRef image, CMTime pts, CMTime duration) {
    Results *r = context;
    if (status || !image) { atomic_fetch_add(&r->bad, 1); return; }
    size_t w = CVPixelBufferGetWidth(image), h = CVPixelBufferGetHeight(image);
    OSType fmt = CVPixelBufferGetPixelFormatType(image);
    if (!atomic_fetch_add(&r->count, 1)) printf("output %zux%zu %08x\n", w, h, fmt);
    if (key && (fmt == '420v' || fmt == '420f')) {
        CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
        const uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(image, 0);
        size_t row = CVPixelBufferGetBytesPerRowOfPlane(image, 0);
        if (!y || y[(h/2)*row + w/2] != 16 + ((uintptr_t)key - 1) % 220) atomic_fetch_add(&r->bad, 1);
        CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
    }
}

static void readTrack(NSURL *url) {
    AVURLAsset *asset = [AVURLAsset assetWithURL:url];
    AVAssetTrack *track = [asset tracksWithMediaType:AVMediaTypeVideo].firstObject;
    BOOL audio = !track;
    if (audio) track = [asset tracksWithMediaType:AVMediaTypeAudio].firstObject;
    printf("read %s playable=%d\n", url.lastPathComponent.UTF8String, asset.playable);
    if (!track) { puts("no track"); return; }
    AVAssetReader *reader = [AVAssetReader assetReaderWithAsset:asset error:NULL];
    AVAssetReaderTrackOutput *output = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track
        outputSettings:audio ? @{AVFormatIDKey:@(kAudioFormatLinearPCM)} : nil];
    [reader addOutput:output];
    if (![reader startReading]) { printf("reader failed %ld\n", (long)reader.error.code); return; }
    Results r = {0};
    VTDecompressionOutputCallbackRecord cb = {decoded, &r};
    VTDecompressionSessionRef session = NULL;
    OSStatus err = 0;
    int n = 0;
    BOOL markers = [url.lastPathComponent hasPrefix:@"avc-"];
    CMSampleBufferRef sample;
    while (!err && (sample = [output copyNextSampleBuffer])) {
        // AVAssetReader also emits empty timeline markers.
        if (!CMSampleBufferGetNumSamples(sample)) { CFRelease(sample); continue; }
        if (audio) n += (int)CMSampleBufferGetNumSamples(sample);
        else {
            if (!session) {
                CMFormatDescriptionRef fmt = CMSampleBufferGetFormatDescription(sample);
                NSDictionary *attrs = @{(__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey:@{}};
                err = VTDecompressionSessionCreate(NULL, fmt, NULL, (__bridge CFDictionaryRef)attrs, &cb, &session);
                printf("create %08x samples=%ld bytes=%zu err=%d\n", (unsigned)CMFormatDescriptionGetMediaSubType(fmt),
                       (long)CMSampleBufferGetNumSamples(sample), CMSampleBufferGetTotalSampleSize(sample), err);
            }
            if ([url.lastPathComponent hasPrefix:@"config-"]) { CFRelease(sample); break; }
            ++n;
            VTDecodeInfoFlags info = 0;
            if (!err) err = VTDecompressionSessionDecodeFrame(session, sample, 0, markers ? (void *)(uintptr_t)n : NULL, &info);
        }
        CFRelease(sample);
    }
    if (session) {
        OSStatus end = VTDecompressionSessionFinishDelayedFrames(session);
        if (!err) err = end;
        VTDecompressionSessionWaitForAsynchronousFrames(session);
        VTDecompressionSessionInvalidate(session);
        CFRelease(session);
    }
    printf("result %s input=%d images=%d bad=%d status=%d reader=%ld error=%ld\n", url.lastPathComponent.UTF8String,
           n, atomic_load(&r.count), atomic_load(&r.bad), err, (long)reader.status, (long)reader.error.code);
}

@implementation Probe
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    setbuf(stdout, NULL);
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *vc = [UIViewController new];
    self.window.rootViewController = vc;
    [self.window makeKeyAndVisible];
    NSDictionary *env = NSProcessInfo.processInfo.environment;
    NSString *mode = env[@"CODEC_MODE"];
    NSURL *root = NSBundle.mainBundle.bundleURL;
    if ([mode isEqualToString:@"encode"]) {
        // Ask the stock AudioToolbox encoders for real SBR/PS payloads.
        for (NSNumber *fmt in @[@(kAudioFormatMPEG4AAC_HE_V2), @(kAudioFormatMPEG4AAC_HE)]) @autoreleasepool {
            NSString *path = [NSTemporaryDirectory() stringByAppendingPathComponent:
                [NSString stringWithFormat:@"tone-%@.m4a", fmt]];
            NSURL *url = [NSURL fileURLWithPath:path];
            NSError *error = nil;
            NSDictionary *settings = @{AVFormatIDKey:fmt, AVSampleRateKey:@48000, AVNumberOfChannelsKey:@2,
                                       AVEncoderBitRateKey:@32000};
            AVAudioFile *file = [[AVAudioFile alloc] initForWriting:url settings:settings error:&error];
            if (file) {
                AVAudioPCMBuffer *pcm = [[AVAudioPCMBuffer alloc] initWithPCMFormat:file.processingFormat frameCapacity:48000];
                pcm.frameLength = 48000;
                for (int i = 0; i < 48000; ++i)
                    for (int c = 0; c < 2; ++c)
                        pcm.floatChannelData[c][i] = 0.25 * sin(2*M_PI*(330+110*c)*i/48000);
                [file writeFromBuffer:pcm error:&error];
                file = nil;
            }
            printf("encoder %08x error=%ld\n", fmt.unsignedIntValue, (long)error.code);
            if (!error) readTrack(url);
        }
        exit(0);
    }
    if ([mode isEqualToString:@"display"]) {
        NSURL *url = [root URLByAppendingPathComponent:env[@"CODEC_PATH"]];
        AVAsset *asset = [AVURLAsset assetWithURL:url];
        AVAssetTrack *track = [asset tracksWithMediaType:AVMediaTypeVideo].firstObject;
        if (!track) exit(2);
        self.reader = [AVAssetReader assetReaderWithAsset:asset error:NULL];
        self.track = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track outputSettings:nil];
        [self.reader addOutput:self.track];
        if (![self.reader startReading]) exit(3);
        self.display = [AVSampleBufferDisplayLayer layer];
        self.display.frame = vc.view.bounds;
        [vc.view.layer addSublayer:self.display];
        CMTimebaseRef clock = NULL;
        CMTimebaseCreateWithSourceClock(NULL, CMClockGetHostTimeClock(), &clock);
        CMTimebaseSetTime(clock, CMTimeMake(-1, 2));
        CMTimebaseSetRate(clock, 1);
        self.display.controlTimebase = clock;
        CFRelease(clock);
        __block int sent = 0;
        __block BOOL eof = NO;
        [NSTimer scheduledTimerWithTimeInterval:1.0/120 repeats:YES block:^(NSTimer *timer) {
            while (!eof && self.display.readyForMoreMediaData && self.display.status != AVQueuedSampleBufferRenderingStatusFailed) {
                CMSampleBufferRef sample = [self.track copyNextSampleBuffer];
                if (!sample) { eof = YES; break; }
                if (!CMSampleBufferGetNumSamples(sample)) { CFRelease(sample); continue; }
                [self.display enqueueSampleBuffer:sample];
                CFRelease(sample);
                ++sent;
            }
            double pos = CMTimeGetSeconds(CMTimebaseGetTime(self.display.controlTimebase));
            if (self.display.status == AVQueuedSampleBufferRenderingStatusFailed || pos >= CMTimeGetSeconds(track.timeRange.duration)+0.1) {
                printf("display status=%ld error=%ld sent=%d eof=%d reader=%ld\n", (long)self.display.status,
                       (long)self.display.error.code, sent, eof, (long)self.reader.status);
                exit(self.display.status != AVQueuedSampleBufferRenderingStatusRendering || !eof);
            }
        }];
        return YES;
    }
    if ([mode isEqualToString:@"read"]) {
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            for (NSString *name in [env[@"CODEC_PATH"] componentsSeparatedByString:@","])
                @autoreleasepool { readTrack([root URLByAppendingPathComponent:name]); }
            exit(0);
        });
        return YES;
    }
    if ([mode isEqualToString:@"play"]) {
        NSString *path = env[@"CODEC_PATH"];
        NSURL *url = [path hasPrefix:@"http://127.0.0.1:"] ? [NSURL URLWithString:path] : [root URLByAppendingPathComponent:path];
        self.player = [AVPlayer playerWithURL:url];
        self.layer = [AVPlayerLayer playerLayerWithPlayer:self.player];
        self.layer.frame = vc.view.bounds;
        [vc.view.layer addSublayer:self.layer];
        // Audio priming and trailing trim may leave the last rendered
        // timestamp short of the container duration.
        __block BOOL ended = NO;
        [[NSNotificationCenter defaultCenter] addObserverForName:AVPlayerItemDidPlayToEndTimeNotification
            object:self.player.currentItem queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *note) {
                ended = YES;
            }];
        CFTimeInterval deadline = CACurrentMediaTime() + [env[@"CODEC_SECONDS"] doubleValue] + 10;
        [self.player play];
        [NSTimer scheduledTimerWithTimeInterval:0.1 repeats:YES block:^(NSTimer *timer) {
            AVPlayerItem *item = self.player.currentItem;
            double t = CMTimeGetSeconds(item.currentTime);
            double duration = CMTimeGetSeconds(item.duration);
            double end = isfinite(duration) && duration > 0 ? duration : [env[@"CODEC_SECONDS"] doubleValue];
            if (ended || item.status == AVPlayerItemStatusFailed || t >= end - 0.01 || CACurrentMediaTime() >= deadline) {
                printf("player status=%ld error=%ld time=%.3f ready=%d size=%.0fx%.0f ended=%d duration=%.3f\n", (long)item.status,
                       (long)item.error.code, t, self.layer.readyForDisplay, item.presentationSize.width, item.presentationSize.height,
                       ended, duration);
                [timer invalidate];
                exit(item.status != AVPlayerItemStatusReadyToPlay || !(ended || t >= end - 0.01));
            }
        }];
        return YES;
    }
    NSArray *rows = [NSArray arrayWithContentsOfURL:[root URLByAppendingPathComponent:@"matrix.plist"]];
    if ([mode isEqualToString:@"caps"]) {
        for (NSArray *row in rows) {
            NSString *mime = row[1];
            int hw = [row[2] intValue] ? VTIsHardwareDecodeSupported([row[2] unsignedIntValue]) : -1;
            printf("caps %s hw=%d mime=%d\n", [row[0] UTF8String], hw, [AVURLAsset isPlayableExtendedMIMEType:mime]);
        }
        exit(0);
    }
    WKWebViewConfiguration *config = [WKWebViewConfiguration new];
    config.allowsInlineMediaPlayback = YES;
    config.mediaTypesRequiringUserActionForPlayback = WKAudiovisualMediaTypeNone;
    [config.userContentController addScriptMessageHandler:self name:@"result"];
    WKWebView *web = [[WKWebView alloc] initWithFrame:vc.view.bounds configuration:config];
    [vc.view addSubview:web];
    [web loadFileURL:[root URLByAppendingPathComponent:env[@"CODEC_PATH"]] allowingReadAccessToURL:root];
    return YES;
}
- (void)userContentController:(WKUserContentController *)controller didReceiveScriptMessage:(WKScriptMessage *)message {
    printf("web %s\n", [message.body UTF8String]);
    if ([message.body isEqual:@"done"]) exit(0);
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(Probe.class)); }
}
