// The pictures of a CAMetalLayer belong to it: they go away with the layer, and those of an old size go away when the
// layer shows its new one. A video App makes a layer for every clip.
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <UIKit/UIKit.h>
#include <stdio.h>

enum { Clips = 40, Frames = 4 };

@interface Delegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation Delegate {
    id<MTLDevice> _device;
    id<MTLCommandQueue> _queue;
    CAMetalLayer *_layer;
    NSHashTable<id<MTLTexture>> *_textures; // weak
    NSMutableArray *_held;
    unsigned _clip, _frame;
    BOOL _resizing;
    int _looks;
}
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    self.window.rootViewController.view.backgroundColor = UIColor.whiteColor;
    [self.window makeKeyAndVisible];
    _device = MTLCreateSystemDefaultDevice();
    _queue = [_device newCommandQueue];
    _textures = [NSHashTable weakObjectsHashTable];
    [[CADisplayLink displayLinkWithTarget:self selector:@selector(tick:)] addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    return YES;
}
- (void)addLayer {
    _layer = [CAMetalLayer layer];
    _layer.device = _device;
    _layer.frame = CGRectMake(40, 100, 200, 200);
    [self.window.rootViewController.view.layer addSublayer:_layer];
}
- (void)present {
    @autoreleasepool {
        id<CAMetalDrawable> drawable = [_layer nextDrawable];
        if (!drawable) { puts("no drawable"); exit(1); }
        [_textures addObject:drawable.texture];
        // Return the previous size only after the last picture is on
        // screen. The layer will not present again to trigger collection.
        if (_resizing && _clip == Clips - 2) {
            if (!_held) _held = [NSMutableArray new];
            [_held addObject:drawable];
        }
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = drawable.texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(_frame & 1, _clip / (double)Clips, 0, 1);
        id<MTLCommandBuffer> buffer = [_queue commandBuffer];
        [[buffer renderCommandEncoderWithDescriptor:pass] endEncoding];
        [buffer presentDrawable:drawable];
        [buffer commit];
        // The last owner of a removed layer's pictures is often the GPU's thread, at any time of the next frames.
        if (!_resizing) {
            void *last = (void *)CFBridgingRetain(drawable);
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (_clip * 7 % 23) * NSEC_PER_MSEC), dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ CFRelease(last); });
        }
    }
}
- (void)tick:(CADisplayLink *)link {
    if (_clip < Clips) {
        // First a layer for each clip, then one layer whose drawables change size.
        if (!_layer) [self addLayer];
        if (!_frame) _layer.drawableSize = CGSizeMake(200 + 2 * (_clip % 12), 200);
        [self present];
        if (++_frame < Frames) return;
        _frame = 0;
        ++_clip;
        if (!_resizing) {
            [_layer removeFromSuperlayer];
            _layer = nil;
        }
        return;
    }
    [link invalidate];
    _looks = 0;
    [self look];
}
// The display and the GPU give back what they still use, the renderer with its next frame. The last picture can be
// finished after that frame on a busy GPU, so the window goes on changing.
- (void)look {
    self.window.rootViewController.view.backgroundColor = _looks & 1 ? UIColor.whiteColor : UIColor.lightGrayColor;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC / 4), dispatch_get_main_queue(), ^{
        self->_held = nil;
        unsigned long left;
        @autoreleasepool { left = self->_textures.allObjects.count; }
        const unsigned long most = self->_resizing ? 3 : 0;
        if (left > most && ++self->_looks < 12) { [self look]; return; }
        printf("%s: %lu textures left after %d looks\n", self->_resizing ? "new sizes" : "removed layers", left, self->_looks + 1);
        if (left > most) exit(self->_resizing ? 3 : 2);
        if (self->_resizing) {
            puts("the pictures of removed layers and of old sizes are given back");
            exit(0);
        }
        self->_resizing = YES;
        self->_clip = 0;
        [[CADisplayLink displayLinkWithTarget:self selector:@selector(tick:)] addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    });
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, @"Delegate"); }
}
