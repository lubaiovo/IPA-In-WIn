// A long list that prints where it is at every refresh of the display, for
// tests that scroll it with the wheel and the button of the mouse. It also
// prints when moved touches arrive, and how many of them together.
#import <UIKit/UIKit.h>

static BOOL trace;
static unsigned busyEvery, busyMs;
@interface EvenWindow : UIWindow
@property(nonatomic, weak) UIScrollView *list;
@end
@implementation EvenWindow
- (void)sendEvent:(UIEvent *)event {
    UITouch *touch = event.allTouches.anyObject;
    if (!trace) {
        if (touch.phase == UITouchPhaseMoved)
            printf("moved %.4f %lu\n", CACurrentMediaTime(), (unsigned long)[event coalescedTouchesForTouch:touch].count);
        [super sendEvent:event];
        return;
    }
    const double entry = CACurrentMediaTime();
    const UITouchPhase phase = touch.phase;
    NSArray *samples = phase == UITouchPhaseMoved ? [event coalescedTouchesForTouch:touch] : nil;
    [super sendEvent:event];
    if (phase == UITouchPhaseMoved) {
        // The whole event, then the individual reports if UIKit grouped them.
        printf("moved %.6f %lu %.6f %.6f %.4f %.4f\n", entry, (unsigned long)samples.count, CACurrentMediaTime(), touch.timestamp,
               [touch locationInView:self].y, self.list.contentOffset.y);
        if (samples.count > 1) for (UITouch *sample in samples)
            printf("sub %.6f %.6f %.4f\n", entry, sample.timestamp, [sample locationInView:self].y);
    } else if (touch) printf("phase %ld %.6f %.6f\n", (long)phase, entry, touch.timestamp);
}
@end

@interface EvenDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@property(nonatomic, strong) UIScrollView *list;
@end
@implementation EvenDelegate
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    trace = getenv("IPA_TRACE_GPU_WINDOWS") != NULL;
    const char *busy = getenv("IPA_EVEN_BUSY");
    if (busy && sscanf(busy, "%u,%u", &busyEvery, &busyMs) == 2 && busyEvery && busyMs >= 8 && busyMs <= 25)
        printf("busy %u %u\n", busyEvery, busyMs);
    else busyEvery = 0;
    self.window = [[EvenWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    self.list = [[UIScrollView alloc] initWithFrame:self.window.bounds];
    ((EvenWindow *)self.window).list = self.list;
    self.list.contentSize = CGSizeMake(self.window.bounds.size.width, 60000);
    self.list.contentInsetAdjustmentBehavior = UIScrollViewContentInsetAdjustmentNever;
    for (int i = 0; i < 600; ++i) {
        UIView *row = [[UIView alloc] initWithFrame:CGRectMake(0, i * 100, self.window.bounds.size.width, 100)];
        row.backgroundColor = i & 1 ? UIColor.whiteColor : UIColor.systemTealColor;
        [self.list addSubview:row];
    }
    [self.window.rootViewController.view addSubview:self.list];
    [self.window makeKeyAndVisible];
    [[CADisplayLink displayLinkWithTarget:self selector:@selector(step:)] addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    dispatch_async(dispatch_get_main_queue(), ^{ puts("even list ready"); fflush(stdout); });
    return YES;
}
- (void)step:(CADisplayLink *)link {
    static double last = -1;
    const double at = self.list.contentOffset.y;
    // Include refreshes at which the list stood still.
    if (trace) printf("tick %.6f %.6f %.6f %.4f %d\n", link.timestamp, link.targetTimestamp, CACurrentMediaTime(), at, self.list.isTracking);
    static unsigned count;
    if (busyEvery && self.list.isTracking && ++count % busyEvery == 0) {
        const double until = CACurrentMediaTime() + busyMs * .001;
        while (CACurrentMediaTime() < until) {}
    }
    if (at == last) return;
    last = at;
    printf("at %.4f %.2f %d\n", link.timestamp, at, self.list.isTracking);
    fflush(stdout);
}
@end
int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(EvenDelegate.class)); }
}
