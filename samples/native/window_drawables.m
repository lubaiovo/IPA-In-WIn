// Metal layers in parts of a UIKit window, below and between views, for the
// GPU drawing of windows (WindowRenderer.m): formats, alpha, a rounded clip,
// aspect fit, a translucent and a turned parent, a moving parent and a layer
// that presents every frame.
#import <UIKit/UIKit.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <stdio.h>

@interface DrawablesDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@property(nonatomic, strong) CAMetalLayer *live;
@property(nonatomic, strong) UIView *mover;
@property(nonatomic) int frames;
@end
static id<MTLDevice> device;
static id<MTLCommandQueue> queue;
// Left half `a`, right half `b`.
static void draw(CAMetalLayer *layer, MTLClearColor a, MTLClearColor b) {
    id<CAMetalDrawable> drawable = layer.nextDrawable;
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:layer.pixelFormat width:(NSUInteger)layer.drawableSize.width/2
                                                                                height:(NSUInteger)layer.drawableSize.height mipmapped:NO];
    d.usage = MTLTextureUsageRenderTarget; d.storageMode = MTLStorageModePrivate;
    id<MTLTexture> half = [device newTextureWithDescriptor:d];
    for (int i = 0; i < 2; ++i) {
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = i ? half : drawable.texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = i ? b : a;
        [[commands renderCommandEncoderWithDescriptor:pass] endEncoding];
    }
    id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
    [blit copyFromTexture:half sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(d.width,d.height,1)
                toTexture:drawable.texture destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(d.width,0,0)];
    [blit endEncoding];
    [commands presentDrawable:drawable];
    [commands commit];
}
@implementation DrawablesDelegate
- (CAMetalLayer *)tile:(CGRect)frame format:(MTLPixelFormat)format in:(CALayer *)parent {
    CAMetalLayer *layer = [CAMetalLayer layer];
    layer.device = device;
    layer.pixelFormat = format;
    layer.framebufferOnly = NO;
    layer.frame = frame;
    layer.drawableSize = CGSizeMake(frame.size.width*2,frame.size.height*2);
    [parent addSublayer:layer];
    return layer;
}
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    device = MTLCreateSystemDefaultDevice();
    queue = [device newCommandQueue];
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    UIView *view = self.window.rootViewController.view;
    view.backgroundColor = [UIColor colorWithRed:0.9 green:0.95 blue:1 alpha:1];
    const MTLClearColor blue = MTLClearColorMake(0.1,0.3,0.8,1), orange = MTLClearColorMake(1,0.5,0.1,1), half = MTLClearColorMake(0.25,0.1,0.05,0.5);
    draw([self tile:CGRectMake(10,100,100,80) format:MTLPixelFormatBGRA8Unorm in:view.layer],blue,orange);
    CAMetalLayer *alpha = [self tile:CGRectMake(130,100,100,80) format:MTLPixelFormatBGRA8Unorm in:view.layer];
    alpha.opaque = NO; draw(alpha,half,orange);
    draw([self tile:CGRectMake(250,100,100,80) format:MTLPixelFormatBGRA8Unorm in:view.layer],half,orange); // opaque with alpha
    UIView *rounded = [[UIView alloc] initWithFrame:CGRectMake(10,200,100,80)];
    rounded.layer.cornerRadius = 20; rounded.clipsToBounds = YES; [view addSubview:rounded];
    draw([self tile:rounded.bounds format:MTLPixelFormatBGRA8Unorm_sRGB in:rounded.layer],blue,orange);
    CAMetalLayer *fit = [self tile:CGRectMake(130,200,100,80) format:MTLPixelFormatBGRA8Unorm in:view.layer];
    fit.drawableSize = CGSizeMake(200,80); fit.contentsGravity = kCAGravityResizeAspect; draw(fit,blue,orange);
    CAMetalLayer *rgba = [self tile:CGRectMake(250,200,100,80) format:MTLPixelFormatBGRA8Unorm in:view.layer];
    draw(rgba,blue,orange); draw(rgba,orange,blue); // the second picture stays
    UIView *faded = [[UIView alloc] initWithFrame:CGRectMake(10,420,100,80)];
    faded.alpha = .5; [view addSubview:faded];
    draw([self tile:faded.bounds format:MTLPixelFormatBGRA8Unorm in:faded.layer],blue,orange);
    UIView *turned = [[UIView alloc] initWithFrame:CGRectMake(150,420,80,80)];
    turned.transform = CGAffineTransformMakeRotation(M_PI_2); [view addSubview:turned];
    draw([self tile:turned.bounds format:MTLPixelFormatBGRA8Unorm in:turned.layer],blue,orange);
    const MTLPixelFormat wide[] = {MTLPixelFormatRGBA16Float,MTLPixelFormatRGB10A2Unorm}; // linear, sRGB
    for (int i = 0; i < 2; ++i) draw([self tile:CGRectMake(10+120*i,520,100,80) format:wide[i] in:view.layer],blue,orange);
    self.mover = [[UIView alloc] initWithFrame:CGRectMake(0,300,120,90)];
    self.mover.backgroundColor = UIColor.lightGrayColor; [view addSubview:self.mover];
    self.live = [self tile:CGRectMake(10,10,100,70) format:MTLPixelFormatBGRA8Unorm in:self.mover.layer];
    UILabel *label = [[UILabel alloc] initWithFrame:CGRectMake(20,120,300,40)];
    label.text = @"文字在 Metal 图层上面"; label.font = [UIFont boldSystemFontOfSize:22]; label.textColor = UIColor.whiteColor;
    [view addSubview:label];
    [self.window makeKeyAndVisible];
    CADisplayLink *link = [CADisplayLink displayLinkWithTarget:self selector:@selector(step)];
    [link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    return YES;
}
- (void)step {
    if (self.frames >= 240) return;
    const double t = ++self.frames/240.0;
    draw(self.live,MTLClearColorMake(0,t,0,1),MTLClearColorMake(1-t,0,0,1));
    self.mover.center = CGPointMake(60+200*t,345);
    if (self.frames == 240) printf("steps done\n");
}
@end
int main(int argc, char **argv) {
    setvbuf(stdout,NULL,_IOLBF,0);
    @autoreleasepool { return UIApplicationMain(argc,argv,nil,NSStringFromClass(DrawablesDelegate.class)); }
}
