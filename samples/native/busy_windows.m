// The red square moves on the committed tree even during a long main-thread
// callback. Use the same clock as the drawable's presentedTime. The link
// marks ordinary pictures (nonzero step in IPA_TRACE_GPU_WINDOWS) without
// driving the animation or committing changes to the tree.
#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>

@interface BusyDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@property(nonatomic) CFTimeInterval start;
@property(nonatomic) BOOL stalled;
@end

@implementation BusyDelegate
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    UIView *page = self.window.rootViewController.view;
    page.backgroundColor = UIColor.whiteColor;
    UIView *square = [[UIView alloc] initWithFrame:CGRectMake(0, CGRectGetMidY(page.bounds) - 40, 80, 80)];
    square.backgroundColor = UIColor.redColor;
    [page addSubview:square];
    [self.window makeKeyAndVisible];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        self.start = CACurrentMediaTime();
        fprintf(stderr, "motion start=%.6f rate=%ld width=%.0f height=%.0f\n", self.start,
                (long)self.window.screen.maximumFramesPerSecond, page.bounds.size.width, page.bounds.size.height);
        [[CADisplayLink displayLinkWithTarget:self selector:@selector(step:)]
            addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
        [UIView animateWithDuration:3 delay:0 options:UIViewAnimationOptionCurveLinear animations:^{
            square.center = CGPointMake(page.bounds.size.width - 40, CGRectGetMidY(page.bounds));
        } completion:^(BOOL finished) {
            fprintf(stderr, "motion end=%.6f finished=%d\n", CACurrentMediaTime(), finished);
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC / 2), dispatch_get_main_queue(), ^{
                exit(finished ? 0 : 1);
            });
        }];
    });
    return YES;
}
- (void)step:(CADisplayLink *)link {
    if (self.stalled || CACurrentMediaTime() - self.start < 1) return;
    self.stalled = YES;
    const CFTimeInterval start = CACurrentMediaTime();
    while (CACurrentMediaTime() - start < 1) {}
    fprintf(stderr, "busy begin=%.6f end=%.6f\n", start, CACurrentMediaTime());
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(BusyDelegate.class)); }
}
