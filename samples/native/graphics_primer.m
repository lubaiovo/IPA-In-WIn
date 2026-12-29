// System drawing exercises for --prepare-graphics. No application shaders.
#import <UIKit/UIKit.h>
#import <AVFoundation/AVFoundation.h>
#import <QuartzCore/QuartzCore.h>
#include <stdio.h>
#include <stdlib.h>

static void later(double seconds, dispatch_block_t block) {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(seconds * NSEC_PER_SEC)), dispatch_get_main_queue(), block);
}

static UIImage *tile(void) {
    UIGraphicsImageRenderer *r = [[UIGraphicsImageRenderer alloc] initWithSize:CGSizeMake(144, 74)];
    return [r imageWithActions:^(UIGraphicsImageRendererContext *c) {
        [UIColor.systemTealColor setFill];
        UIRectFill(CGRectMake(0, 0, 144, 74));
        CGContextSetBlendMode(c.CGContext, kCGBlendModeMultiply);
        [UIColor.systemYellowColor setFill];
        CGContextFillEllipseInRect(c.CGContext, CGRectMake(20, -15, 104, 104));
    }];
}

@interface Sheet : UIViewController
@property(nonatomic, strong) AVPlayerLayer *video;
@property(nonatomic, strong) UITextField *editor;
@property(nonatomic, strong) UIScrollView *scroll;
@property(nonatomic, strong) UIView *badge;
@end

@implementation Sheet
- (void)viewDidLoad {
    [super viewDidLoad];
    self.title = @"Palette";
    self.view.backgroundColor = UIColor.systemBackgroundColor;
    CGFloat w = self.view.bounds.size.width;
    NSURL *url = [NSBundle.mainBundle URLForResource:@"clip" withExtension:@"mp4"];
    self.video = [AVPlayerLayer playerLayerWithPlayer:[AVPlayer playerWithURL:url]];
    self.video.frame = CGRectMake(0, 100, w, 180);
    self.video.videoGravity = AVLayerVideoGravityResizeAspectFill;
    self.video.masksToBounds = YES;
    [self.view.layer addSublayer:self.video];
    [self.video.player play];

    UISegmentedControl *picker = [[UISegmentedControl alloc] initWithItems:@[@"Light", @"Dark"]];
    picker.frame = CGRectMake(16, 290, w-32, 32);
    picker.selectedSegmentIndex = 0;
    [self.view addSubview:picker];
    self.editor = [[UITextField alloc] initWithFrame:CGRectMake(16, 332, w-32, 36)];
    self.editor.borderStyle = UITextBorderStyleRoundedRect;
    self.editor.placeholder = @"Name";
    [self.view addSubview:self.editor];

    self.scroll = [[UIScrollView alloc] initWithFrame:CGRectMake(0, 378, w, 300)];
    self.scroll.contentSize = CGSizeMake(w, 1000);
    self.scroll.backgroundColor = UIColor.secondarySystemBackgroundColor;
    [self.view addSubview:self.scroll];
    CAGradientLayer *sky = [CAGradientLayer layer];
    sky.frame = CGRectMake(16, 0, w-32, 720);
    sky.colors = @[(id)UIColor.systemIndigoColor.CGColor, (id)UIColor.systemOrangeColor.CGColor];
    CAShapeLayer *mask = [CAShapeLayer layer];
    mask.frame = sky.bounds;
    mask.path = [UIBezierPath bezierPathWithRoundedRect:sky.bounds cornerRadius:32].CGPath;
    sky.mask = mask;
    [self.scroll.layer addSublayer:sky];
    UIImage *picture = tile();
    for (int i=0; i<7; ++i) {
        UIImageView *image = [[UIImageView alloc] initWithImage:picture];
        image.frame = CGRectMake(36, 16+i*98, 144, 74);
        image.layer.cornerRadius = 18;
        image.clipsToBounds = YES;
        [self.scroll addSubview:image];
    }
    self.badge = [[UIVisualEffectView alloc] initWithEffect:[UIBlurEffect effectWithStyle:UIBlurEffectStyleSystemMaterial]];
    self.badge.frame = CGRectMake(60, 46, 180, 82);
    self.badge.layer.cornerRadius = 20;
    self.badge.clipsToBounds = YES;
    [self.scroll addSubview:self.badge];
    UIView *caption = [[UIView alloc] initWithFrame:CGRectMake(194, 145, 122, 93)];
    caption.layer.cornerRadius = 22;
    caption.clipsToBounds = YES;
    caption.backgroundColor = [UIColor colorWithWhite:0 alpha:.6];
    UILabel *label = [[UILabel alloc] initWithFrame:CGRectMake(0, 18, 122, 48)];
    label.backgroundColor = UIColor.systemOrangeColor;
    label.text = @"Contrast";
    label.textAlignment = NSTextAlignmentCenter;
    [caption addSubview:label];
    [self.scroll addSubview:caption];
}

- (void)viewDidAppear:(BOOL)animated {
    [super viewDidAppear:animated];
    fprintf(stderr, "graphics primer transition\n");
    [UIView animateWithDuration:.6 delay:0 usingSpringWithDamping:.64 initialSpringVelocity:1 options:0 animations:^{
        self.badge.transform = CGAffineTransformMakeTranslation(44, 104);
    } completion:^(BOOL finished) {
        [self.scroll setContentOffset:CGPointMake(0, 124) animated:YES];
        later(.6, ^{
            if (!self.video.readyForDisplay) exit(7);
            [self.video.player pause];
            BOOL focus = [self.editor becomeFirstResponder];
            fprintf(stderr, "graphics primer video ready, keyboard focus %d\n", focus);
            later(.85, ^{
                [self.editor resignFirstResponder];
                later(.5, ^{
                    UIAlertController *alert = [UIAlertController alertControllerWithTitle:@"Palette" message:@"Save these colors?"
                        preferredStyle:UIAlertControllerStyleAlert];
                    [alert addAction:[UIAlertAction actionWithTitle:@"Save" style:UIAlertActionStyleDefault handler:nil]];
                    UITabBarController *tabs = [UITabBarController new];
                    UIViewController *primary = [UIViewController new];
                    primary.view.backgroundColor = UIColor.systemBackgroundColor;
                    primary.title = @"Colors";
                    UIViewController *other = [UIViewController new];
                    other.title = @"Library";
                    tabs.viewControllers = @[primary, other];
                    [self presentViewController:tabs animated:YES completion:^{
                        [primary presentViewController:alert animated:YES completion:^{
                            later(.5, ^{ fprintf(stderr, "graphics primer finished\n"); exit(0); });
                        }];
                    }];
                });
            });
        });
    }];
}
@end

@interface Swatches : UIViewController
@end
@implementation Swatches
- (void)viewDidLoad {
    [super viewDidLoad];
    self.title = @"Swatches";
    self.view.backgroundColor = UIColor.systemBackgroundColor;
    UIImage *picture = tile();
    for (int i=0; i<4; ++i) {
        UIView *paper = [[UIView alloc] initWithFrame:CGRectMake(32, 140+112*i, 295, 90)];
        paper.backgroundColor = UIColor.secondarySystemBackgroundColor;
        paper.layer.cornerRadius = 16;
        paper.layer.shadowOpacity = .35;
        paper.layer.shadowRadius = 6;
        paper.layer.shadowOffset = CGSizeMake(0, 4);
        [self.view addSubview:paper];
        UIImageView *chip = [[UIImageView alloc] initWithImage:picture];
        chip.frame = CGRectMake(8, 8, i % 2 ? 100 : 144, 74);
        chip.contentMode = UIViewContentModeScaleAspectFill;
        chip.layer.cornerRadius = 12;
        chip.clipsToBounds = YES;
        [paper addSubview:chip];
        UILabel *name = [[UILabel alloc] initWithFrame:CGRectMake(166, 12, 112, 60)];
        name.text = [NSString stringWithFormat:@"Tint %d", i+1];
        if (i % 2) {
            name.backgroundColor = [UIColor colorWithWhite:0 alpha:.6];
            name.textColor = UIColor.whiteColor;
        }
        [paper addSubview:name];
    }
}
- (void)viewDidAppear:(BOOL)animated {
    [super viewDidAppear:animated];
    later(.55, ^{
        Sheet *sheet = [Sheet new];
        sheet.hidesBottomBarWhenPushed = YES;
        [self.navigationController pushViewController:sheet animated:YES];
    });
}
@end

@interface Primer : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation Primer
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UINavigationController *nav = [[UINavigationController alloc] initWithRootViewController:[Swatches new]];
    self.window.rootViewController = nav;
    [self.window makeKeyAndVisible];
    return YES;
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(Primer.class)); }
}
