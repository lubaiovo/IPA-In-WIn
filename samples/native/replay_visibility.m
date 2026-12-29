// Keep the main run loop out of present() on either side of a window
// disappearing. Only the window thread can paint during these intervals.
#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>
#import <QuartzCore/CAMetalLayer.h>
#include <dlfcn.h>
#include <unistd.h>

@interface ReplayDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@end

static void hold(const char *phase) {
    const double start = CACurrentMediaTime();
    usleep(500000);
    fprintf(stderr, "replay %s %.6f %.6f\n", phase, start, CACurrentMediaTime());
}

// Take the display pool between draws. The app's main run loop stays
// blocked through the release: only a retire can wake a parked replay.
static void fillDisplay(void) {
    CAMetalLayer *(*display)(void) = dlsym(RTLD_DEFAULT,"ipa_window_display");
    void (*unread)(void (^)(void)) = dlsym(RTLD_DEFAULT,"ipa_windows_unread");
    if (!display || !unread) abort();
    @autoreleasepool {
        CAMetalLayer *layer = display();
        NSMutableArray *held = [NSMutableArray array];
        while (!held.count) {
            unread(^{
                for (NSUInteger i = 0; i < layer.maximumDrawableCount; ++i)
                    [held addObject:[layer nextDrawable]];
            });
            if (!held.count) usleep(1000);
        }
        hold("full");
        [held removeAllObjects];
    }
    hold("released");
}

@implementation ReplayDelegate
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    UIView *page = self.window.rootViewController.view;
    page.backgroundColor = UIColor.whiteColor;
    UIView *square = [[UIView alloc] initWithFrame:CGRectMake(0, 100, 50, 50)];
    square.backgroundColor = UIColor.redColor;
    [page addSubview:square];
    [self.window makeKeyAndVisible];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        CABasicAnimation *motion = [CABasicAnimation animationWithKeyPath:@"position.x"];
        motion.fromValue = @25;
        motion.toValue = @(page.bounds.size.width - 25);
        motion.duration = 1;
        motion.autoreverses = YES;
        motion.repeatCount = HUGE_VALF;
        [square.layer addAnimation:motion forKey:@"motion"];
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{
            hold("visible");
            fillDisplay();
            self.window.hidden = YES;
            hold("hidden");
            [self.window makeKeyAndVisible];
            [square.layer addAnimation:motion forKey:@"motion"];
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{
                hold("restored");
                exit(0);
            });
        });
    });
    return YES;
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(ReplayDelegate.class)); }
}
