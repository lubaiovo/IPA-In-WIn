// Nested container paints below a live drawable. A small independent
// sibling changes repeatedly, followed by actual changes to the containers.
#import <UIKit/UIKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <stdio.h>
#include <stdlib.h>

@interface PaintApp : UIResponder <UIApplicationDelegate>
@property(nonatomic,strong) UIWindow *window;
@end

@implementation PaintApp {
    CAMetalLayer *_base, *_tile;
    CALayer *_outer, *_inner, *_chip, *_clip;
    unsigned _step;
}
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *controller = [UIViewController new];
    self.window.rootViewController = controller;
    CALayer *root = controller.view.layer;
    _base = [CAMetalLayer layer];
    _base.frame = root.bounds;
    [root addSublayer:_base];
    _clip = [CALayer layer];
    _clip.frame = root.bounds;
    _clip.masksToBounds = YES;
    [root addSublayer:_clip];
    CALayer *parent = _clip;
    for (unsigned i = 0; i < 5; ++i) {
        CALayer *panel = [CALayer layer];
        panel.frame = CGRectInset(parent.bounds, 10, 10);
        panel.backgroundColor = (i % 2 ? UIColor.greenColor : UIColor.whiteColor).CGColor;
        [parent addSublayer:panel];
        if (!i) _outer = panel;
        parent = panel;
    }
    _inner = parent;
    _tile = [CAMetalLayer layer];
    _tile.frame = CGRectMake(70,90,40,40);
    [_inner addSublayer:_tile];
    _chip = [CALayer layer];
    _chip.frame = CGRectMake(30,40,16,16);
    _chip.backgroundColor = UIColor.redColor.CGColor;
    [_inner addSublayer:_chip];
#ifdef TEST_BITMAP_REFRESH
    _inner.masksToBounds = YES;
    _inner.contents = [self picture:0];
#endif
    [self.window makeKeyAndVisible];
    return YES;
}
#ifdef TEST_BITMAP_REFRESH
// Replacing the image with another allocation of identical bytes must be
// harmless. A later difference only in the very last pixel must survive.
- (id)picture:(unsigned)which {
    const size_t w = 870, h = 2232;
    NSMutableData *data = [NSMutableData dataWithLength:w*h*4];
    uint8_t *b = data.mutableBytes;
    memset(b,255,w*h*4);
    if (which) {
        size_t at = which == 1 ? w*h-1 : which == 2 ? 16384 : 0;
        b[4*at] = b[4*at+1] = 0;
    }
    CGDataProviderRef provider = CGDataProviderCreateWithCFData((__bridge CFDataRef)data);
    CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
    CGImageRef image = CGImageCreate(w,h,8,32,w*4,space,kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big,
                                     provider,NULL,false,kCGRenderingIntentDefault);
    CGColorSpaceRelease(space);
    CGDataProviderRelease(provider);
    return CFBridgingRelease(image);
}
#endif
- (void)publish:(CAMetalLayer *)layer color:(MTLClearColor)color {
    layer.device = MTLCreateSystemDefaultDevice();
    layer.drawableSize = layer.bounds.size;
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
    [self publish:_base color:MTLClearColorMake(0,0,1,1)];
    [self publish:_tile color:MTLClearColorMake(1,1,0,1)];
    [self advance];
}
- (void)advance {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,250*NSEC_PER_MSEC),dispatch_get_main_queue(),^{
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
#ifdef TEST_BITMAP_REFRESH
        if (++_step <= 6) {
            _chip.backgroundColor = (_step % 2 ? UIColor.blackColor : UIColor.redColor).CGColor;
        } else switch (_step) {
            case 7: _inner.contents = [self picture:0]; break;
            case 8: _inner.contents = [self picture:1]; break;
            case 9: _inner.contents = [self picture:1]; break;
            case 10: _inner.contents = [self picture:2]; break;
            case 11: _inner.contents = [self picture:3]; break;
            case 12: _inner.contents = [self picture:0]; break;
            case 13: puts("PASS bitmap refresh"); exit(0);
        }
#else
        if (++_step <= 8) {
            _chip.backgroundColor = (_step % 2 ? UIColor.blackColor : UIColor.redColor).CGColor;
        } else switch (_step) {
            case 9: _outer.backgroundColor = UIColor.blackColor.CGColor; break;
            case 10: _inner.borderWidth = 4; _inner.borderColor = UIColor.redColor.CGColor; break;
            case 11: _inner.borderColor = UIColor.blueColor.CGColor; break;
            case 12: _inner.position = CGPointMake(155,372); break;
            case 13: _clip.frame = CGRectMake(0,0,200,844); break;
            case 14: _clip.frame = CGRectMake(0,0,390,844); break;
            case 15: _inner.position = CGPointMake(155,382); break;
            case 16: _inner.borderWidth = 0; break;
            case 17: _outer.backgroundColor = UIColor.whiteColor.CGColor; break;
            case 18: _inner.cornerRadius = 28; break;
            case 19: _inner.maskedCorners = kCALayerMinXMinYCorner; break;
            case 20: _inner.cornerRadius = 0; break;
            case 21:
                _tile.masksToBounds = YES;
                _tile.cornerRadius = 14;
                _tile.maskedCorners = kCALayerMinXMaxYCorner;
                break;
            case 22: _tile.maskedCorners = kCALayerMaxXMinYCorner; break;
            case 23: _tile.maskedCorners = 0; break;
            case 24:
                _tile.cornerRadius = 0;
                _chip.frame = CGRectMake(0,0,36,36);
                _inner.masksToBounds = YES;
                _inner.cornerRadius = 28;
                _inner.maskedCorners = kCALayerMinXMinYCorner;
                break;
            case 25: _inner.maskedCorners = kCALayerMaxXMaxYCorner; break;
            case 26:
                _inner.cornerRadius = 0;
                _inner.masksToBounds = NO;
                _chip.frame = CGRectMake(30,40,16,16);
                break;
            case 27: puts("PASS nested container paints"); exit(0);
        }
#endif
        [CATransaction commit];
        [CATransaction flush];
        [self advance];
    });
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(PaintApp.class)); }
}
