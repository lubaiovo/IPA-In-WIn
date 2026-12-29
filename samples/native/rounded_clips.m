// Pills with continuous corners: opaque, half a point off the pixels and translucent, clipping a label, and both.
// Core Animation covers a clipped, translucent layer in several passes that each have to see what the one before wrote.
#import <UIKit/UIKit.h>

@interface Delegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@end

static void pill(UIView *parent, CGRect frame, bool clips, double alpha) {
    UIView *view = [[UIView alloc] initWithFrame:frame];
    view.backgroundColor = [UIColor colorWithRed:.26 green:.43 blue:1 alpha:1];
    view.layer.cornerRadius = frame.size.height / 2;
    view.layer.cornerCurve = kCACornerCurveContinuous;
    view.clipsToBounds = clips;
    view.alpha = alpha;
    if (clips) {
        UILabel *label = [[UILabel alloc] initWithFrame:view.bounds];
        label.text = @"text";
        label.textAlignment = NSTextAlignmentCenter;
        [view addSubview:label];
    }
    [parent addSubview:view];
}

@implementation Delegate
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *controller = [UIViewController new];
    UIView *view = controller.view;
    view.backgroundColor = UIColor.whiteColor;
    // tests/verify_rounded_clips.py knows these places.
    static const double heights[] = {50, 40, 33, 60, 76, 90};
    double y = 60;
    for (int row = 0; row < 6; ++row) {
        for (int column = 0; column < 4; ++column)
            pill(view, CGRectMake(6 + column * 96, y + (column == 1 ? .4 : 0), 90, heights[row]), column > 1, column % 2 ? .7 : 1);
        y += heights[row] + 12;
    }
    for (int row = 0; row < 3; ++row) pill(view, CGRectMake(32, y + row * 62, 326, 50), row > 0, row == 2 ? .5 : 1);
    self.window.rootViewController = controller;
    [self.window makeKeyAndVisible];
    return YES;
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, @"Delegate"); }
}
