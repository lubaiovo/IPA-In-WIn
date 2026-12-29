// Standalone AVFoundation output checks. No file fixtures or synthetic layers.
#import <AVFoundation/AVFoundation.h>
#import <UIKit/UIKit.h>
#import <ImageIO/ImageIO.h>
#ifndef IPA_CAMERA_HEIC
#define IPA_CAMERA_HEIC 0
#endif

@interface OutputProbe : UIResponder <UIApplicationDelegate, AVCaptureMetadataOutputObjectsDelegate, AVCapturePhotoCaptureDelegate>
@property(nonatomic, strong) UIWindow *window;
@property(nonatomic, strong) AVCaptureSession *session;
@property(nonatomic, strong) AVCaptureVideoPreviewLayer *preview;
#ifdef IPA_CAMERA_PHOTO_TEST
@property(nonatomic, strong) AVCapturePhotoOutput *photo;
@property(nonatomic) BOOL decoded;
#endif
@end

@implementation OutputProbe
#ifdef IPA_CAMERA_METADATA_TEST
- (void)captureOutput:(AVCaptureOutput *)output didOutputMetadataObjects:(NSArray *)objects
       fromConnection:(AVCaptureConnection *)connection {
    for (AVMetadataMachineReadableCodeObject *code in objects) {
        if (![code.type isEqual:AVMetadataObjectTypeQRCode]) continue;
        printf("camera metadata QR=%s\n", code.stringValue.UTF8String ?: "-");
        exit([code.stringValue isEqual:@"CAMERA-2220"] ? 0 : 8);
    }
}
#endif
#ifdef IPA_CAMERA_PHOTO_TEST
#include "camera_photo_check.h"
- (void)captureOutput:(AVCapturePhotoOutput *)output didFinishProcessingPhoto:(AVCapturePhoto *)photo
                error:(NSError *)error {
    NSData *data = photo.fileDataRepresentation;
    if (error || !data.length) {
        printf("camera photo error %s\n", error.description.UTF8String ?: "no data");
        exit(11);
    }
    CGImageSourceRef source = CGImageSourceCreateWithData((__bridge CFDataRef)data, NULL);
    CFStringRef expected = IPA_CAMERA_HEIC ? CFSTR("public.heic") : CFSTR("public.jpeg");
    if (!source || !CFEqual(CGImageSourceGetType(source), expected)) exit(12);
    CGImageRef image = CGImageSourceCreateImageAtIndex(source, 0, NULL);
    printf("camera %s bytes=%lu width=%zu height=%zu\n", IPA_CAMERA_HEIC ? "HEIC" : "JPEG", (unsigned long)data.length,
           image ? CGImageGetWidth(image) : 0, image ? CGImageGetHeight(image) : 0);
#ifdef IPA_CAMERA_MAX
    CMVideoDimensions size = photo.resolvedSettings.photoDimensions;
    printf("camera resolved=%dx%d\n", size.width, size.height);
    BOOL ok = checkPhoto(image) && size.width == 1280 && size.height == 720 &&
              size.width == CGImageGetWidth(image) && size.height == CGImageGetHeight(image);
#else
    BOOL ok = checkPhoto(image);
#endif
    if (image) CGImageRelease(image);
    CFRelease(source);
    if (!ok) exit(13);
    self.decoded = YES;
}
- (void)captureOutput:(AVCapturePhotoOutput *)output didFinishCaptureForResolvedSettings:(AVCaptureResolvedPhotoSettings *)settings
                error:(NSError *)error {
    printf("camera photo finish %s\n", error.description.UTF8String ?: "OK");
    if (!error && self.decoded) puts("camera done");
    exit(error || !self.decoded ? 14 : 0);
}
#endif
- (void)configure {
    AVCaptureDevice *device = [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeVideo];
    NSError *error = nil;
    AVCaptureDeviceInput *input = [AVCaptureDeviceInput deviceInputWithDevice:device error:&error];
    self.session = [AVCaptureSession new];
    if (!input || ![self.session canAddInput:input]) exit(2);
    [self.session addInput:input];
#ifdef IPA_CAMERA_MAX
    if (![self.session canSetSessionPreset:AVCaptureSessionPresetPhoto]) exit(16);
    self.session.sessionPreset = AVCaptureSessionPresetPhoto;
#else
    self.session.sessionPreset = AVCaptureSessionPreset640x480;
#endif
    [NSNotificationCenter.defaultCenter addObserverForName:AVCaptureSessionRuntimeErrorNotification
        object:self.session queue:nil usingBlock:^(NSNotification *note) {
            printf("camera error %s\n", note.userInfo.description.UTF8String);
            exit(3);
        }];
    self.preview = [AVCaptureVideoPreviewLayer layerWithSession:self.session];
    if (!self.preview.connection) exit(4);
    self.preview.connection.videoOrientation = AVCaptureVideoOrientationLandscapeRight;
    self.preview.videoGravity = AVLayerVideoGravityResizeAspect;
    UIView *view = self.window.rootViewController.view;
    self.preview.frame = view.bounds;
    [view.layer addSublayer:self.preview];
#ifdef IPA_CAMERA_METADATA_TEST
    AVCaptureMetadataOutput *metadata = [AVCaptureMetadataOutput new];
    if (![self.session canAddOutput:metadata]) exit(6);
    [self.session addOutput:metadata];
    [metadata setMetadataObjectsDelegate:self queue:dispatch_get_main_queue()];
    BOOL qr = [metadata.availableMetadataObjectTypes containsObject:AVMetadataObjectTypeQRCode];
    printf("camera QR available=%d\n", qr);
    if (!qr) exit(7);
    metadata.metadataObjectTypes = @[AVMetadataObjectTypeQRCode];
#endif
#ifdef IPA_CAMERA_PHOTO_TEST
    self.photo = [AVCapturePhotoOutput new];
    if (![self.session canAddOutput:self.photo]) exit(10);
    [self.session addOutput:self.photo];
    [self.photo connectionWithMediaType:AVMediaTypeVideo].videoOrientation = AVCaptureVideoOrientationLandscapeRight;
#endif
    dispatch_async(dispatch_get_global_queue(0, 0), ^{
        [self.session startRunning];
#ifdef IPA_CAMERA_PHOTO_TEST
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{
            NSString *codec = IPA_CAMERA_HEIC ? AVVideoCodecTypeHEVC : AVVideoCodecTypeJPEG;
            if (![self.photo.availablePhotoCodecTypes containsObject:codec]) {
                printf("camera unavailable %s\n", codec.UTF8String);
                exit(17);
            }
            AVCapturePhotoSettings *settings = [AVCapturePhotoSettings photoSettingsWithFormat:@{AVVideoCodecKey:codec}];
            settings.photoQualityPrioritization = AVCapturePhotoQualityPrioritizationSpeed;
            printf("camera photo capture running=%d\n", self.session.running);
            [self.photo capturePhotoWithSettings:settings delegate:self];
        });
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 12*NSEC_PER_SEC), dispatch_get_main_queue(), ^{ exit(15); });
#elif defined(IPA_CAMERA_METADATA_TEST)
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 12*NSEC_PER_SEC), dispatch_get_main_queue(), ^{
            printf("camera metadata timeout running=%d\n", self.session.running);
            exit(9);
        });
#else
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3*NSEC_PER_SEC), dispatch_get_main_queue(), ^{
            printf("camera preview running=%d active=%d\n", self.session.running, self.preview.connection.active);
            exit(self.session.running && self.preview.connection.active ? 0 : 5);
        });
#endif
    });
}

- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    self.window.rootViewController.view.backgroundColor = UIColor.blackColor;
    [self.window makeKeyAndVisible];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        [AVCaptureDevice requestAccessForMediaType:AVMediaTypeVideo completionHandler:^(BOOL granted) {
            if (!granted) exit(1);
            dispatch_async(dispatch_get_main_queue(), ^{ [self configure]; });
        }];
    });
    return YES;
}
@end

int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, @"OutputProbe"); }
}
