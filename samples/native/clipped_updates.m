// A clipped scrolling container, a nested offscreen branch, a visible
// sibling and a child that extends outside an unclipped parent. All updates
// go through real QuartzCore commits. The parent can move or reveal a child
// in the same transaction as an update to the clipped branch.
#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>
#include <stdlib.h>
#include <stdio.h>

@interface ClipApp : UIResponder <UIApplicationDelegate>
@property(nonatomic,strong) UIWindow *window;
@end

@implementation ClipApp {
    CALayer *_viewport, *_cell, *_content, *_sibling;
    unsigned _step;
}
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)opts {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *vc = [UIViewController new];
    self.window.rootViewController = vc;
    vc.view.backgroundColor = UIColor.whiteColor;
    _viewport = [CALayer layer];
    _viewport.frame = CGRectMake(40,100,140,180);
    _viewport.masksToBounds = YES;
    _viewport.backgroundColor = UIColor.blackColor.CGColor;
    _cell = [CALayer layer];
    _cell.frame = CGRectMake(20,250,90,90);
    _cell.masksToBounds = YES;
    _content = [CALayer layer];
    _content.frame = _cell.bounds;
    _content.backgroundColor = UIColor.redColor.CGColor;
    [_cell addSublayer:_content];
    [_viewport addSublayer:_cell];
    [vc.view.layer addSublayer:_viewport];
    _sibling = [CALayer layer];
    _sibling.frame = CGRectMake(230,140,90,90);
    _sibling.backgroundColor = UIColor.redColor.CGColor;
    [vc.view.layer addSublayer:_sibling];
    [self.window makeKeyAndVisible];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC),dispatch_get_main_queue(),^{
        [NSTimer scheduledTimerWithTimeInterval:.16 target:self selector:@selector(next:) userInfo:nil repeats:YES];
    });
    return YES;
}
- (void)next:(NSTimer *)timer {
    if (++_step == 39) {
        puts("PASS clipped descendants, reveal, overflow and joint updates");
        exit(0);
    }
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    if (_step <= 6 || (_step>=11 && _step<=16) || (_step>=24 && _step<=28))
        _content.backgroundColor = ((_step & 1) ? UIColor.blueColor : UIColor.greenColor).CGColor;
    if (_step == 3) _sibling.backgroundColor = UIColor.blueColor.CGColor;
    if (_step == 7) _viewport.bounds = CGRectMake(0,210,140,180);
    if (_step == 8) _content.backgroundColor = UIColor.redColor.CGColor;
    if (_step == 9) _viewport.bounds = CGRectMake(0,0,140,180);
    if (_step == 10) _cell.frame = CGRectMake(20,1000,90,90);
    if (_step == 14) _sibling.backgroundColor = UIColor.greenColor.CGColor;
    if (_step == 17) {
        _content.backgroundColor = UIColor.redColor.CGColor;
        _cell.frame = CGRectMake(20,40,90,90);
    }
    if (_step == 18) {
        _cell.frame = CGRectMake(20,250,90,90);
        _cell.masksToBounds = NO;
        _content.frame = CGRectMake(0,-210,90,90);
    }
    if (_step == 19) _content.backgroundColor = UIColor.blueColor.CGColor;
    if (_step == 20) _cell.masksToBounds = YES;
    if (_step == 21) _content.frame = _cell.bounds;
    if (_step == 22) _viewport.masksToBounds = NO;
    if (_step == 23) _viewport.masksToBounds = YES;
    if (_step == 29) {
        _viewport.bounds = CGRectMake(0,210,140,180);
        _content.backgroundColor = UIColor.blueColor.CGColor;
    }
    if (_step == 30) [_cell removeFromSuperlayer];
    if (_step == 31) {
        _viewport.bounds = CGRectMake(0,0,140,180);
        _cell.frame = CGRectMake(20,179,90,90);
        [_viewport addSublayer:_cell];
    }
    if (_step == 32) _content.backgroundColor = UIColor.redColor.CGColor;
    if (_step == 33) {
        _cell.frame = CGRectMake(20,250,90,90);
        _viewport.sublayerTransform = CATransform3DMakeTranslation(0,-210,0);
    }
    if (_step == 34) _content.backgroundColor = UIColor.blueColor.CGColor;
    if (_step == 35) _viewport.sublayerTransform = CATransform3DIdentity;
    if (_step == 36) _cell.frame = CGRectMake(139,40,90,90);
    if (_step == 37) _content.backgroundColor = UIColor.greenColor.CGColor;
    if (_step == 38) [_cell removeFromSuperlayer];
    [CATransaction commit];
    [CATransaction flush];
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc,argv,nil,NSStringFromClass(ClipApp.class)); }
}
