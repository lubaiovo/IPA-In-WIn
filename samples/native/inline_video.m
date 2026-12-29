// An AVPlayerLayer in a scrolling list: the render-slot video is drawn by the
// GPU with the window, and the screen keeps its rate while it plays.
#import <AVFoundation/AVFoundation.h>
#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIKit.h>
@interface FeedApp : UIResponder <UIApplicationDelegate>
@property (nonatomic, strong) UIWindow *window;
@property (nonatomic, strong) AVPlayer *player;
@property (nonatomic, strong) UIScrollView *scroll;
@end
@implementation FeedApp { unsigned _ticks, _late; CFTimeInterval _last; double _worst; BOOL _moving; double _phase; }
- (void)tick:(CADisplayLink *)l {
    CFTimeInterval now = CACurrentMediaTime();
    if (_last) { if (now - _last > 0.025) ++_late; _worst = MAX(_worst, now - _last); }
    _last = now; ++_ticks;
    if (_moving) { _phase += 0.02; self.scroll.contentOffset = CGPointMake(0, 200 + 180 * sin(_phase)); }
}
- (void)report:(NSString *)what { printf("%s: %u ticks in 4 s, %u late, worst %.0f ms, time %.2f rate %.1f\n", what.UTF8String, _ticks, _late, _worst * 1000, CMTimeGetSeconds(self.player.currentTime), self.player.rate); _ticks = _late = 0; _worst = 0; }
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)o {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *c = [UIViewController new]; c.view.backgroundColor = UIColor.whiteColor;
    self.scroll = [[UIScrollView alloc] initWithFrame:c.view.bounds]; self.scroll.contentSize = CGSizeMake(390, 4000); [c.view addSubview:self.scroll];
    for (int i = 0; i < 40; ++i) {
        UIView *card = [[UIView alloc] initWithFrame:CGRectMake(8 + (i % 2) * 190, 260 + (i / 2) * 190, 184, 180)];
        card.backgroundColor = [UIColor colorWithHue:i / 40.0 saturation:.3 brightness:1 alpha:1]; card.layer.cornerRadius = 10; card.clipsToBounds = YES;
        UILabel *t = [[UILabel alloc] initWithFrame:CGRectMake(8, 120, 168, 50)]; t.numberOfLines = 2; t.text = @"正品电热水袋 新款充电防爆 限时优惠"; [card addSubview:t]; [self.scroll addSubview:card];
    }
    self.window.rootViewController = c; [self.window makeKeyAndVisible];
    [[CADisplayLink displayLinkWithTarget:self selector:@selector(tick:)] addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    dispatch_after(dispatch_time(0, 1000000000ll), dispatch_get_main_queue(), ^{ self->_ticks = self->_late = 0; self->_worst = 0; self->_moving = YES; });
    dispatch_after(dispatch_time(0, 5000000000ll), dispatch_get_main_queue(), ^{ [self report:@"no video, scrolling"]; self->_moving = NO;
        self.player = [AVPlayer playerWithURL:[NSURL fileURLWithPath:NSProcessInfo.processInfo.environment[@"VIDEO_PATH"]]]; self.player.muted = YES; self.player.actionAtItemEnd = AVPlayerActionAtItemEndNone;
        [NSNotificationCenter.defaultCenter addObserverForName:AVPlayerItemDidPlayToEndTimeNotification object:nil queue:nil usingBlock:^(NSNotification *n) { [self.player seekToTime:kCMTimeZero]; }];
        AVPlayerLayer *v = [AVPlayerLayer playerLayerWithPlayer:self.player]; v.frame = CGRectMake(8, 20, 374, 230); v.cornerRadius = 12; v.masksToBounds = YES; v.backgroundColor = UIColor.blackColor.CGColor; [self.scroll.layer addSublayer:v]; [self.player play]; });
    dispatch_after(dispatch_time(0, 8000000000ll), dispatch_get_main_queue(), ^{ self->_ticks = self->_late = 0; self->_worst = 0; });
    dispatch_after(dispatch_time(0, 12000000000ll), dispatch_get_main_queue(), ^{ [self report:@"video, still"]; self->_moving = YES; });
    dispatch_after(dispatch_time(0, 16000000000ll), dispatch_get_main_queue(), ^{ [self report:@"video, scrolling"]; exit(0); });
    return YES;
}
@end
int main(int argc, char **argv) { @autoreleasepool { setvbuf(stdout,0,_IONBF,0); return UIApplicationMain(argc,argv,nil,@"FeedApp"); } }
