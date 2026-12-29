// Compare clipped draws to the original entire RGBA window. A stationary
// translucent sibling crosses the scrolling content; a distant material
// moves into the damage and must sample the changing background again.
#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>
#include <stdio.h>
#include <stdlib.h>

@interface RegionApp : UIResponder <UIApplicationDelegate>
@property(nonatomic,strong) UIWindow *window;
@end

@implementation RegionApp {
    CALayer *_clip, *_stripe, *_other, *_shade;
    UIVisualEffectView *_blur;
    unsigned _step;
}
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *vc = [UIViewController new];
    self.window.rootViewController = vc;
    vc.view.backgroundColor = UIColor.whiteColor;
    CALayer *root = vc.view.layer;
    for (unsigned i=0; i<80; ++i) {
        CALayer *block = [CALayer layer];
        block.frame = CGRectMake((i%8)*49, (i/8)*85, 46, 82);
        block.backgroundColor = [UIColor colorWithRed:0.2 green:(i%5)*0.16 blue:0.7 alpha:0.56].CGColor;
        block.cornerRadius = 9;
        [root addSublayer:block];
    }
    _clip = [CALayer layer];
    _clip.frame = CGRectMake(42.333,112.666,190.333,52.666);
    _clip.backgroundColor = UIColor.greenColor.CGColor;
    _clip.masksToBounds = YES;
    _clip.cornerRadius = 7;
    [root addSublayer:_clip];
    _stripe = [CALayer layer];
    _stripe.frame = CGRectMake(-21,-18,115,120);
    _stripe.backgroundColor = UIColor.redColor.CGColor;
    [_clip addSublayer:_stripe];
    _shade = [CALayer layer];
    _shade.frame = CGRectMake(70,89,140,58);
    _shade.backgroundColor = [UIColor colorWithWhite:0.15 alpha:0.32].CGColor;
    [root addSublayer:_shade];
    _other = [CALayer layer];
    _other.frame = CGRectMake(280,480,52,60);
    _other.backgroundColor = UIColor.blackColor.CGColor;
    [root addSublayer:_other];
    if (!getenv("TEST_PLAIN_REGION")) {
        _blur = [[UIVisualEffectView alloc] initWithEffect:[UIBlurEffect effectWithStyle:UIBlurEffectStyleLight]];
        _blur.frame = CGRectMake(0,690,390,76);
        [vc.view addSubview:_blur];
    }
    [self.window makeKeyAndVisible];
    [self advance];
    return YES;
}
- (void)advance {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 360*NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        ++_step;
        CGRect bounds = _clip.bounds;
        bounds.origin.x = (_step%5)*13.333;
        _clip.bounds = bounds;
        switch (_step) {
            case 3: _stripe.backgroundColor = UIColor.blueColor.CGColor; break;
            case 4: _stripe.hidden = YES; break;
            case 5: _stripe.hidden = NO; break;
            case 6: _clip.position = CGPointMake(236,238); break;
            case 8: _other.backgroundColor = UIColor.yellowColor.CGColor; break;
            case 10: _clip.shadowOpacity = .6; break;
            case 11: _clip.shadowOpacity = 0; break;
            case 13: _blur.frame = CGRectMake(90,190,260,100); break;
            case 16: _clip.masksToBounds = NO; break;
            case 17: _clip.masksToBounds = YES; break;
            case 18: _blur.frame = CGRectMake(0,690,390,76); break;
            case 20: [_stripe removeFromSuperlayer]; break;
            case 21: [_clip addSublayer:_stripe]; break;
            case 22: _shade.hidden = YES; break;
            case 23: _shade.hidden = NO; break;
            case 25: puts("software region sequence complete"); exit(0);
        }
        [CATransaction commit];
        [self advance];
    });
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc,argv,nil,NSStringFromClass([RegionApp class])); }
}
