// Pictures that an App puts into AVSampleBufferDisplayLayer itself, as live players and picture in picture do: BGRA and
// 420v pixel buffers, and the compressed samples of a movie. The queue of such a layer is in mediaplaybackd (FigVideoQueue),
// and the layer shows it through a CALayerHost. MOVIE_PATH names the movie, or a file in the App.
//   0 s  three layers, each with a black background, and a low one between the first two whose timebase stands
//        still at 0 and whose pictures are marked to be shown immediately; one more between the last two has no size yet
//   1 s  that one gets its size, long after its first picture
//   4 s  the first one gets a quarter of its size, the second one is flushed with its picture, the third one plays on
//   8 s  the first one is taken out and put back
#import <AVFoundation/AVFoundation.h>
#import <CoreVideo/CoreVideo.h>
#import <UIKit/UIKit.h>

@interface Page : UIViewController {
    AVSampleBufferDisplayLayer *_layers[3], *_immediate, *_late;
    AVAssetReader *_reader;
    AVAssetReaderTrackOutput *_track;
    CFTimeInterval _start;
    CMTime _shift, _length; // of this pass of the movie; of the movie
    unsigned _frames[3];
}
@end

static CVPixelBufferRef picture(OSType format, unsigned number) {
    enum { Width = 320, Height = 180 };
    CVPixelBufferRef buffer = NULL;
    CVPixelBufferCreate(NULL, Width, Height, format, (__bridge CFDictionaryRef)@{(__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey: @{}}, &buffer);
    CVPixelBufferLockBaseAddress(buffer, 0);
    const unsigned bar = number * 4 % Width; // a white bar moves over red (BGRA) or blue (420v)
    if (format == kCVPixelFormatType_32BGRA) {
        uint8_t *base = CVPixelBufferGetBaseAddress(buffer);
        const size_t row = CVPixelBufferGetBytesPerRow(buffer);
        for (unsigned y = 0; y < Height; ++y)
            for (unsigned x = 0; x < Width; ++x)
                ((uint32_t *)(base + y * row))[x] = x - bar < 16 ? 0xffffffff : 0xffe00000;
    } else {
        for (unsigned plane = 0; plane < 2; ++plane) {
            uint8_t *base = CVPixelBufferGetBaseAddressOfPlane(buffer, plane);
            const size_t row = CVPixelBufferGetBytesPerRowOfPlane(buffer, plane);
            for (unsigned y = 0; y < Height >> plane; ++y)
                for (unsigned x = 0; x < Width; ++x) {
                    const BOOL white = (plane ? x & ~1u : x) - bar < 16;
                    base[y * row + x] = plane ? (white ? 128 : x & 1 ? 118 : 240) : (white ? 235 : 32);
                }
        }
    }
    CVPixelBufferUnlockBaseAddress(buffer, 0);
    return buffer;
}

@implementation Page
- (void)viewDidLoad {
    [super viewDidLoad];
    self.view.backgroundColor = UIColor.grayColor;
    for (unsigned i = 0; i < 3; ++i) {
        AVSampleBufferDisplayLayer *layer = _layers[i] = [AVSampleBufferDisplayLayer layer];
        layer.frame = CGRectMake(35, 80 + 240 * i, 320, 180);
        layer.backgroundColor = UIColor.blackColor.CGColor;
        layer.videoGravity = AVLayerVideoGravityResizeAspect;
        CMTimebaseRef timebase = NULL;
        CMTimebaseCreateWithSourceClock(NULL, CMClockGetHostTimeClock(), &timebase);
        CMTimebaseSetTime(timebase, kCMTimeZero);
        CMTimebaseSetRate(timebase, 1);
        layer.controlTimebase = timebase;
        CFRelease(timebase);
        [self.view.layer addSublayer:layer];
    }
    _immediate = [AVSampleBufferDisplayLayer layer];
    _immediate.frame = CGRectMake(35, 275, 320, 30);
    _immediate.backgroundColor = UIColor.blackColor.CGColor;
    _immediate.videoGravity = AVLayerVideoGravityResize;
    CMTimebaseRef still = NULL;
    CMTimebaseCreateWithSourceClock(NULL, CMClockGetHostTimeClock(), &still);
    CMTimebaseSetTime(still, kCMTimeZero);
    _immediate.controlTimebase = still;
    CFRelease(still);
    [self.view.layer addSublayer:_immediate];
    _late = [AVSampleBufferDisplayLayer layer];
    _late.backgroundColor = UIColor.blackColor.CGColor;
    _late.videoGravity = AVLayerVideoGravityResize;
    _late.controlTimebase = _layers[0].controlTimebase;
    [self.view.layer addSublayer:_late];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{ self->_late.frame = CGRectMake(35, 515, 320, 30); });
    _start = CACurrentMediaTime();
    [self openMovie];
    [NSTimer scheduledTimerWithTimeInterval:1.0 / 30 target:self selector:@selector(tick) userInfo:nil repeats:YES];
    for (NSNumber *second in @[@4, @8, @11])
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, second.intValue * NSEC_PER_SEC), dispatch_get_main_queue(), ^{ [self step:second.intValue]; });
}

- (void)openMovie {
    NSString *path = NSProcessInfo.processInfo.environment[@"MOVIE_PATH"];
    if (!path.isAbsolutePath) path = [NSBundle.mainBundle.bundlePath stringByAppendingPathComponent:path];
    AVURLAsset *asset = [AVURLAsset assetWithURL:[NSURL fileURLWithPath:path]];
    AVAssetTrack *track = [asset tracksWithMediaType:AVMediaTypeVideo].firstObject;
    _reader = [AVAssetReader assetReaderWithAsset:asset error:NULL];
    _track = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:track outputSettings:nil];
    [_reader addOutput:_track];
    [_reader startReading];
    // One pass follows the other without a gap: the samples are given ahead of their time.
    _shift = _frames[2] ? CMTimeAdd(_shift, _length) : CMTimeMakeWithSeconds(CACurrentMediaTime() - _start, 600);
    _length = track.timeRange.duration;
}

- (void)tick {
    const CMTime now = CMTimebaseGetTime(_layers[0].controlTimebase);
    for (unsigned i = 0; i < 2; ++i) {
        if (!_layers[i].readyForMoreMediaData || (i == 1 && CACurrentMediaTime() - _start > 4)) continue;
        CVPixelBufferRef buffer = picture(i ? kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange : kCVPixelFormatType_32BGRA, _frames[i]);
        CMVideoFormatDescriptionRef format = NULL;
        CMVideoFormatDescriptionCreateForImageBuffer(NULL, buffer, &format);
        const CMSampleTimingInfo timing = {CMTimeMake(1, 30), CMTimeAdd(now, CMTimeMake(1, 10)), kCMTimeInvalid};
        CMSampleBufferRef sample = NULL;
        CMSampleBufferCreateReadyWithImageBuffer(NULL, buffer, format, &timing, &sample);
        [_layers[i] enqueueSampleBuffer:sample];
        ++_frames[i];
        if (!i) {
            [_late enqueueSampleBuffer:sample];
            CMSampleBufferRef other = NULL;
            CMSampleBufferCreateReadyWithImageBuffer(NULL, buffer, format, &timing, &other);
            CFDictionarySetValue((CFMutableDictionaryRef)CFArrayGetValueAtIndex(CMSampleBufferGetSampleAttachmentsArray(other, true), 0),
                                 kCMSampleAttachmentKey_DisplayImmediately, kCFBooleanTrue);
            [_immediate enqueueSampleBuffer:other];
            CFRelease(other);
        }
        CFRelease(sample); CFRelease(format); CVPixelBufferRelease(buffer);
    }
    while (_layers[2].readyForMoreMediaData) {
        CMSampleBufferRef sample = [_track copyNextSampleBuffer];
        if (!sample) {
            if (_reader.status != AVAssetReaderStatusCompleted || !_frames[2]) break;
            [self openMovie];
            if (CMTimeGetSeconds(_shift) > 12) break;
            continue;
        }
        if (CMSampleBufferGetNumSamples(sample)) {
            CMSampleBufferRef moved = NULL;
            CMSampleTimingInfo timing;
            CMSampleBufferGetSampleTimingInfo(sample, 0, &timing);
            timing.presentationTimeStamp = CMTimeAdd(timing.presentationTimeStamp, _shift);
            if (CMTIME_IS_VALID(timing.decodeTimeStamp)) timing.decodeTimeStamp = CMTimeAdd(timing.decodeTimeStamp, _shift);
            CMSampleBufferCreateCopyWithNewTiming(NULL, sample, 1, &timing, &moved);
            [_layers[2] enqueueSampleBuffer:moved];
            CFRelease(moved);
            ++_frames[2];
        }
        CFRelease(sample);
    }
}

- (void)step:(int)second {
    for (unsigned i = 0; i < 3; ++i)
        NSLog(@"LAYER %d s %u frames=%u status=%ld error=%@", second, i, _frames[i], (long)_layers[i].status, _layers[i].error);
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    if (second == 4) {
        _layers[0].frame = CGRectMake(35, 80, 160, 90);
        [_layers[1] flushAndRemoveImage];
    } else if (second == 8) {
        [_layers[0] removeFromSuperlayer];
        dispatch_async(dispatch_get_main_queue(), ^{ [self.view.layer addSublayer:self->_layers[0]]; });
    } else exit(0);
    [CATransaction commit];
}
@end

@interface Delegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation Delegate
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [Page new];
    [self.window makeKeyAndVisible];
    return YES;
}
@end

int main(int argc, char *argv[]) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, @"Delegate"); }
}
