// A CALayer-backed renderer can supply a Metal-compatible interface without
// inheriting CAMetalLayer. The actual image is an IOSurface in layer.contents.
#import <UIKit/UIKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <IOSurface/IOSurface.h>
#include <stdio.h>
#include <stdlib.h>

@interface SurfaceLayer : CALayer
@property(nonatomic,strong) id<MTLDevice> device;
@property(nonatomic) CGSize drawableSize;
@end
@implementation SurfaceLayer
- (BOOL)isKindOfClass:(Class)c { return c == CAMetalLayer.class || [super isKindOfClass:c]; }
@end

@interface SurfaceDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic,strong) UIWindow *window;
@property(nonatomic,strong) SurfaceLayer *layer;
@property(nonatomic,strong) id<MTLCommandQueue> queue;
@end
@implementation SurfaceDelegate
- (void)draw:(BOOL)green {
    CGSize size = self.layer.drawableSize;
    size_t row = IOSurfaceAlignProperty(kIOSurfaceBytesPerRow, (size_t)size.width * 4);
    size_t bytes = IOSurfaceAlignProperty(kIOSurfaceAllocSize, row * (size_t)size.height);
    // Both floating-point widths of OSNumber, including a fractional value.
    NSDictionary *options = @{(id)kIOSurfaceWidth: @(size.width), (id)kIOSurfaceHeight: @((float)size.height + 0.5f),
        (id)kIOSurfaceBytesPerElement: @4, (id)kIOSurfaceBytesPerRow: @(row),
        (id)kIOSurfaceAllocSize: @(bytes), (id)kIOSurfacePixelFormat: @((unsigned)'BGRA')};
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)options);
    if (!surface) { puts("floating-point surface creation failed"); fflush(stdout); exit(2); }
    if (IOSurfaceGetWidth(surface) != size.width || IOSurfaceGetHeight(surface) != size.height ||
        IOSurfaceGetBytesPerRow(surface) != row) exit(3);
    IOSurfaceSetValue(surface, kIOSurfaceColorSpace, kCGColorSpaceSRGB);
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
        width:size.width height:size.height mipmapped:NO];
    desc.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> target = [self.layer.device newTextureWithDescriptor:desc iosurface:surface plane:0];
    if (!target) exit(4);
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(!green,green,0,1);
    id<MTLCommandBuffer> command = [self.queue commandBuffer];
    [[command renderCommandEncoderWithDescriptor:pass] endEncoding];
    [command commit]; [command waitUntilCompleted];
    const uint32_t pixel = *(const uint32_t *)IOSurfaceGetBaseAddress(surface);
    printf("surface %zux%zu pitch %zu pixel %08x\n", IOSurfaceGetWidth(surface), IOSurfaceGetHeight(surface), row, pixel);
    fflush(stdout);
    if (pixel != (green ? 0xff00ff00 : 0xffff0000)) exit(5);
    [CATransaction begin]; [CATransaction setDisableActions:YES];
    self.layer.contents = CFBridgingRelease(surface);
    [CATransaction commit];
}
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *root = [UIViewController new];
    self.window.rootViewController = root;
    root.view.backgroundColor = UIColor.blueColor;
    self.layer = [SurfaceLayer layer];
    self.layer.frame = root.view.bounds;
    self.layer.drawableSize = CGSizeMake(257, 203);
    self.layer.device = MTLCreateSystemDefaultDevice();
    self.queue = [self.layer.device newCommandQueue];
    [root.view.layer addSublayer:self.layer];
    [self.window makeKeyAndVisible];
    [self draw:NO];
    return YES;
}
- (void)applicationDidBecomeActive:(UIApplication *)application {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 400*NSEC_PER_MSEC), dispatch_get_main_queue(), ^{ [self draw:YES]; });
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 1200*NSEC_PER_MSEC), dispatch_get_main_queue(), ^{ exit(0); });
}
@end
int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc,argv,nil,NSStringFromClass(SurfaceDelegate.class)); }
}
