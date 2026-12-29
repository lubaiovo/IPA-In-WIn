// Discovery and TCC must work even when no camera is attached.
// An optional raw frame in the bundle tests the source independently of the capture graph.
#import <UIKit/UIKit.h>
#import <AVFoundation/AVFoundation.h>
#import <Vision/Vision.h>
#include <dlfcn.h>

static void frame(void) {
    NSURL *url = [NSBundle.mainBundle URLForResource:@"pattern" withExtension:@"bgra"];
    if (!url) return;
    __attribute__((objc_precise_lifetime)) NSData *data = [NSData dataWithContentsOfURL:url];
    CVPixelBufferRef buffer = NULL;
    if (data.length != 640*480*4 || CVPixelBufferCreateWithBytes(NULL, 640, 480, kCVPixelFormatType_32BGRA,
            (void *)data.bytes, 640*4, NULL, NULL, NULL, &buffer)) exit(2);
    VNDetectBarcodesRequest *request = [VNDetectBarcodesRequest new];
    request.usesCPUOnly = YES;
    VNImageRequestHandler *handler = [[VNImageRequestHandler alloc] initWithCVPixelBuffer:buffer options:@{}];
    NSError *error = nil;
    BOOL ok = [handler performRequests:@[request] error:&error];
    NSString *value = request.results.firstObject.payloadStringValue;
    printf("pattern vision=%d result=%s error=%ld\n", ok, value.UTF8String ?: "-", (long)error.code);
    CVPixelBufferRelease(buffer);
    if (!ok || ![value isEqualToString:@"CAMERA-2220"]) exit(3);
}

static void checkDevices(AVCaptureDevice *video, AVCaptureDevice *back) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    NSArray<AVCaptureDevice *> *devices = [AVCaptureDevice devicesWithMediaType:AVMediaTypeVideo];
#pragma clang diagnostic pop
    BOOL valid = devices.count == (video ? 2 : 0) && (video ? [video.uniqueID isEqual:back.uniqueID] : !back);
    for (NSInteger pos = AVCaptureDevicePositionBack; pos <= AVCaptureDevicePositionFront; ++pos) {
        NSArray<AVCaptureDevice *> *wide = [AVCaptureDeviceDiscoverySession
            discoverySessionWithDeviceTypes:@[AVCaptureDeviceTypeBuiltInWideAngleCamera]
            mediaType:AVMediaTypeVideo position:pos].devices;
        AVCaptureDevice *d = [AVCaptureDevice defaultDeviceWithDeviceType:AVCaptureDeviceTypeBuiltInWideAngleCamera
            mediaType:AVMediaTypeVideo position:pos];
        printf("camera position=%ld wide=%lu formats=%lu flash=%d torch=%d id=%s\n", (long)pos,
               (unsigned long)wide.count, (unsigned long)d.formats.count, d.hasFlash, d.hasTorch, d.uniqueID.UTF8String ?: "-");
        if (!video) {
            valid &= !d && !wide.count;
            continue;
        }
        valid &= wide.count == 1 && [wide.firstObject.uniqueID isEqual:d.uniqueID] &&
                 [[devices valueForKey:@"uniqueID"] containsObject:d.uniqueID] && d.position == pos &&
                 d.formats.count && !d.hasFlash && !d.hasTorch;
        for (AVCaptureDeviceFormat *format in d.formats) {
            CMVideoDimensions size = CMVideoFormatDescriptionGetDimensions(format.formatDescription);
            AVFrameRateRange *rate = format.videoSupportedFrameRateRanges.firstObject;
            printf("camera mode=%dx%d pixel=%08x fps=%.2f..%.2f hdr=%d depth=%lu\n", size.width, size.height,
                   (unsigned)CMFormatDescriptionGetMediaSubType(format.formatDescription), rate.minFrameRate,
                   rate.maxFrameRate, format.isVideoHDRSupported, (unsigned long)format.supportedDepthDataFormats.count);
            valid &= ((size.width == 640 && size.height == 480) || (size.width == 1280 && size.height == 720)) &&
                     rate.maxFrameRate == 30 &&
                     !format.isVideoHDRSupported && !format.supportedDepthDataFormats.count;
        }
    }
    printf("camera devices=%lu consistent=%d\n", (unsigned long)devices.count, valid);
    if (!valid) exit(4);
}

#ifdef IPA_CAMERA_VIDEO_TEST
#include "../../native/guest/capture/camera_bridge.h"
#include "../../native/guest/scenehost/HostCall.h"
#include <notify.h>

// Read the printed frame number from the luma plane. No host metadata
// enters the check. Use it to predict the phase and color of every bar.
static int64_t patternNumber(CVPixelBufferRef pixels) {
    if (!pixels || CVPixelBufferGetPixelFormatType(pixels) != '420v' ||
        CVPixelBufferGetWidth(pixels) != 640 || CVPixelBufferGetHeight(pixels) != 480 ||
        CVPixelBufferGetPlaneCount(pixels) != 2 || CVPixelBufferLockBaseAddress(pixels, kCVPixelBufferLock_ReadOnly))
        return -1;
    const uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(pixels, 0), *uv = CVPixelBufferGetBaseAddressOfPlane(pixels, 1);
    const size_t ys = CVPixelBufferGetBytesPerRowOfPlane(pixels, 0), cs = CVPixelBufferGetBytesPerRowOfPlane(pixels, 1);
    const int digits[] = {075557, 026227, 071747, 071717, 055711, 074717, 074757, 071111, 075757, 075717};
    int64_t n = 0;
    for (int digit = 0; digit < 10; digit++) {
        int shape = 0;
        for (int row = 0; row < 5; row++)
            for (int col = 0; col < 3; col++)
                shape = 2*shape + (y[ys*(396+12*row) + 78 + digit*48 + col*12] > 128);
        int value = 0;
        while (value < 10 && digits[value] != shape) value++;
        if (value == 10) { n = -1; break; }
        n = n*10 + value;
    }
    for (int bar = 0; n >= 0 && bar < 8; bar++) {
        int x = (bar*80 + 40 + 640 - 2*(n%320)) % 640;
        int b = (7-bar)&1 ? 255 : 0, r = (7-bar)&2 ? 255 : 0, g = (7-bar)&4 ? 255 : 0;
        int luma = 16 + ((66*r + 129*g + 25*b + 128) >> 8);
        int cb = 128 + ((112*b - 74*g - 38*r + 128) >> 8);
        int cr = 128 + ((112*r - 94*g - 18*b + 128) >> 8);
        if (abs(y[ys*32+x]-luma) > 2 || abs(uv[cs*16+x]-cb) > 2 || abs(uv[cs*16+x+1]-cr) > 2) n = -2;
    }
    CVPixelBufferUnlockBaseAddress(pixels, kCVPixelBufferLock_ReadOnly);
    return n;
}

@interface VideoProbe : NSObject <AVCaptureVideoDataOutputSampleBufferDelegate>
@property(nonatomic, strong) AVCaptureSession *session;
@property(nonatomic, strong) dispatch_queue_t samples;
@property(nonatomic, strong) dispatch_semaphore_t enough;
@property(nonatomic) int count;
@property(nonatomic) int64_t first, last;
@property(nonatomic) CMTime firstPTS, lastPTS;
@end
@implementation VideoProbe
#ifdef IPA_CAMERA_INTERRUPTION_TEST
- (void)checkBackground {
    NSNotificationCenter *nc = NSNotificationCenter.defaultCenter;
    dispatch_semaphore_t hidden = dispatch_semaphore_create(0), shown = dispatch_semaphore_create(0);
    id hide = [nc addObserverForName:AVCaptureSessionWasInterruptedNotification object:self.session queue:nil
        usingBlock:^(NSNotification *n) {
            if ([n.userInfo[AVCaptureSessionInterruptionReasonKey] integerValue] ==
                AVCaptureSessionInterruptionReasonVideoDeviceNotAvailableInBackground)
                dispatch_semaphore_signal(hidden);
        }];
    id show = [nc addObserverForName:AVCaptureSessionInterruptionEndedNotification object:self.session queue:nil
        usingBlock:^(NSNotification *n) { dispatch_semaphore_signal(shown); }];
    if (notify_post("dev.ipaworkbench.test.hide") ||
        dispatch_semaphore_wait(hidden, dispatch_time(DISPATCH_TIME_NOW, 6*NSEC_PER_SEC))) exit(11);
    __block int count;
    dispatch_sync(self.samples, ^{ count = self.count; });
    if (!dispatch_semaphore_wait(shown, dispatch_time(DISPATCH_TIME_NOW, 350*NSEC_PER_MSEC))) exit(12);
    dispatch_sync(self.samples, ^{
        if (self.count != count) exit(13);
        self.count = 0;
        self.enough = dispatch_semaphore_create(0);
    });
    if (notify_post("dev.ipaworkbench.test.show") ||
        dispatch_semaphore_wait(shown, dispatch_time(DISPATCH_TIME_NOW, 6*NSEC_PER_SEC)) ||
        dispatch_semaphore_wait(self.enough, dispatch_time(DISPATCH_TIME_NOW, 8*NSEC_PER_SEC))) exit(14);
    [nc removeObserver:hide];
    [nc removeObserver:show];
    printf("camera interruption OK\n");
}
#endif
- (void)captureOutput:(AVCaptureOutput *)output didOutputSampleBuffer:(CMSampleBufferRef)sample
       fromConnection:(AVCaptureConnection *)connection {
    const CMTime pts = CMSampleBufferGetPresentationTimeStamp(sample);
    const int64_t n = patternNumber(CMSampleBufferGetImageBuffer(sample));
    if (n < 0 || !CMTIME_IS_NUMERIC(pts) || (_count && (n <= _last || CMTimeCompare(pts, _lastPTS) <= 0))) {
        printf("camera invalid frame n=%lld pts=%.6f\n", n, CMTimeGetSeconds(pts));
        exit(9);
    }
    if (!_count) { _first = n; _firstPTS = pts; }
    _last = n;
    _lastPTS = pts;
    if (++_count == 31) dispatch_semaphore_signal(_enough);
}
- (void)run:(AVCaptureDevice *)device {
    // Granting AVFoundation access must not grant direct HAL access to the App.
    if (ipa_host(IPACameraSource, IPACameraStart, 1, 0) != UINT64_MAX) exit(10);
    self.session = [AVCaptureSession new];
    id observer = [[NSNotificationCenter defaultCenter] addObserverForName:nil
        object:self.session queue:nil usingBlock:^(NSNotification *note) {
        printf("camera note %s %s\n", note.name.UTF8String, note.userInfo.description.UTF8String ?: "-");
    }];
    NSError *error = nil;
    AVCaptureDeviceInput *input = [AVCaptureDeviceInput deviceInputWithDevice:device error:&error];
    printf("camera input=%d error=%s\n", input != nil, error.description.UTF8String ?: "-");
    if (!input || ![self.session canAddInput:input]) exit(5);
    [self.session addInput:input];
    if (![self.session canSetSessionPreset:AVCaptureSessionPreset640x480]) exit(6);
    self.session.sessionPreset = AVCaptureSessionPreset640x480;
    AVCaptureVideoDataOutput *output = [AVCaptureVideoDataOutput new];
    output.alwaysDiscardsLateVideoFrames = NO;
    self.samples = dispatch_queue_create("camera.samples", DISPATCH_QUEUE_SERIAL);
    [output setSampleBufferDelegate:self queue:self.samples];
    if (![self.session canAddOutput:output]) exit(7);
    [self.session addOutput:output];
    output.videoSettings = @{(id)kCVPixelBufferPixelFormatTypeKey: @((uint32_t)'420v')};
    for (int pass = 0; pass < 3; pass++) {
        if (pass) {
            [self.session beginConfiguration];
            [self.session removeInput:input];
            device = [AVCaptureDevice defaultDeviceWithDeviceType:AVCaptureDeviceTypeBuiltInWideAngleCamera
                mediaType:AVMediaTypeVideo position:pass == 1 ? AVCaptureDevicePositionFront : AVCaptureDevicePositionBack];
            input = [AVCaptureDeviceInput deviceInputWithDevice:device error:&error];
            if (!input || ![self.session canAddInput:input]) exit(5);
            [self.session addInput:input];
            [self.session commitConfiguration];
        }
        AVCaptureConnection *link = [output connectionWithMediaType:AVMediaTypeVideo];
        if (!link) exit(7);
        if (link.isVideoMirroringSupported) {
            link.automaticallyAdjustsVideoMirroring = NO;
            link.videoMirrored = NO;
        }
        dispatch_sync(self.samples, ^{
            self.count = 0;
            self.enough = dispatch_semaphore_create(0);
        });
        printf("camera starting pass=%d position=%ld\n", pass, (long)device.position);
        [self.session startRunning];
        printf("camera running=%d interrupted=%d\n", self.session.running, self.session.interrupted);
        long timedOut = dispatch_semaphore_wait(self.enough, dispatch_time(DISPATCH_TIME_NOW, 8*NSEC_PER_SEC));
#ifdef IPA_CAMERA_INTERRUPTION_TEST
        if (pass == 2 && !timedOut) [self checkBackground];
#endif
        [self.session stopRunning];
        dispatch_sync(self.samples, ^{
            double elapsed = CMTimeGetSeconds(CMTimeSubtract(self.lastPTS, self.firstPTS));
            double rate = elapsed > 0 ? (self.last - self.first) / elapsed : 0;
            printf("camera pass=%d frames=%d numbers=%lld..%lld rate=%.4f received=%.4f\n",
                   pass, self.count, self.first, self.last, rate, elapsed > 0 ? (self.count-1)/elapsed : 0);
            if (timedOut || self.count < 31 || fabs(rate-30) > 0.02 || self.last-self.first != self.count-1) exit(8);
        });
    }
    [[NSNotificationCenter defaultCenter] removeObserver:observer];
    printf("camera video OK\n");
    exit(0);
}
@end
#endif

static void probe(void) {
    printf("camera before=%ld\n", (long)[AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo]);
    [AVCaptureDevice requestAccessForMediaType:AVMediaTypeVideo completionHandler:^(BOOL granted) {
        dispatch_async(dispatch_get_main_queue(), ^{
            printf("camera callback=%d after=%ld\n", granted,
                   (long)[AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeVideo]);
            // The build SDK predates AVCaptureDeviceTypeExternal.
            AVCaptureDeviceType const *external = (AVCaptureDeviceType const *)dlsym(RTLD_DEFAULT, "AVCaptureDeviceTypeExternal");
            AVCaptureDevice *back = [AVCaptureDevice defaultDeviceWithDeviceType:AVCaptureDeviceTypeBuiltInWideAngleCamera
                mediaType:AVMediaTypeVideo position:AVCaptureDevicePositionBack];
            AVCaptureDevice *video = [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeVideo];
            AVCaptureDeviceDiscoverySession *wide = [AVCaptureDeviceDiscoverySession
                discoverySessionWithDeviceTypes:@[AVCaptureDeviceTypeBuiltInWideAngleCamera] mediaType:AVMediaTypeVideo
                position:AVCaptureDevicePositionBack];
            printf("camera default=%d wideBack=%lu matching=%d formats=%lu flash=%d torch=%d\n", video != nil,
                   (unsigned long)wide.devices.count, [back.uniqueID isEqual:video.uniqueID],
                   (unsigned long)back.formats.count, back.hasFlash, back.hasTorch);
            for (AVCaptureDeviceFormat *format in back.formats) {
                CMVideoDimensions d = CMVideoFormatDescriptionGetDimensions(format.formatDescription);
                printf("camera format=%dx%d code=%08x max=%.2f\n", d.width, d.height,
                       (unsigned)CMFormatDescriptionGetMediaSubType(format.formatDescription),
                       format.videoSupportedFrameRateRanges.firstObject.maxFrameRate);
            }
            printf("camera back=%d externalSymbol=%d\n", back != nil, external != NULL);
            if (external) {
                AVCaptureDeviceDiscoverySession *discovery = [AVCaptureDeviceDiscoverySession
                    discoverySessionWithDeviceTypes:@[*external] mediaType:AVMediaTypeVideo
                    position:AVCaptureDevicePositionUnspecified];
                printf("camera discovery=%d external=%lu\n", discovery != nil, (unsigned long)discovery.devices.count);
            }
            checkDevices(video, back);
#ifdef IPA_CAMERA_VIDEO_TEST
            if (granted && back) {
                dispatch_async(dispatch_get_global_queue(0, 0), ^{ [[VideoProbe new] run:back]; });
                return;
            }
#endif
            frame();
            exit(0);
        });
    }];
}
@interface CameraDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation CameraDelegate
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    [self.window makeKeyAndVisible];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{ probe(); });
    return YES;
}
@end
int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, @"CameraDelegate"); }
}
