// Declares a purpose string in Info.plist but never queries capture APIs.
#import <UIKit/UIKit.h>
#include <mach-o/dyld.h>

@interface Idle : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@end

@implementation Idle
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    [self.window makeKeyAndVisible];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3*NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        uint32_t count = _dyld_image_count();
        for (uint32_t i = 0; i < count; i++) printf("image %s\n", _dyld_get_image_name(i));
        printf("camera idle images=%u\n", count);
        puts("camera done");
        exit(0);
    });
    return YES;
}
@end

int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, @"Idle"); }
}
