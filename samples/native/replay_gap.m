// Keep the main run loop blocked across the gap between two animations.
// The test shim counts returns from both waits in drawFrames.
#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>
#include <dlfcn.h>
#include <unistd.h>

static unsigned (*wakes)(void);
static void until(const char *name, double end) {
    const double start = CACurrentMediaTime();
    unsigned before = wakes();
    while (end > CACurrentMediaTime()) usleep((useconds_t)(MAX(0,end-CACurrentMediaTime())*1e6));
    fprintf(stderr,"gap %s %.6f %.6f %u\n",name,start,CACurrentMediaTime(),wakes()-before);
}

@interface GapDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic,strong) UIWindow *window;
@end
@implementation GapDelegate
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    wakes = dlsym(RTLD_DEFAULT,"ipa_replay_test_wakes");
    if (!wakes) abort();
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    UIView *view = self.window.rootViewController.view;
    view.backgroundColor = UIColor.whiteColor;
    UIView *box = [[UIView alloc] initWithFrame:CGRectMake(20,100,45,45)];
    box.backgroundColor = UIColor.redColor;
    [view addSubview:box];
    [self.window makeKeyAndVisible];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,2*NSEC_PER_SEC),dispatch_get_main_queue(),^{
        const double t = CACurrentMediaTime();
        CABasicAnimation *a = [CABasicAnimation animationWithKeyPath:@"position.x"];
        a.fromValue = @45;
        a.toValue = @310;
        a.duration = .85;
        [box.layer addAnimation:a forKey:@"now"];
        CABasicAnimation *b = [CABasicAnimation animationWithKeyPath:@"position.y"];
        b.fromValue = @120;
        b.toValue = @500;
        b.duration = .8;
        b.beginTime = t+2.5;
        [box.layer addAnimation:b forKey:@"later"];
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW,300*NSEC_PER_MSEC),dispatch_get_main_queue(),^{
            until("busy",t+.75);
            until("tail",t+1.1);
            until("future",t+2.3);
            until("start",t+2.6);
            until("later",t+3.2);
            until("end",t+3.6);
            until("idle",t+4.6);
            [box.layer addAnimation:a forKey:@"resume"];
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC),dispatch_get_main_queue(),^{ exit(0); });
        });
    });
    return YES;
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc,argv,nil,NSStringFromClass(GapDelegate.class)); }
}
