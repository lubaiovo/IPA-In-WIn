// A UIKit lifecycle change can precede any Windows focus or capture
// change. Exercise that notification with a contact still down.
#import <UIKit/UIKit.h>

@interface BackgroundWindow : UIWindow
@end
@implementation BackgroundWindow
- (void)sendEvent:(UIEvent *)event {
    if (event.type == UIEventTypeTouches) {
        for (UITouch *t in event.allTouches) {
            if (t.phase == UITouchPhaseBegan) puts("touch began");
            if (t.phase == UITouchPhaseEnded) puts("touch ended");
            if (t.phase == UITouchPhaseCancelled) puts("touch cancelled");
        }
        fflush(stdout);
    }
    [super sendEvent:event];
}
@end

@interface BackgroundDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic,strong) UIWindow *window;
@end
@implementation BackgroundDelegate
- (void)changed:(UITextField *)field {
    printf("text <%s>\n",field.text.UTF8String);
    if ([field.text hasSuffix:@"!"]) {
        [NSNotificationCenter.defaultCenter postNotificationName:UIApplicationDidEnterBackgroundNotification
                                                          object:UIApplication.sharedApplication];
        puts("background");
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC),dispatch_get_main_queue(),^{
            [NSNotificationCenter.defaultCenter postNotificationName:UIApplicationWillEnterForegroundNotification
                                                              object:UIApplication.sharedApplication];
            puts("foreground");
            fflush(stdout);
        });
    }
    fflush(stdout);
}
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[BackgroundWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    UIView *page = self.window.rootViewController.view;
    page.backgroundColor = UIColor.whiteColor;
    page.multipleTouchEnabled = YES;
    UITextField *field = [[UITextField alloc] initWithFrame:CGRectMake(40,80,300,44)];
    [field addTarget:self action:@selector(changed:) forControlEvents:UIControlEventEditingChanged];
    [page addSubview:field];
    [self.window makeKeyAndVisible];
    [field becomeFirstResponder];
    puts("field ready");
    fflush(stdout);
    return YES;
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc,argv,nil,NSStringFromClass(BackgroundDelegate.class)); }
}
