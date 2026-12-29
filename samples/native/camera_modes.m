// Run each movie in its own process so a recorder failure cannot hide the device survey.
#import <UIKit/UIKit.h>
#import <AVFoundation/AVFoundation.h>

@interface Modes : UIResponder <UIApplicationDelegate, AVCaptureVideoDataOutputSampleBufferDelegate,
                                 AVCaptureFileOutputRecordingDelegate>
@property(nonatomic, strong) UIWindow *window;
@property(nonatomic, strong) AVCaptureSession *session;
@property(nonatomic, strong) dispatch_semaphore_t ready;
@property(nonatomic, strong) dispatch_queue_t frames;
@end

@implementation Modes
static BOOL checkPixels(CVPixelBufferRef p, AVCaptureConnection *c) {
    const int w = 1280, h = 720;
    const int orientation = c.videoOrientation;
    const BOOL mirror = c.videoMirrored, portrait = orientation <= 2;
    if (CVPixelBufferGetPixelFormatType(p) != 'BGRA' || CVPixelBufferGetWidth(p) != (portrait ? h : w) ||
        CVPixelBufferGetHeight(p) != (portrait ? w : h) || CVPixelBufferLockBaseAddress(p, kCVPixelBufferLock_ReadOnly))
        return NO;
    const uint8_t *base = CVPixelBufferGetBaseAddress(p);
    size_t stride = CVPixelBufferGetBytesPerRow(p);
    const uint8_t *(^pixel)(int, int) = ^const uint8_t *(int x, int y) {
        int u = x, v = y;
        if (orientation == AVCaptureVideoOrientationPortrait) { u = h-1-y; v = x; }
        if (orientation == AVCaptureVideoOrientationPortraitUpsideDown) { u = y; v = w-1-x; }
        if (orientation == AVCaptureVideoOrientationLandscapeLeft) { u = w-1-x; v = h-1-y; }
        if (mirror) u = (portrait ? h : w)-1-u;
        return base + v*stride + 4*u;
    };
    const int digits[] = {075557, 026227, 071747, 071717, 055711, 074717, 074757, 071111, 075757, 075717};
    int64_t n = 0;
    for (int i = 0; i < 10; i++) {
        int shape = 0;
        for (int y = 0; y < 5; y++)
            for (int x = 0; x < 3; x++)
                shape = 2*shape + (pixel(398+48*i+12*x, 516+12*y)[0] > 128);
        int d = 0;
        while (d < 10 && digits[d] != shape) ++d;
        if (d == 10) { n = -1; break; }
        n = n*10 + d;
    }
    int matches = 0;
    const int masks[] = {1, 4, 2};
    for (int bar = 0; n >= 0 && bar < 8; bar++) {
        for (int j = 1; j <= 3; j++) {
            int x = (bar*160 + j*40 + w - 2*(n%640)) % w;
            for (int y = 20; y <= 100; y += 40) {
                const uint8_t *b = pixel(x, y);
                BOOL ok = b[3] == 255;
                for (int k = 0; k < 3; k++) ok &= abs(b[k] - ((7-bar)&masks[k] ? 255 : 0)) <= 12;
                matches += ok;
            }
        }
    }
    CVPixelBufferUnlockBaseAddress(p, kCVPixelBufferLock_ReadOnly);
    printf("camera BGRA frame=%lld matches=%d/72\n", n, matches);
    return matches == 72;
}

static void survey(AVCaptureSession *session, AVCaptureDevice *d) {
    printf("camera position=%ld default=%s formats=%lu\n", (long)d.position, session.sessionPreset.UTF8String,
           (unsigned long)d.formats.count);
    for (NSString *preset in @[AVCaptureSessionPresetPhoto, AVCaptureSessionPresetHigh, AVCaptureSessionPresetMedium,
            AVCaptureSessionPresetLow, AVCaptureSessionPreset1280x720, AVCaptureSessionPreset1920x1080,
            AVCaptureSessionPresetInputPriority])
        printf("camera preset %s=%d\n", preset.UTF8String, [session canSetSessionPreset:preset]);
    NSString *old = session.sessionPreset;
    @try {
        session.sessionPreset = AVCaptureSessionPresetPhoto;
        printf("camera set Photo -> %s\n", session.sessionPreset.UTF8String);
    } @catch (NSException *e) { printf("camera Photo exception %s\n", e.reason.UTF8String); }
    session.sessionPreset = old;
    printf("camera zoom=%.2f range=%.2f..%.2f max=%.2f torch=%d\n", d.videoZoomFactor,
           d.minAvailableVideoZoomFactor, d.maxAvailableVideoZoomFactor, d.activeFormat.videoMaxZoomFactor, d.hasTorch);
    for (int i = 0; i <= 2; ++i)
        printf("camera mode=%d focus=%d exposure=%d torch=%d\n", i, [d isFocusModeSupported:i],
               [d isExposureModeSupported:i], [d isTorchModeSupported:i]);
    printf("camera exposure custom=%d\n", [d isExposureModeSupported:AVCaptureExposureModeCustom]);
    if (![d lockForConfiguration:nil]) exit(3);
    AVCaptureDeviceFormat *active = d.activeFormat;
    for (AVCaptureDeviceFormat *f in d.formats) {
        CMVideoDimensions size = CMVideoFormatDescriptionGetDimensions(f.formatDescription);
        printf("camera format=%dx%d pixel=%08x active=%d rates=%s\n", size.width, size.height,
               CMFormatDescriptionGetMediaSubType(f.formatDescription), f == active,
               f.videoSupportedFrameRateRanges.description.UTF8String);
        @try {
            d.activeFormat = f;
            printf("camera selected=%d preset=%s\n", d.activeFormat == f, session.sessionPreset.UTF8String);
            for (NSNumber *rate in @[@15, @30]) {
                @try {
                    d.activeVideoMinFrameDuration = CMTimeMake(1, rate.intValue);
                    printf("camera request=%d min=%.6f\n", rate.intValue, CMTimeGetSeconds(d.activeVideoMinFrameDuration));
                } @catch (NSException *e) { printf("camera rate=%d exception %s\n", rate.intValue, e.reason.UTF8String); }
            }
        } @catch (NSException *e) { printf("camera format exception %s\n", e.reason.UTF8String); }
    }
    d.activeFormat = active;
    [d unlockForConfiguration];
    session.sessionPreset = old;
}

- (void)captureOutput:(AVCaptureOutput *)output didOutputSampleBuffer:(CMSampleBufferRef)sample
       fromConnection:(AVCaptureConnection *)connection {
    if (!_ready) return;
    CVPixelBufferRef p = CMSampleBufferGetImageBuffer(sample);
    if (CASE == 3) {
        BOOL hd = [_session.sessionPreset isEqual:AVCaptureSessionPreset1280x720];
        if (CVPixelBufferGetWidth(p) != (hd ? 1280 : 640) || CVPixelBufferGetHeight(p) != (hd ? 720 : 480) ||
            CVPixelBufferGetPixelFormatType(p) != '420v') exit(12);
    }
    printf("camera frame=%08x %zux%zu orientation=%ld mirrored=%d\n", CVPixelBufferGetPixelFormatType(p),
           CVPixelBufferGetWidth(p), CVPixelBufferGetHeight(p), (long)connection.videoOrientation, connection.videoMirrored);
    if (CASE == 6 && !checkPixels(p, connection)) exit(16);
    dispatch_semaphore_signal(_ready);
    _ready = nil;
}

- (void)probe:(OSType)type orientation:(AVCaptureVideoOrientation)orientation mirror:(BOOL)mirror {
    AVCaptureVideoDataOutput *o = [AVCaptureVideoDataOutput new];
    if (![_session canAddOutput:o]) exit(4);
    [_session addOutput:o];
    AVCaptureConnection *c = [o connectionWithMediaType:AVMediaTypeVideo];
    printf("camera request=%08x available=%d rotation=%d mirror=%d\n", type,
           [o.availableVideoCVPixelFormatTypes containsObject:@(type)], c.isVideoOrientationSupported, c.isVideoMirroringSupported);
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    @try {
        o.videoSettings = @{(id)kCVPixelBufferPixelFormatTypeKey: @(type)};
        c.videoOrientation = orientation;
        c.automaticallyAdjustsVideoMirroring = NO;
        c.videoMirrored = mirror;
        if (CASE == 6 && (c.videoOrientation != orientation || c.videoMirrored != mirror)) exit(17);
        _ready = done;
        [o setSampleBufferDelegate:self queue:_frames];
        [_session startRunning];
        if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 4*NSEC_PER_SEC))) {
            printf("camera no sample running=%d\n", _session.running);
            if (CASE == 3 || CASE == 6) exit(13);
        }
    } @catch (NSException *e) {
        printf("camera data exception %s\n", e.reason.UTF8String);
        if (CASE == 3 || CASE == 6) exit(14);
    }
    [_session stopRunning];
    [o setSampleBufferDelegate:nil queue:NULL];
    dispatch_sync(_frames, ^{ self.ready = nil; });
    [_session removeOutput:o];
}

- (void)captureOutput:(AVCaptureFileOutput *)output didStartRecordingToOutputFileAtURL:(NSURL *)url
      fromConnections:(NSArray *)connections {
    printf("camera movie started\n");
}

- (void)captureOutput:(AVCaptureFileOutput *)output didFinishRecordingToOutputFileAtURL:(NSURL *)url
      fromConnections:(NSArray *)connections error:(NSError *)error {
    printf("camera movie finish=%s\n", error.description.UTF8String ?: "OK");
    AVAsset *asset = [AVURLAsset URLAssetWithURL:url options:nil];
    double seconds = CMTimeGetSeconds(asset.duration);
    printf("camera asset duration=%.4f\n", seconds);
    BOOL ok = (!error || [error.userInfo[AVErrorRecordingSuccessfullyFinishedKey] boolValue]) &&
              seconds >= 1.9 && seconds <= 2.2;
    for (NSString *media in @[AVMediaTypeVideo, AVMediaTypeAudio]) {
        NSArray *tracks = [asset tracksWithMediaType:media];
        BOOL video = [media isEqual:AVMediaTypeVideo];
        printf("camera %s tracks=%lu\n", media.UTF8String, (unsigned long)tracks.count);
        ok &= tracks.count == (video || CASE == 2);
        for (AVAssetTrack *track in tracks) {
            NSError *err = nil;
            AVAssetReader *reader = [AVAssetReader assetReaderWithAsset:asset error:&err];
            NSDictionary *pcm = @{AVFormatIDKey:@(kAudioFormatLinearPCM), AVLinearPCMBitDepthKey:@16,
                                  AVLinearPCMIsFloatKey:@NO, AVLinearPCMIsBigEndianKey:@NO,
                                  AVLinearPCMIsNonInterleaved:@NO};
            AVAssetReaderTrackOutput *samples = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track
                                                                                         outputSettings:video ? nil : pcm];
            if (![reader canAddOutput:samples]) exit(8);
            [reader addOutput:samples];
            if (![reader startReading]) exit(9);
            long count = 0;
            NSMutableArray<NSNumber *> *timestamps = [NSMutableArray array];
            long crossings = 0, first = 0, last = 0, pos = 0, windows = 0, matched = 0;
            double sum = 0;
            double rate = 0;
            BOOL low = NO;
            CMSampleBufferRef b;
            while ((b = [samples copyNextSampleBuffer])) {
                if (video) {
                    for (CMItemCount i = 0; i < CMSampleBufferGetNumSamples(b); ++i) {
                        CMSampleTimingInfo info;
                        if (CMSampleBufferGetSampleTimingInfo(b, i, &info)) exit(22);
                        double t = CMTimeGetSeconds(info.presentationTimeStamp);
                        if (!isfinite(t)) exit(23);
                        [timestamps addObject:@(t)];
                    }
                } else {
                    const AudioStreamBasicDescription *format =
                        CMAudioFormatDescriptionGetStreamBasicDescription(CMSampleBufferGetFormatDescription(b));
                    CMBlockBufferRef data = CMSampleBufferGetDataBuffer(b);
                    if (!data || !format || !format->mChannelsPerFrame || format->mBitsPerChannel != 16 ||
                        (rate && rate != format->mSampleRate)) exit(19);
                    rate = format->mSampleRate;
                    size_t bytes = CMBlockBufferGetDataLength(data);
                    if (bytes != 2 * format->mChannelsPerFrame * CMSampleBufferGetNumSamples(b)) exit(20);
                    NSMutableData *copy = [NSMutableData dataWithLength:bytes];
                    if (CMBlockBufferCopyDataBytes(data, 0, bytes, copy.mutableBytes)) exit(21);
                    const int16_t *ch = copy.bytes;
                    for (size_t i = 0; i < bytes/2; i += format->mChannelsPerFrame) {
                        if (ch[i] < -128) low = YES;
                        if (low && ch[i] > 128) {
                            if (!crossings++) first = pos;
                            last = pos;
                            low = NO;
                        }
                        // Measure complete cycles in each 100 ms window. Include
                        // silent windows in the coverage check, even at startup.
                        if (++pos >= rate/10) {
                            double hz = crossings > 1 ? rate*(crossings-1)/(last-first) : 0;
                            if (fabs(hz-1000) <= 10 && crossings >= 90) {
                                sum += hz;
                                ++matched;
                            }
                            ++windows;
                            crossings = pos = 0;
                        }
                    }
                }
                count += CMSampleBufferGetNumSamples(b);
                CFRelease(b);
            }
            printf("camera %s samples=%ld status=%ld\n", media.UTF8String, count, (long)reader.status);
            ok &= reader.status == AVAssetReaderStatusCompleted && count > 0;
            if (video) {
                // Compressed samples can arrive in decode order. Verify
                // every presentation interval, including the last frame.
                [timestamps sortUsingSelector:@selector(compare:)];
                double duration = CMTimeGetSeconds(track.timeRange.duration);
                double worst = 0;
                for (NSUInteger i = 1; i < timestamps.count; ++i)
                    worst = fmax(worst, fabs((timestamps[i].doubleValue - timestamps[i-1].doubleValue)*30 - 1));
                printf("camera video duration=%.4f frames=%ld maxIntervalError=%.4f\n", duration, count, worst);
                // Audio and video have independent start/end boundaries.
                // The muxer can include one extra frame at the two-second limit.
                ok &= fabs(seconds-2) <= 1.0/30 && fabs(duration*30-count) < 1 &&
                      worst < 0.1 && (count == 60 || (CASE == 2 && count == 61 && duration > 2));
            } else {
                printf("camera tone rate=%.0f hz=%.2f matched=%ld/%ld\n", rate, matched ? sum/matched : 0, matched, windows);
                ok &= rate > 0 && fabs(count/rate-2) < 0.1 && matched >= 16;
            }
        }
    }
    puts("camera done");
    exit(ok ? 0 : 10);
}

- (void)run {
    self.session = [AVCaptureSession new];
    self.frames = dispatch_queue_create("probe", DISPATCH_QUEUE_SERIAL);
    [NSNotificationCenter.defaultCenter addObserverForName:AVCaptureSessionRuntimeErrorNotification object:_session
        queue:nil usingBlock:^(NSNotification *note) { printf("camera runtime %s\n", note.userInfo.description.UTF8String); }];
    for (int pass = 0; pass < (CASE ? 1 : 3); ++pass) {
        AVCaptureDevice *d = [AVCaptureDevice defaultDeviceWithDeviceType:AVCaptureDeviceTypeBuiltInWideAngleCamera
            mediaType:AVMediaTypeVideo position:pass == 1 ? AVCaptureDevicePositionFront : AVCaptureDevicePositionBack];
        NSError *error = nil;
        AVCaptureDeviceInput *input = [AVCaptureDeviceInput deviceInputWithDevice:d error:&error];
        if (!input || ![_session canAddInput:input]) exit(2);
        [_session addInput:input];
        printf("camera pass=%d position=%ld\n", pass, (long)d.position);
        if (CASE == 6) {
            _session.sessionPreset = AVCaptureSessionPreset1280x720;
            for (int o = 1; o <= 4; o++)
                for (int m = 0; m <= 1; m++) [self probe:'BGRA' orientation:o mirror:m];
            break;
        }
        if (CASE == 3) {
            for (NSString *preset in @[AVCaptureSessionPreset640x480, AVCaptureSessionPreset1280x720, AVCaptureSessionPreset640x480]) {
                printf("camera preset %s supported=%d formats=%lu\n", preset.UTF8String, [_session canSetSessionPreset:preset],
                       (unsigned long)d.formats.count);
                if (![_session canSetSessionPreset:preset]) exit(15);
                _session.sessionPreset = preset;
                [self probe:'420v' orientation:AVCaptureVideoOrientationLandscapeRight mirror:NO];
            }
            break;
        }
        if (CASE) {
            if (CASE == 2) {
                AVAudioSession *a = AVAudioSession.sharedInstance;
                _session.automaticallyConfiguresApplicationAudioSession = NO;
                if (![a setCategory:AVAudioSessionCategoryRecord mode:AVAudioSessionModeDefault options:0 error:&error] ||
                    ![a setActive:YES error:&error]) {
                    printf("camera audio session %s\n", error.description.UTF8String);
                    exit(18);
                }
                printf("camera route inputs=%lu rate=%.0f channels=%ld\n", (unsigned long)a.currentRoute.inputs.count,
                       a.sampleRate, (long)a.inputNumberOfChannels);
                AVCaptureDevice *mic = [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeAudio];
                AVCaptureDeviceInput *audio = [AVCaptureDeviceInput deviceInputWithDevice:mic error:&error];
                printf("camera mic=%d input=%d %s\n", !!mic, !!audio, error.description.UTF8String ?: "");
                if (!audio || ![_session canAddInput:audio]) exit(5);
                [_session addInput:audio];
            }
            AVCaptureMovieFileOutput *movie = [AVCaptureMovieFileOutput new];
            if (![_session canAddOutput:movie]) exit(6);
            [_session addOutput:movie];
            movie.maxRecordedDuration = CMTimeMake(2, 1);
            [_session startRunning];
            printf("camera movie running=%d video=%d audio=%d\n", _session.running,
                   !![movie connectionWithMediaType:AVMediaTypeVideo], !![movie connectionWithMediaType:AVMediaTypeAudio]);
            NSURL *url = [NSURL fileURLWithPath:[NSTemporaryDirectory() stringByAppendingPathComponent:@"capture.mov"]];
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{
                printf("camera active video=%d audio=%d\n", [movie connectionWithMediaType:AVMediaTypeVideo].active,
                       [movie connectionWithMediaType:AVMediaTypeAudio].active);
                [movie startRecordingToOutputFileURL:url recordingDelegate:self];
            });
            return;
        }
        if (pass < 2) survey(_session, d);
        [self probe:'420v' orientation:AVCaptureVideoOrientationLandscapeRight mirror:NO];
        if (!pass) {
            [self probe:'420f' orientation:AVCaptureVideoOrientationLandscapeLeft mirror:NO];
            [self probe:'BGRA' orientation:AVCaptureVideoOrientationPortrait mirror:YES];
            [self probe:'420v' orientation:AVCaptureVideoOrientationPortraitUpsideDown mirror:YES];
        }
        [_session removeInput:input];
    }
    puts("camera done");
    exit(0);
}

- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    [self.window makeKeyAndVisible];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        [AVCaptureDevice requestAccessForMediaType:AVMediaTypeVideo completionHandler:^(BOOL granted) {
            if (!granted) exit(1);
            void (^go)(BOOL) = ^(BOOL allowed) {
                if (!allowed) exit(7);
                dispatch_async(dispatch_get_global_queue(0, 0), ^{ [self run]; });
            };
            if (CASE == 2) [AVCaptureDevice requestAccessForMediaType:AVMediaTypeAudio completionHandler:go];
            else go(YES);
        }];
    });
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 40*NSEC_PER_SEC), dispatch_get_main_queue(), ^{ exit(11); });
    return YES;
}
@end

int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, @"Modes"); }
}
