// A sparse update in a window with many ordinary layers. Compare the RGB
// frame hashes and the order of the completion markers between runs. Keep
// tracing and readback off for timing. The two observers bracket present()
// in CAContext.m, after the explicit flush of each change.
#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>
#include <limits.h>
#include <stdio.h>

static unsigned pending;
static CFTimeInterval start, flushed, presenting;

static void completed(const char *name) {
    printf("%s complete\n", name);
#ifdef SCAN_BENCH
    dispatch_async(dispatch_get_main_queue(), ^{
        static unsigned count;
        if (++count == 2) exit(0);
    });
#endif
}

static void measure(CFRunLoopObserverRef observer, CFRunLoopActivity activity, void *info) {
    if (!pending) return;
    CFTimeInterval now = CACurrentMediaTime();
    if (CFRunLoopObserverGetOrder(observer) < INT_MAX) {
        presenting = now;
        return;
    }
    printf("scan %u flush_us=%.1f present_us=%.1f total_us=%.1f\n",pending,
           (flushed-start)*1e6,(now-presenting)*1e6,(now-start)*1e6);
    pending = 0;
}

@interface ScanApp : UIResponder <UIApplicationDelegate>
@property(nonatomic,strong) UIWindow *window;
@end

@implementation ScanApp {
    CALayer *_cell, *_row, *_other;
    unsigned _step;
}
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *controller = [UIViewController new];
    self.window.rootViewController = controller;
    controller.view.backgroundColor = UIColor.whiteColor;
    for (unsigned y = 0; y < 32; ++y) {
        CALayer *row = [CALayer layer];
        row.frame = CGRectMake(8,100+16*y,320,16);
        [controller.view.layer addSublayer:row];
        for (unsigned x = 0; x < 32; ++x) {
            CALayer *cell = [CALayer layer];
            cell.frame = CGRectMake(10*x,0,9,14);
            cell.backgroundColor = UIColor.grayColor.CGColor;
            [row addSublayer:cell];
            if (y == 5 && x == 8) { _row = row; _cell = cell; }
        }
        if (y == 6) _other = row;
    }
    [self.window makeKeyAndVisible];
    for (CFIndex order = INT_MAX-1; order <= (CFIndex)INT_MAX+1; order += 2) {
        CFRunLoopObserverRef observer = CFRunLoopObserverCreate(NULL,kCFRunLoopBeforeWaiting,true,order,measure,NULL);
        CFRunLoopAddObserver(CFRunLoopGetMain(),observer,kCFRunLoopCommonModes);
        CFRelease(observer);
    }
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC),dispatch_get_main_queue(),^{
        [NSTimer scheduledTimerWithTimeInterval:0.04 target:self selector:@selector(step:) userInfo:nil repeats:YES];
    });
    return YES;
}
- (void)step:(NSTimer *)timer {
    if (pending) return;
    unsigned step = ++_step;
    start = CACurrentMediaTime();
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    _cell.backgroundColor = (step & 1 ? UIColor.redColor : UIColor.blueColor).CGColor;
    if (step == 121) _row.hidden = YES;
    if (step == 123) _row.hidden = NO;
    if (step == 124) [_other addSublayer:_cell];
    if (step == 125) {
        [_row addSublayer:_cell];
        [timer invalidate];
        [CATransaction setCompletionBlock:^{ completed("outer"); }];
        [CATransaction begin];
        [CATransaction setCompletionBlock:^{ completed("inner"); }];
        CABasicAnimation *move = [CABasicAnimation animationWithKeyPath:@"position.x"];
        move.fromValue = @10;
        move.duration = 0.4;
        [_cell addAnimation:move forKey:@"move"];
        [CATransaction commit];
    }
    [CATransaction commit];
    [CATransaction flush];
    flushed = CACurrentMediaTime();
    pending = step;
}
@end

int main(int argc, char **argv) {
    setvbuf(stdout,NULL,_IOLBF,0);
    @autoreleasepool { return UIApplicationMain(argc,argv,nil,NSStringFromClass(ScanApp.class)); }
}
