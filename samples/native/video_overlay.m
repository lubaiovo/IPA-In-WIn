// AVPlayer over a static Metal drawable. No app display link drives the
// movie. One unrelated sibling commit must not drop the playing queue.
#import <AVFoundation/AVFoundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <UIKit/UIKit.h>
#include <stdio.h>

@interface VideoOverlay : UIResponder <UIApplicationDelegate>
@property(nonatomic,strong) UIWindow *window;
@property(nonatomic,strong) CAMetalLayer *background;
@property(nonatomic,strong) AVPlayer *player;
@property(nonatomic,strong) AVPlayerLayer *video;
@property(nonatomic,strong) CALayer *marker;
@end

@implementation VideoOverlay
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *controller = [UIViewController new];
    self.window.rootViewController = controller;
    self.background = [CAMetalLayer layer];
    self.background.frame = controller.view.bounds;
    self.background.device = MTLCreateSystemDefaultDevice();
    self.background.drawableSize = CGSizeMake(390,844);
    self.background.pixelFormat = MTLPixelFormatBGRA8Unorm;
    [controller.view.layer addSublayer:self.background];
    [self.window makeKeyAndVisible];
    return YES;
}

- (void)applicationDidBecomeActive:(UIApplication *)app {
    if (self.player) return;
    id<CAMetalDrawable> drawable = self.background.nextDrawable;
    id<MTLCommandBuffer> cmd = [[self.background.device newCommandQueue] commandBuffer];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = drawable.texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0,0,1,1);
    [[cmd renderCommandEncoderWithDescriptor:pass] endEncoding];
    [cmd presentDrawable:drawable];
    [cmd commit];
    [cmd waitUntilCompleted];
    NSString *path = NSProcessInfo.processInfo.environment[@"VIDEO_PATH"];
    if (!path) exit(2);
    self.player = [AVPlayer playerWithURL:[NSURL fileURLWithPath:path]];
    self.player.muted = YES;
    self.video = [AVPlayerLayer playerLayerWithPlayer:self.player];
    self.video.frame = CGRectMake(95,322,200,200);
    self.marker = [CALayer layer];
    self.marker.frame = CGRectMake(40,100,40,40);
    self.marker.backgroundColor = UIColor.redColor.CGColor;
    [self.background.superlayer addSublayer:self.video];
    [self.background.superlayer addSublayer:self.marker];
    [self.player play];
    [self performSelector:@selector(checkMovie) withObject:nil afterDelay:0.25];
}

- (void)checkMovie {
    const double time = CMTimeGetSeconds(self.player.currentTime);
    if (self.player.currentItem.status == AVPlayerItemStatusFailed) exit(3);
    if (!self.video.readyForDisplay || !(time >= 1)) {
        [self performSelector:@selector(checkMovie) withObject:nil afterDelay:0.25];
        return;
    }
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    self.marker.backgroundColor = UIColor.greenColor.CGColor;
    [CATransaction commit];
    printf("video marker changed %.3f\n",time); fflush(stdout);
    [self performSelector:@selector(clearMovie) withObject:nil afterDelay:2];
}

- (void)clearMovie {
    printf("video removed %.3f\n",CMTimeGetSeconds(self.player.currentTime)); fflush(stdout);
    [self.video removeFromSuperlayer];
    [self.marker removeFromSuperlayer];
    [self performSelector:@selector(finish) withObject:nil afterDelay:1];
}

- (void)finish { puts("video overlay complete"); exit(0); }
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc,argv,nil,NSStringFromClass(VideoOverlay.class)); }
}
