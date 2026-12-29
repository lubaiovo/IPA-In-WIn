// Several OpenGL ES pictures in one pass of the main run loop, as a game draws while it changes its page. The render
// server takes the newest picture at each refresh of the display, whatever the App's main thread does, and gives the
// surfaces of the older ones back: native_window_begin_iosurface (21D61 QuartzCore 0x1895bae34) then waits for one
// refresh and not for its whole second. The same for a thread that draws while the main thread is busy.
#define GLES_SILENCE_DEPRECATION
#import <UIKit/UIKit.h>
#import <IOSurface/IOSurfaceRef.h>
#import <OpenGLES/EAGL.h>
#import <OpenGLES/EAGLDrawable.h>
#import <OpenGLES/ES2/gl.h>
#include <dlfcn.h>

@interface GLView : UIView
@end
@implementation GLView
+ (Class)layerClass { return CAEAGLLayer.class; }
@end

@interface BurstDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation BurstDelegate {
    EAGLContext *_context;
    CAEAGLLayer *_layer;
    GLuint _renderbuffer;
    BOOL _wrong;
}
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *controller = [UIViewController new];
    GLView *view = [[GLView alloc] initWithFrame:self.window.bounds];
    _layer = (CAEAGLLayer *)view.layer;
    _layer.opaque = YES;
    [controller.view addSubview:view];
    self.window.rootViewController = controller;
    [self.window makeKeyAndVisible];
    _context = [[EAGLContext alloc] initWithAPI:kEAGLRenderingAPIOpenGLES2];
    [EAGLContext setCurrentContext:_context];
    GLuint framebuffer = 0;
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glGenRenderbuffers(1, &_renderbuffer);
    glBindRenderbuffer(GL_RENDERBUFFER, _renderbuffer);
    if (![_context renderbufferStorage:GL_RENDERBUFFER fromDrawable:_layer]) { printf("no storage\n"); exit(3); }
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, _renderbuffer);
    [self after:0.5 do:^{
        [self pictures:12 from:"main thread, layer not shown yet" last:0xff00ff00];
        [self after:0.3 do:^{
            [self shown:0xff00ff00];
            [self pictures:12 from:"main thread" last:0xff0000ff];
            [self after:0.3 do:^{ [self shown:0xff0000ff]; [self fromThread]; }];
        }];
    }];
    return YES;
}
- (void)fromThread {
    [EAGLContext setCurrentContext:nil];
    dispatch_semaphore_t finished = dispatch_semaphore_create(0);
    [NSThread detachNewThreadWithBlock:^{
        [EAGLContext setCurrentContext:self->_context];
        [self pictures:12 from:"other thread" last:0xffff0000];
        [EAGLContext setCurrentContext:nil];
        dispatch_semaphore_signal(finished);
    }];
    dispatch_semaphore_wait(finished, DISPATCH_TIME_FOREVER); // the main thread is busy all the while
    [self after:0.3 do:^{
        [self shown:0xffff0000];
        printf("%s gles burst\n", self->_wrong ? "FAIL" : "PASS");
        fflush(stdout);
        exit(self->_wrong);
    }];
}
- (void)after:(double)seconds do:(void (^)(void))block {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(seconds * NSEC_PER_SEC)), dispatch_get_main_queue(), block);
}
// 0xAARRGGBB, the word of a BGRA8 surface; the pictures before the last one are gray.
- (void)pictures:(int)count from:(const char *)where last:(uint32_t)color {
    double longest = 0;
    const CFTimeInterval began = CACurrentMediaTime();
    for (int i = 0; i < count; ++i) {
        const CFTimeInterval start = CACurrentMediaTime();
        if (i + 1 < count) glClearColor(0.5, 0.5, 0.5, 1);
        else glClearColor((color >> 16 & 255) / 255.0f, (color >> 8 & 255) / 255.0f, (color & 255) / 255.0f, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        if (![_context presentRenderbuffer:GL_RENDERBUFFER]) { printf("picture %d not presented\n", i); _wrong = YES; }
        longest = fmax(longest, CACurrentMediaTime() - start);
    }
    const double whole = CACurrentMediaTime() - began;
    const BOOL quick = longest < 0.3;
    printf("%s: %d pictures in %.0f ms, longest wait %.0f ms: %s\n", where, count, whole * 1000, longest * 1000, quick ? "right" : "WRONG");
    if (!quick || glGetError()) _wrong = YES;
}
- (void)shown:(uint32_t)color {
    IOSurfaceRef (*displayed)(CFTypeRef) = dlsym(RTLD_DEFAULT, "CAImageQueueCopyDisplayedIOSurface");
    IOSurfaceRef surface = displayed ? displayed((__bridge CFTypeRef)_layer.contents) : NULL;
    uint32_t pixel = 0;
    if (surface) {
        IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL);
        pixel = *(const uint32_t *)IOSurfaceGetBaseAddress(surface);
        IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
        printf("on the screen %08x (format %08x): ", pixel, IOSurfaceGetPixelFormat(surface));
        CFRelease(surface);
    } else printf("nothing on the screen: ");
    const uint32_t other = (color & 0xff00ff00) | (color >> 16 & 255) | (color & 255) << 16; // an RGBA8 surface
    const BOOL right = pixel == color || pixel == other;
    printf("%s\n", right ? "right" : "WRONG");
    if (!right) _wrong = YES;
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(BurstDelegate.class)); }
}
