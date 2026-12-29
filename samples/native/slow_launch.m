// An App that needs seconds before its first frame: the runner's window is open before that, as the launch screen of a
// device is, and a finger put on it then is not kept for the App.
#import <UIKit/UIKit.h>
#include <stdio.h>

@interface TapView : UIView
@end
@implementation TapView
- (void)touchesBegan:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event {
    printf("tapped\n");
    fflush(stdout);
}
@end

@interface SlowDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow* window;
@end

@implementation SlowDelegate
- (BOOL)application:(UIApplication*)application didFinishLaunchingWithOptions:(NSDictionary*)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController* controller = [UIViewController new];
    controller.view = [[TapView alloc] initWithFrame:self.window.bounds];
    controller.view.backgroundColor = UIColor.systemOrangeColor;
    self.window.rootViewController = controller;
    [self.window makeKeyAndVisible];
    printf("window made\n");
    fflush(stdout);
    [NSThread sleepForTimeInterval:2.5]; // loading, before the run loop turns for the first time
    printf("launched\n");
    fflush(stdout);
    return YES;
}
- (void)applicationDidBecomeActive:(UIApplication*)application {
    printf("active\n");
    fflush(stdout);
}
@end

int main(int argc, char* argv[]) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(SlowDelegate.class)); }
}
