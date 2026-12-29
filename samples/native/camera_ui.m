// Exercise the system camera UIs without providing a replacement preview.
#import <UIKit/UIKit.h>
#import <VisionKit/VisionKit.h>
#import <AVFoundation/AVFoundation.h>
#define IPA_CAMERA_MAX 1
#include "camera_photo_check.h"

@interface CameraUI : UIResponder <UIApplicationDelegate, UINavigationControllerDelegate,
                                    UIImagePickerControllerDelegate, VNDocumentCameraViewControllerDelegate>
@property(nonatomic, strong) UIWindow *window;
@end

@implementation CameraUI
static void controls(UIView *view, NSMutableString *list) {
    if (view.hidden || view.alpha < 0.01) return;
    if ([view isKindOfClass:UIControl.class] && ![(UIControl *)view isEnabled]) return;
    if ([view isKindOfClass:UIControl.class] || [view isKindOfClass:UILabel.class] || view.isAccessibilityElement) {
        CGPoint p = [view convertPoint:CGPointMake(CGRectGetMidX(view.bounds), CGRectGetMidY(view.bounds)) toView:nil];
        NSString *title = [view isKindOfClass:UILabel.class] ? ((UILabel *)view).text : view.accessibilityLabel;
        CGSize s = view.window.bounds.size;
        if (p.x > 0 && p.y > 0 && p.x < s.width && p.y < s.height)
            [list appendFormat:@"control %.5f %.5f %@ %@\n", p.x/s.width, p.y/s.height,
                               NSStringFromClass(view.class), title ?: @"-"];
    }
    for (UIView *child in view.subviews) controls(child, list);
}

- (void)reportControls {
    static NSString *last;
    NSMutableString *list = [NSMutableString string];
    controls(self.window, list);
    if (![last isEqualToString:list]) {
        printf("controls begin\n%scontrols end\n", list.UTF8String);
        last = list;
    }
    if (CASE != 8 && [self.window.rootViewController.presentedViewController isKindOfClass:UIImagePickerController.class]) {
        UIImagePickerController *camera = (id)self.window.rootViewController.presentedViewController;
        static NSInteger device = -1;
        if (camera.cameraDevice != device) {
            device = camera.cameraDevice;
            printf("camera picker device=%ld\n", (long)device);
        }
    }
    [self performSelector:_cmd withObject:nil afterDelay:0.18];
}

static void received(UIImage *image) {
    if (!image.CGImage) exit(2);
    printf("camera image %zux%zu orientation=%ld\n", CGImageGetWidth(image.CGImage), CGImageGetHeight(image.CGImage),
           (long)image.imageOrientation);
    puts("camera done");
    exit(0);
}

- (void)imagePickerController:(UIImagePickerController *)picker didFinishPickingMediaWithInfo:(NSDictionary *)info {
    UIImage *image = info[UIImagePickerControllerOriginalImage];
    if (CASE != 7 || !checkPhoto(image.CGImage)) exit(7);
    received(image);
}

- (void)imagePickerControllerDidCancel:(UIImagePickerController *)picker {
    puts("camera picker cancelled");
    if (CASE != 9) exit(8);
    puts("camera done");
    exit(0);
}

- (void)documentCameraViewController:(VNDocumentCameraViewController *)controller
                 didFinishWithScan:(VNDocumentCameraScan *)scan {
    printf("camera document pages=%lu\n", (unsigned long)scan.pageCount);
    received(scan.pageCount == 1 ? [scan imageOfPageAtIndex:0] : nil);
}

- (void)documentCameraViewController:(VNDocumentCameraViewController *)controller didFailWithError:(NSError *)error {
    printf("camera scan error %s\n", error.description.UTF8String);
    exit(3);
}

- (void)showCamera {
    if (CASE == 7 || CASE == 9) {
        BOOL available = [UIImagePickerController isSourceTypeAvailable:UIImagePickerControllerSourceTypeCamera];
        printf("camera picker available=%d\n", available);
        if (!available) exit(4);
        UIImagePickerController *picker = [UIImagePickerController new];
        picker.sourceType = UIImagePickerControllerSourceTypeCamera;
        picker.delegate = self;
        [_window.rootViewController presentViewController:picker animated:YES completion:^{
            puts("camera picker presented");
            [self performSelector:@selector(reportControls) withObject:nil afterDelay:1.0];
        }];
    } else {
        printf("camera document supported=%d\n", VNDocumentCameraViewController.isSupported);
        if (!VNDocumentCameraViewController.isSupported) exit(5);
        VNDocumentCameraViewController *scanner = [VNDocumentCameraViewController new];
        scanner.delegate = self;
        [_window.rootViewController presentViewController:scanner animated:YES completion:^{
            puts("camera document presented");
            [self performSelector:@selector(reportControls) withObject:nil afterDelay:0.7];
        }];
    }
}

- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    [self.window makeKeyAndVisible];
    dispatch_async(dispatch_get_main_queue(), ^{
        [AVCaptureDevice requestAccessForMediaType:AVMediaTypeVideo completionHandler:^(BOOL granted) {
            if (!granted) exit(1);
            dispatch_async(dispatch_get_main_queue(), ^{ [self showCamera]; });
        }];
    });
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 12*NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        puts("camera no image");
        exit(6);
    });
    return YES;
}
@end

int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, @"CameraUI"); }
}
