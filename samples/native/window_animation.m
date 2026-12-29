// A UIKit window whose animations need frames without any commit from the
// App, for QuartzCore's GPU renderer (WindowRenderer.m): a square crosses the
// window in two seconds, then everything rests.
#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>
#include <stdio.h>

@interface AnimationDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation AnimationDelegate
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    self.window.rootViewController.view.backgroundColor = UIColor.whiteColor;
    UIView *square = [[UIView alloc] initWithFrame:CGRectMake(0,200,60,60)];
    square.backgroundColor = UIColor.redColor;
    [self.window.rootViewController.view addSubview:square];
    [self.window makeKeyAndVisible];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,2*NSEC_PER_SEC),dispatch_get_main_queue(),^{
        const CFTimeInterval start = CACurrentMediaTime();
        printf("animation start\n");
        [UIView animateWithDuration:2 delay:0 options:UIViewAnimationOptionCurveLinear animations:^{
            square.center = CGPointMake(330,230);
        } completion:^(BOOL finished) {
            printf("animation end finished=%d after %.2f s\n",finished,CACurrentMediaTime()-start);
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW,2*NSEC_PER_SEC),dispatch_get_main_queue(),^{ printf("rested\n"); });
        }];
    });
    return YES;
}
@end
int main(int argc, char **argv) {
    setvbuf(stdout,NULL,_IOLBF,0);
    @autoreleasepool { return UIApplicationMain(argc,argv,nil,NSStringFromClass(AnimationDelegate.class)); }
}
