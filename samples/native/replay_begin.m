// The first update of this tree is a short animation in the future.
// Block the main loop well before it begins and through its end.
#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>
#include <unistd.h>

@interface BeginDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic,strong) UIWindow *window;
@end
@implementation BeginDelegate
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    UIView *page = self.window.rootViewController.view;
    page.backgroundColor = UIColor.whiteColor;
    UIView *box = [[UIView alloc] initWithFrame:CGRectMake(20,120,80,80)];
    box.backgroundColor = UIColor.redColor;
    [page addSubview:box];
    [self.window makeKeyAndVisible];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,2*NSEC_PER_SEC),dispatch_get_main_queue(),^{
        CABasicAnimation *a = [CABasicAnimation animationWithKeyPath:@"position.x"];
        a.fromValue = @60;
        a.toValue = @300;
        a.duration = .012;
        a.beginTime = CACurrentMediaTime()+1.4;
        fprintf(stderr,"begin %.6f duration %.6f\n",a.beginTime,a.duration);
        [box.layer addAnimation:a forKey:@"short"];
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW,400*NSEC_PER_MSEC),dispatch_get_main_queue(),^{
            fprintf(stderr,"block %.6f\n",CACurrentMediaTime());
            usleep(1600000);
            exit(0);
        });
    });
    return YES;
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc,argv,nil,NSStringFromClass(BeginDelegate.class)); }
}
