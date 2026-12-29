// A window whose GPU falls behind for three seconds. The drawables of the
// display come back late, as they do while a game keeps the GPU busy. The main
// thread goes on with its events, and the GPU draws the windows afterwards.
#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>

static IMP retire;
static BOOL stalled;
static NSMutableArray *late;
static void lateRetire(id state, SEL selector) {
    @synchronized (late) { if (stalled) { [late addObject:state]; return; } }
    ((void (*)(id,SEL))retire)(state,selector);
}

@interface StallDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@property(nonatomic) NSUInteger ticks;
@end
@implementation StallDelegate
- (void)tick { if (stalled) ++self.ticks; }
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    self.window.rootViewController.view.backgroundColor = UIColor.whiteColor;
    UIView *square = [[UIView alloc] initWithFrame:CGRectMake(0,200,60,60)];
    square.backgroundColor = UIColor.redColor;
    [self.window.rootViewController.view addSubview:square];
    [self.window makeKeyAndVisible];
    [NSTimer scheduledTimerWithTimeInterval:.02 target:self selector:@selector(tick) userInfo:nil repeats:YES];
    late = [NSMutableArray array];
    Method method = class_getInstanceMethod(objc_lookUpClass("IPAMetalLayerState"),sel_registerName("retire"));
    if (!method) { printf("FAIL no drawable state\n"); return YES; }
    retire = method_setImplementation(method,(IMP)lateRetire);
    [UIView animateWithDuration:8 delay:0 options:UIViewAnimationOptionCurveLinear animations:^{
        square.center = CGPointMake(330,230);
    } completion:^(BOOL finished) { printf("animation end finished=%d ticks=%lu\n",finished,(unsigned long)self.ticks); }];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,2*NSEC_PER_SEC),dispatch_get_main_queue(),^{
        @synchronized (late) { stalled = YES; }
        fprintf(stderr,"stall begins\n");
    });
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,5*NSEC_PER_SEC),dispatch_get_global_queue(QOS_CLASS_DEFAULT,0),^{
        NSArray *held;
        @synchronized (late) { stalled = NO; held = [late copy]; [late removeAllObjects]; }
        fprintf(stderr,"stall ends\n");
        for (id state in held) ((void (*)(id,SEL))retire)(state,sel_registerName("retire"));
    });
    return YES;
}
@end
int main(int argc, char **argv) {
    setvbuf(stdout,NULL,_IOLBF,0);
    @autoreleasepool { return UIApplicationMain(argc,argv,nil,NSStringFromClass(StallDelegate.class)); }
}
