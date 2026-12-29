// OpenGL ES pictures that go on after their view was away, as the preview of a video editor does when the page that
// covered it is closed. The view of a CAEAGLLayer leaves the window and comes back, is covered by a page of the whole
// screen, and its renderbuffer is made anew, away from the window, in it, and with a new EAGLContext. After each of
// these a thread presents gray pictures and at last one in a color that was not there before: that one must be the
// image that the layer's CAImageQueue shows (and what is on the screen, tests/verify_native_dyld.py).
//
// GLEngine gliGetNewIOSurfaceES (21D61 0x209317180) takes the next surface of the layer only when IOSurfaceIsTiled
// says of it what it said of the first one at renderbufferStorage:fromDrawable:. The surfaces of a CAEAGLLayer are
// linear, and stay so: what else the kernel notes of a surface that was shown must not change that answer.
//
// The first renderbuffer is made on the main thread. With GLES_THREAD=1 the thread makes it, and commits the layer's new
// contents with -[CATransaction flush]: no commit of the main thread follows, and the picture must show all the same.
#define GLES_SILENCE_DEPRECATION
#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>
#import <IOSurface/IOSurfaceRef.h>
#import <OpenGLES/EAGL.h>
#import <OpenGLES/EAGLDrawable.h>
#import <OpenGLES/ES2/gl.h>
#include <dlfcn.h>
#include "display_pixel.h"

static IOSurfaceRef (*copyDisplayed)(CFTypeRef queue);
static Boolean (*isTiled)(IOSurfaceRef surface);

@interface GLView : UIView
@end
@implementation GLView
+ (Class)layerClass { return CAEAGLLayer.class; }
@end

@interface ReturnDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation ReturnDelegate {
    GLView *_view;
    CAEAGLLayer *_layer;
    EAGLContext *_context;
    GLuint _framebuffer, _renderbuffer;
    NSMutableDictionary<NSNumber *, id> *_surfaces; // the ones that were shown, by ID
    int _wrong;
}
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *controller = [UIViewController new];
    controller.view.backgroundColor = UIColor.whiteColor;
    _view = [[GLView alloc] initWithFrame:CGRectMake(100, 200, 128, 128)];
    _layer = (CAEAGLLayer *)_view.layer;
    _layer.opaque = YES;
    _layer.drawableProperties = @{kEAGLDrawablePropertyRetainedBacking: @NO, kEAGLDrawablePropertyColorFormat: kEAGLColorFormatRGBA8};
    [controller.view addSubview:_view];
    self.window.rootViewController = controller;
    [self.window makeKeyAndVisible];
    _surfaces = [NSMutableDictionary dictionary];
    copyDisplayed = dlsym(RTLD_DEFAULT, "CAImageQueueCopyDisplayedIOSurface");
    isTiled = dlsym(RTLD_DEFAULT, "IOSurfaceIsTiled");
    if (!copyDisplayed || !isTiled) { printf("no %s\n", copyDisplayed ? "IOSurfaceIsTiled" : "CAImageQueueCopyDisplayedIOSurface"); exit(3); }
    if (!getenv("GLES_THREAD")) {
        if (![self build]) { printf("no storage\n"); exit(3); }
        [EAGLContext setCurrentContext:nil];
    }
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 500 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
        [NSThread detachNewThreadSelector:@selector(run) toTarget:self withObject:nil];
    });
    return YES;
}
- (BOOL)build {
    if (!_context) _context = [[EAGLContext alloc] initWithAPI:kEAGLRenderingAPIOpenGLES2];
    [EAGLContext setCurrentContext:_context];
    glGenFramebuffers(1, &_framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, _framebuffer);
    glGenRenderbuffers(1, &_renderbuffer);
    glBindRenderbuffer(GL_RENDERBUFFER, _renderbuffer);
    const BOOL storage = [_context renderbufferStorage:GL_RENDERBUFFER fromDrawable:_layer];
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, _renderbuffer);
    [CATransaction flush]; // the layer has its image queue now; a thread without a run loop commits that itself
    return storage;
}
- (void)tearDown {
    glBindRenderbuffer(GL_RENDERBUFFER, _renderbuffer);
    [_context renderbufferStorage:GL_RENDERBUFFER fromDrawable:nil];
    glDeleteFramebuffers(1, &_framebuffer);
    glDeleteRenderbuffers(1, &_renderbuffer);
    glFinish();
}
- (BOOL)present:(const float *)color {
    glBindFramebuffer(GL_FRAMEBUFFER, _framebuffer);
    glClearColor(color[0], color[1], color[2], 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glBindRenderbuffer(GL_RENDERBUFFER, _renderbuffer);
    return [_context presentRenderbuffer:GL_RENDERBUFFER];
}
// The image that the layer shows now, 0xRRGGBB, or -1; the surface is kept.
- (int)shown {
    __block id contents;
    dispatch_sync(dispatch_get_main_queue(), ^{ contents = self->_layer.contents; });
    IOSurfaceRef surface = contents ? copyDisplayed((__bridge CFTypeRef)contents) : NULL;
    if (!surface) return -1;
    _surfaces[@(IOSurfaceGetID(surface))] = (__bridge id)surface;
    IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL);
    const uint8_t *p = (const uint8_t *)IOSurfaceGetBaseAddress(surface) + IOSurfaceGetHeight(surface) / 2 * IOSurfaceGetBytesPerRow(surface) +
                       IOSurfaceGetWidth(surface) / 2 * 4;
    const BOOL bgra = IOSurfaceGetPixelFormat(surface) == 'BGRA';
    const int color = p[bgra ? 2 : 0] << 16 | p[1] << 8 | p[bgra ? 0 : 2];
    IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
    CFRelease(surface);
    return color;
}
- (void)play:(const char *)name color:(int)wanted {
    enum { kFrames = 8 };
    int presents = 0;
    for (int i = 0; i < kFrames; ++i) {
        const float gray = .3f + .05f * i;
        const float last[3] = {(wanted >> 16 & 255) / 255.f, (wanted >> 8 & 255) / 255.f, (wanted & 255) / 255.f}, other[3] = {gray, gray, gray};
        presents += [self present:i + 1 < kFrames ? other : last];
        [NSThread sleepForTimeInterval:0.05];
        [self shown];
    }
    // At once on an idle PC; the pictures of another program can keep the GPU busy for seconds.
    // The queue can already have advanced while the display is still
    // drawing an earlier picture. Keep this one until both have shown it.
    int color, waits = 0;
    __block int screen = -1;
    do {
        color = [self shown];
        if (color == wanted) {
            dispatch_sync(dispatch_get_main_queue(), ^{ screen = display_pixel(480, 780); });
            if (screen == wanted) break;
        }
        if (++waits > 120) break;
        [NSThread sleepForTimeInterval:0.05];
    } while (YES);
    if (screen != wanted) printf("display shows %06x of %06x\n", screen & 0xffffff, wanted);
    int tiled = 0;
    for (NSNumber *key in _surfaces) tiled += isTiled((__bridge IOSurfaceRef)_surfaces[key]) != 0;
    const GLenum error = glGetError(), status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    const BOOL right = presents == kFrames && color == wanted && screen == wanted && !tiled && !error && status == GL_FRAMEBUFFER_COMPLETE && _surfaces.count;
    _wrong += !right;
    printf("%s %s: presents %d of %d, shows %06x of %06x after %.2f s, tiled %d of %lu surfaces, error %#x, status %#x\n", right ? "right" : "WRONG", name,
           presents, kFrames, color & 0xffffff, wanted, waits * 0.05, tiled, (unsigned long)_surfaces.count, error, status);
    fflush(stdout);
}
- (void)onMain:(dispatch_block_t)work thenWait:(NSTimeInterval)seconds {
    dispatch_sync(dispatch_get_main_queue(), work);
    [NSThread sleepForTimeInterval:seconds];
}
- (void)run {
    UIView *page = self.window.rootViewController.view;
    if (_context) [EAGLContext setCurrentContext:_context];
    else if (![self build]) { printf("no storage\n"); exit(3); }
    [self play:"at first" color:0xff0000];

    [self onMain:^{ [self->_view removeFromSuperview]; } thenWait:0.6];
    [self onMain:^{ [page addSubview:self->_view]; } thenWait:0.2];
    [self play:"back in the window" color:0x00ff00];

    // The page of the pictures to choose from. The preview behind it still plays for a moment.
    [self onMain:^{
        UIViewController *cover = [UIViewController new];
        cover.view.backgroundColor = UIColor.whiteColor;
        cover.modalPresentationStyle = UIModalPresentationFullScreen;
        [self.window.rootViewController presentViewController:cover animated:NO completion:nil];
    } thenWait:0.6];
    const float dark[3] = {.1f, .1f, .1f};
    [self present:dark];
    [self present:dark];
    [self onMain:^{ [self.window.rootViewController dismissViewControllerAnimated:NO completion:nil]; } thenWait:0.4];
    [self play:"after a page that covered it" color:0x0000ff];

    [self onMain:^{ [self->_view removeFromSuperview]; } thenWait:0.3];
    [self tearDown];
    [NSThread sleepForTimeInterval:0.3];
    [self onMain:^{ [page addSubview:self->_view]; } thenWait:0.2];
    if (![self build]) { ++_wrong; printf("no storage after the return\n"); }
    [self play:"rebuilt while it was away" color:0xffff00];

    [self tearDown];
    if (![self build]) { ++_wrong; printf("no storage in the window\n"); }
    [self play:"rebuilt in the window" color:0xff00ff];

    [self tearDown];
    [EAGLContext setCurrentContext:nil];
    _context = nil;
    if (![self build]) { ++_wrong; printf("no storage with a new context\n"); }
    [self play:"rebuilt with a new context" color:0x00ffff];

    if (!_wrong) printf("PASS gles return\n");
    else printf("FAIL gles return: %d wrong\n", _wrong);
    fflush(stdout);
    dispatch_async(dispatch_get_main_queue(), ^{ exit(self->_wrong != 0); });
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(ReturnDelegate.class)); }
}
