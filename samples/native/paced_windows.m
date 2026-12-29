// A list that moves evenly beside a video, as on the page of a video App. The
// pictures of the video come from another thread, a little before the refresh
// of the display: they must not take the place of the step of the list. The
// host reads the times of the pictures ([gpu-windows] step=, WindowRenderer.m).
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <UIKit/UIKit.h>
#include <math.h>

@interface PacedView : UIView
@end
@implementation PacedView
+ (Class)layerClass { return CAMetalLayer.class; }
@end

@interface PacedDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@property(nonatomic, strong) UIView *list;
@property(nonatomic, strong) dispatch_source_t video;
@property(nonatomic) CFTimeInterval first;
@end
@implementation PacedDelegate
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    self.window.backgroundColor = UIColor.whiteColor;
    [self.window makeKeyAndVisible];
    PacedView *view = [[PacedView alloc] initWithFrame:CGRectMake(0, 60, 320, 180)];
    self.list = [[UIView alloc] initWithFrame:CGRectMake(20, 300, 200, 60)];
    self.list.backgroundColor = UIColor.systemBlueColor;
    [self.window.rootViewController.view addSubview:view];
    [self.window.rootViewController.view addSubview:self.list];
    CAMetalLayer *layer = (CAMetalLayer *)view.layer;
    layer.device = MTLCreateSystemDefaultDevice();
    layer.drawableSize = CGSizeMake(320, 180);
    id<MTLCommandQueue> queue = [layer.device newCommandQueue];
    const double refresh = 1.0 / 60, now = CACurrentMediaTime();
    self.video = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0));
    // A ninth of a refresh before every second one.
    const double start = (floor(now / refresh) + 2 - 1.0 / 9) * refresh - now;
    dispatch_source_set_timer(self.video, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(start * NSEC_PER_SEC)), (uint64_t)(2 * refresh * NSEC_PER_SEC), 0);
    __block unsigned count = 0;
    dispatch_source_set_event_handler(self.video, ^{ @autoreleasepool {
        id<CAMetalDrawable> drawable = [layer nextDrawable];
        if (!drawable) return;
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = drawable.texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake((++count & 31) / 31.0, 0.3, 0.6, 1);
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        [[commands renderCommandEncoderWithDescriptor:pass] endEncoding];
        [commands presentDrawable:drawable];
        [commands commit];
    } });
    dispatch_resume(self.video);
    [[CADisplayLink displayLinkWithTarget:self selector:@selector(step:)] addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    return YES;
}
- (void)step:(CADisplayLink *)link {
    if (!self.first) self.first = link.timestamp;
    const double t = link.timestamp - self.first;
    self.list.center = CGPointMake(120, 330 + fmod(t * 200, 360));
    if (t < 6) return;
    puts("PASS paced windows");
    fflush(stdout);
    exit(0);
}
@end
int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(PacedDelegate.class)); }
}
