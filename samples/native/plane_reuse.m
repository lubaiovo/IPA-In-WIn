// A paused Metal base with ordinary content in a second, clipped branch.
// Moving a sibling between planes must not move the reused bitmap. Changing
// the ancestor clip or a descendant must change the visible pixels.
#import <UIKit/UIKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <stdio.h>
#include <stdlib.h>

@interface ReuseApp : UIResponder <UIApplicationDelegate>
@property(nonatomic,strong) UIWindow *window;
@end

@implementation ReuseApp {
    CAMetalLayer *_base, *_upper;
    CALayer *_clip, *_group, *_fill, *_cross;
    unsigned _step;
}
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)opts {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *vc = [UIViewController new];
    self.window.rootViewController = vc;
    _clip = [CALayer layer];
    _clip.frame = vc.view.bounds;
    _clip.masksToBounds = YES;
    [vc.view.layer addSublayer:_clip];
    _base = [CAMetalLayer layer];
    _base.frame = vc.view.bounds;
    [_clip addSublayer:_base];
    [self.window makeKeyAndVisible];
    return YES;
}
- (void)applicationDidBecomeActive:(UIApplication *)app {
    _base.device = MTLCreateSystemDefaultDevice();
    _base.drawableSize = CGSizeMake(390,844);
    id<CAMetalDrawable> drawable = _base.nextDrawable;
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = drawable.texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0,0,1,1);
    id<MTLCommandBuffer> cmd = [[_base.device newCommandQueue] commandBuffer];
    [[cmd renderCommandEncoderWithDescriptor:pass] endEncoding];
    [cmd presentDrawable:drawable];
    [cmd commit];
    [cmd waitUntilCompleted];
    [self advance];
}
- (void)advance {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,400*NSEC_PER_MSEC),dispatch_get_main_queue(),^{
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        switch (++_step) {
        case 1:
            _group = [CALayer layer];
            _group.frame = CGRectMake(0,0,120,120);
            _fill = [CALayer layer];
            _fill.frame = _group.bounds;
            _fill.backgroundColor = UIColor.redColor.CGColor;
            [_group addSublayer:_fill];
            [_clip addSublayer:_group];
            break;
        case 2:
            _cross = [CALayer layer];
            _cross.frame = CGRectMake(60,0,100,100);
            _cross.backgroundColor = UIColor.greenColor.CGColor;
            [_clip insertSublayer:_cross below:_group];
            break;
        case 3: [_clip insertSublayer:_cross above:_group]; break;
        case 4: _clip.cornerRadius = 80; break;
        case 5: _fill.backgroundColor = UIColor.yellowColor.CGColor; break;
        case 6: _cross.hidden = YES; break;
        case 7: _clip.cornerRadius = 0; break;
        case 8: _group.position = CGPointMake(110,60); break;
        case 9: [_fill removeFromSuperlayer]; break;
        case 10: _fill.backgroundColor = UIColor.redColor.CGColor; [_group addSublayer:_fill]; break;
        case 11: _cross.hidden = NO; break;
        case 12: _clip.position = CGPointMake(205,422); break;
        case 13: {
            _clip.position = CGPointMake(195,422);
            _upper = [CAMetalLayer layer];
            _upper.frame = CGRectMake(0,0,100,100);
            _upper.masksToBounds = YES;
            _upper.cornerRadius = 40;
            _upper.device = _base.device;
            _upper.drawableSize = CGSizeMake(100,100);
            [_clip addSublayer:_upper];
            id<CAMetalDrawable> tile = _upper.nextDrawable;
            MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = tile.texture;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            pass.colorAttachments[0].clearColor = MTLClearColorMake(1,1,1,1);
            id<MTLCommandBuffer> cmd = [[_base.device newCommandQueue] commandBuffer];
            [[cmd renderCommandEncoderWithDescriptor:pass] endEncoding];
            [cmd presentDrawable:tile];
            [cmd commit];
            [cmd waitUntilCompleted];
            break;
        }
        case 14: _upper.cornerRadius = 0; break;
        case 15: _upper.cornerRadius = 40; break;
        case 16: [_upper removeFromSuperlayer]; break;
        default: puts("plane changes complete"); exit(0);
        }
        [CATransaction commit];
        [self advance];
    });
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc,argv,nil,NSStringFromClass(ReuseApp.class)); }
}
