// Commits under an invisible ancestor still run. Revealing it must draw the
// latest descendant, and hiding the parent itself must erase its old pixels.
#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>
#ifdef TEST_HIDDEN_OVERLAY
#import <Metal/Metal.h>
#endif
#include <stdio.h>
#include <stdlib.h>

@interface VisibilityApp : UIResponder <UIApplicationDelegate>
@property(nonatomic,strong) UIWindow *window;
@end

@implementation VisibilityApp {
    CALayer *_parent, *_child, *_sibling, *_middle;
#ifdef TEST_HIDDEN_OVERLAY
    CAMetalLayer *_base, *_tile;
    UIScrollView *_viewport;
#ifdef TEST_DELAYED_TILE
    CALayer *_badge;
#endif
#endif
    unsigned _tick;
}
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *controller = [UIViewController new];
    self.window.rootViewController = controller;
    controller.view.backgroundColor = UIColor.whiteColor;
    CALayer *container = controller.view.layer;
#ifdef TEST_HIDDEN_OVERLAY
    _base = [CAMetalLayer layer];
    _base.frame = container.bounds;
    [container addSublayer:_base];
    _viewport = [[UIScrollView alloc] initWithFrame:container.bounds];
    _viewport.contentInsetAdjustmentBehavior = UIScrollViewContentInsetAdjustmentNever;
    _viewport.contentSize = CGSizeMake(780,844);
    _viewport.pagingEnabled = YES;
    _viewport.showsHorizontalScrollIndicator = NO;
    [controller.view addSubview:_viewport];
    container = _viewport.layer;
#endif
    _parent = [CALayer layer];
    _parent.frame = CGRectMake(60,150,120,120);
    _middle = [CALayer layer];
    _middle.frame = _parent.bounds;
    _child = [CALayer layer];
    _child.frame = _middle.bounds;
    _child.backgroundColor = UIColor.redColor.CGColor;
    [_middle addSublayer:_child];
    [_parent addSublayer:_middle];
    [container addSublayer:_parent];
    _sibling = [CALayer layer];
    _sibling.frame = CGRectMake(230,150,100,100);
    _sibling.backgroundColor = UIColor.blackColor.CGColor;
    [container addSublayer:_sibling];
#ifdef TEST_HIDDEN_OVERLAY
    _tile = [CAMetalLayer layer];
    _tile.frame = CGRectMake(30,300,80,80);
    [controller.view.layer addSublayer:_tile];
#ifdef TEST_DELAYED_TILE
    // A video container can have visible children before its first image.
    // Include a portion outside the unclipped parent.
    _badge = [CALayer layer];
    _badge.frame = CGRectMake(60,20,40,40);
    _badge.backgroundColor = UIColor.blueColor.CGColor;
    [_tile addSublayer:_badge];
#endif
#endif
    [self.window makeKeyAndVisible];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        [NSTimer scheduledTimerWithTimeInterval:0.09 target:self selector:@selector(step:) userInfo:nil repeats:YES];
    });
    return YES;
}
#ifdef TEST_HIDDEN_OVERLAY
- (void)publish:(CAMetalLayer *)layer color:(MTLClearColor)color {
    id<CAMetalDrawable> drawable = layer.nextDrawable;
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = drawable.texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = color;
    id<MTLCommandBuffer> cmd = [[layer.device newCommandQueue] commandBuffer];
    [[cmd renderCommandEncoderWithDescriptor:pass] endEncoding];
    [cmd presentDrawable:drawable];
    [cmd commit];
    [cmd waitUntilCompleted];
}
- (void)applicationDidBecomeActive:(UIApplication *)app {
    _base.device = MTLCreateSystemDefaultDevice();
    _base.drawableSize = CGSizeMake(390,844);
    _tile.device = _base.device;
    _tile.drawableSize = CGSizeMake(80,80);
    [self publish:_base color:MTLClearColorMake(1,1,0,1)];
#ifndef TEST_DELAYED_TILE
    [self publish:_tile color:MTLClearColorMake(1,1,1,1)];
#endif
}
#endif
- (void)step:(NSTimer *)timer {
#ifdef TEST_DELAYED_TILE
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    switch (++_tick) {
        case 1: _sibling.backgroundColor = UIColor.greenColor.CGColor; break;
        case 2: _tile.masksToBounds = YES; break;
        case 3: _tile.masksToBounds = NO; break;
        case 4: [self publish:_tile color:MTLClearColorMake(1,0,0,1)]; break;
        case 5: _badge.backgroundColor = UIColor.blackColor.CGColor; break;
        case 6:
            // Unsupported by the direct UNORM snapshot path. Preserve the
            // real image in the software compositor.
            _tile.pixelFormat = MTLPixelFormatBGRA8Unorm_sRGB;
            [self publish:_tile color:MTLClearColorMake(0,1,0,1)];
            break;
        case 7:
            _tile.pixelFormat = MTLPixelFormatBGRA8Unorm;
            [self publish:_tile color:MTLClearColorMake(1,0,0,1)];
            break;
        case 8: [_tile removeFromSuperlayer]; break;
        case 12: puts("PASS delayed tile"); exit(0);
    }
    [CATransaction commit];
    [CATransaction flush];
#else
    if (++_tick == 45) {
        puts("PASS hidden commits, reveals, reparenting and removal");
        exit(0);
    }
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    if (_tick == 1) _parent.hidden = YES;
    if (_tick == 14) _parent.hidden = NO;
    if (_tick == 16) _parent.opacity = 0;
    if (_tick == 29) _parent.opacity = 1;
    if (_tick == 7) _sibling.backgroundColor = UIColor.blueColor.CGColor;
#ifdef TEST_HIDDEN_OVERLAY
    if (_tick == 4) [self publish:_tile color:MTLClearColorMake(1,0,0,1)];
    if (_tick == 19) [self publish:_tile color:MTLClearColorMake(0,1,0,1)];
    if (_tick == 26) [self publish:_tile color:MTLClearColorMake(0,0,1,1)];
    if (_tick == 9) _viewport.contentOffset = CGPointMake(120,0);
    if (_tick == 11) _viewport.contentOffset = CGPointZero;
#endif
    if (_tick == 22) _sibling.backgroundColor = UIColor.redColor.CGColor;
    if (_tick == 31) _parent.hidden = YES;
    if (_tick == 33) {
        _child.backgroundColor = UIColor.blackColor.CGColor;
        _child.frame = _parent.frame;
        [_parent.superlayer addSublayer:_child];
    }
    if (_tick == 35) {
        [_middle addSublayer:_child];
        _child.frame = _middle.bounds;
        _child.backgroundColor = UIColor.greenColor.CGColor;
    }
    if (_tick == 37) {
        _child.backgroundColor = UIColor.redColor.CGColor;
        _parent.hidden = NO;
    }
    if (_tick == 39) [_child removeFromSuperlayer];
    if (_tick == 41) {
        [_middle addSublayer:_child];
        _child.backgroundColor = UIColor.greenColor.CGColor;
    }
    if ((_tick >= 2 && _tick <= 13) || (_tick >= 17 && _tick <= 28)) {
        UIColor *color = (_tick % 2) ? UIColor.greenColor : UIColor.blueColor;
        _child.backgroundColor = color.CGColor;
    }
    [CATransaction commit];
    [CATransaction flush];
#endif
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(VisibilityApp.class)); }
}
