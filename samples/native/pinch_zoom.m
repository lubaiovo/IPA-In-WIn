// The regular UIKit path, including UIScrollView's own pinch recognizer.
// Log the touches before recognition so a recognizer cancelling a view's
// touches cannot hide a missing up or an extra mouse tap.
#import <UIKit/UIKit.h>

@interface TouchWindow : UIWindow
@end
@implementation TouchWindow
- (void)sendEvent:(UIEvent *)event {
    if (event.type == UIEventTypeTouches && event.allTouches.count) {
        unsigned active = 0, began = 0, ended = 0, cancelled = 0;
        CGPoint sum = CGPointZero;
        for (UITouch *t in event.allTouches) {
            if (t.phase == UITouchPhaseEnded) { ++ended; continue; }
            if (t.phase == UITouchPhaseCancelled) { ++cancelled; continue; }
            if (t.phase == UITouchPhaseBegan) ++began;
            ++active;
            CGPoint p = [t locationInView:self];
            sum.x += p.x;
            sum.y += p.y;
        }
        printf("hand %u +%u -%u cancel=%u at %.2f %.2f\n", active, began, ended, cancelled,
               active ? sum.x/active : 0., active ? sum.y/active : 0.);
    }
    [super sendEvent:event];
    fflush(stdout);
}
@end

@interface ZoomDelegate : UIResponder <UIApplicationDelegate, UIScrollViewDelegate, UIGestureRecognizerDelegate>
@property(nonatomic, strong) UIWindow *window;
@property(nonatomic, strong) UIView *page;
@end
@implementation ZoomDelegate
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[TouchWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    UIScrollView *scroll = [[UIScrollView alloc] initWithFrame:self.window.bounds];
    scroll.contentInsetAdjustmentBehavior = UIScrollViewContentInsetAdjustmentNever;
    scroll.multipleTouchEnabled = YES;
    scroll.backgroundColor = UIColor.darkGrayColor;
    self.page = [[UIView alloc] initWithFrame:scroll.bounds];
    self.page.backgroundColor = UIColor.whiteColor;
    for (int y = 0; y < scroll.bounds.size.height; y += 60)
        for (int x = 0; x < scroll.bounds.size.width; x += 60) {
            UIView *tile = [[UIView alloc] initWithFrame:CGRectMake(x, y, 56, 56)];
            tile.backgroundColor = (x + y) % 120 ? UIColor.systemTealColor : UIColor.systemOrangeColor;
            [self.page addSubview:tile];
        }
    [scroll addSubview:self.page];
    scroll.contentSize = self.page.bounds.size;
    scroll.delegate = self;
    scroll.minimumZoomScale = .25;
    scroll.maximumZoomScale = 8;
    [self.window.rootViewController.view addSubview:scroll];
    UITapGestureRecognizer *two = [[UITapGestureRecognizer alloc] initWithTarget:self action:@selector(unexpected:)];
    two.numberOfTouchesRequired = 2;
    for (UIGestureRecognizer *g in @[
        [[UIPinchGestureRecognizer alloc] initWithTarget:self action:@selector(pinch:)],
        [[UIRotationGestureRecognizer alloc] initWithTarget:self action:@selector(rotate:)],
        [[UITapGestureRecognizer alloc] initWithTarget:self action:@selector(unexpected:)], two,
        [[UILongPressGestureRecognizer alloc] initWithTarget:self action:@selector(unexpected:)]]) {
        g.delegate = self;
        [scroll addGestureRecognizer:g];
    }
    [self.window makeKeyAndVisible];
    puts("zoom ready");
    fflush(stdout);
    return YES;
}
- (BOOL)gestureRecognizer:(UIGestureRecognizer *)g shouldRecognizeSimultaneouslyWithGestureRecognizer:(UIGestureRecognizer *)other {
    // Let the two pinches and the rotation run together. Leave tap and
    // long press in normal UIKit competition with continuous gestures:
    // the centroid of a perfectly symmetric pinch never moves.
    return ([g isKindOfClass:UIPinchGestureRecognizer.class] || [g isKindOfClass:UIRotationGestureRecognizer.class]) &&
           ([other isKindOfClass:UIPinchGestureRecognizer.class] || [other isKindOfClass:UIRotationGestureRecognizer.class]);
}
- (UIView *)viewForZoomingInScrollView:(UIScrollView *)scroll { return self.page; }
- (void)scrollViewDidZoom:(UIScrollView *)scroll {
    printf("zoom %.5f\n", scroll.zoomScale);
}
- (void)pinch:(UIPinchGestureRecognizer *)g {
    printf("pinch %ld %lu %.5f\n", (long)g.state, (unsigned long)g.numberOfTouches, g.scale);
}
- (void)rotate:(UIRotationGestureRecognizer *)g {
    printf("rotate %ld %lu %.5f\n", (long)g.state, (unsigned long)g.numberOfTouches, g.rotation);
}
- (void)unexpected:(UIGestureRecognizer *)g {
    printf("unexpected %s %lu\n", NSStringFromClass(g.class).UTF8String, (unsigned long)g.numberOfTouches);
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(ZoomDelegate.class)); }
}
