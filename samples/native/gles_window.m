// OpenGL ES on the screen: a CAEAGLLayer in a part of the window, drawn by a
// thread of its own without any commit from the App. The images reach the
// layer's CAImageQueue only; the render server shows the newest one at each
// refresh of the display. Then the main thread stops and the thread goes on
// with images for a minute later, which nothing consumes: the layer runs out
// of free surfaces and AppleMetalGLRenderer draws to a texture over a private
// buffer.
#define GLES_SILENCE_DEPRECATION
#import <UIKit/UIKit.h>
#import <OpenGLES/EAGL.h>
#import <OpenGLES/EAGLDrawable.h>
#import <OpenGLES/ES2/gl.h>

@interface GLView : UIView
@end
@implementation GLView
+ (Class)layerClass { return CAEAGLLayer.class; }
@end

@interface ProbeDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation ProbeDelegate {
    EAGLContext *_context;
    GLuint _renderbuffer;
    GLint _width, _height;
    dispatch_semaphore_t _stopped, _finished;
}
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *controller = [UIViewController new];
    controller.view.backgroundColor = UIColor.whiteColor;
    GLView *view = [[GLView alloc] initWithFrame:CGRectMake(100, 200, 128, 128)];
    CAEAGLLayer *layer = (CAEAGLLayer *)view.layer;
    layer.opaque = YES;
    layer.drawableProperties = @{kEAGLDrawablePropertyRetainedBacking: @NO, kEAGLDrawablePropertyColorFormat: kEAGLColorFormatRGBA8};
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
    if (![_context renderbufferStorage:GL_RENDERBUFFER fromDrawable:layer]) { printf("no storage\n"); exit(3); }
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, _renderbuffer);
    glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_WIDTH, &_width);
    glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_HEIGHT, &_height);
    [EAGLContext setCurrentContext:nil];
    _stopped = dispatch_semaphore_create(0);
    _finished = dispatch_semaphore_create(0);
    // The window is on the screen and the main thread idle before the first image.
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 500 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
        [NSThread detachNewThreadSelector:@selector(run) toTarget:self withObject:nil];
    });
    return YES;
}
// A clear of the whole picture, then a clear quad in its lower left quarter.
- (void)show:(int)red green:(int)green blue:(int)blue {
    glBindFramebuffer(GL_FRAMEBUFFER, 1);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(red, green, blue, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_SCISSOR_TEST);
    glScissor(0, 0, _width / 2, _height / 2);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
}
- (BOOL)present {
    glBindRenderbuffer(GL_RENDERBUFFER, _renderbuffer);
    return [_context presentRenderbuffer:GL_RENDERBUFFER];
}
- (void)run {
    [EAGLContext setCurrentContext:_context];
    const int colors[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    int presents = 0;
    for (int i = 0; i < 3; ++i) {
        [self show:colors[i][0] green:colors[i][1] blue:colors[i][2]];
        presents += [self present];
        [NSThread sleepForTimeInterval:0.4];
    }
    dispatch_async(dispatch_get_main_queue(), ^{
        dispatch_semaphore_signal(self->_stopped);
        dispatch_semaphore_wait(self->_finished, DISPATCH_TIME_FOREVER);
        exit(0);
    });
    dispatch_semaphore_wait(_stopped, DISPATCH_TIME_FOREVER);
    int wrong = 0;
    for (int i = 0; i < 3; ++i) { // each waits a second for a surface
        const int *c = colors[i % 3];
        [self show:c[0] green:c[1] blue:c[2]];
        uint8_t low[4] = {9, 9, 9, 9}, high[4] = {9, 9, 9, 9};
        glReadPixels(4, 4, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, low);
        glReadPixels(_width - 4, _height - 4, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, high);
        if (low[0] || low[1] || low[2] || high[0] != 255 * c[0] || high[1] != 255 * c[1] || high[2] != 255 * c[2]) {
            ++wrong;
            printf("frame %d: low %d,%d,%d high %d,%d,%d\n", i, low[0], low[1], low[2], high[0], high[1], high[2]);
        }
        glBindRenderbuffer(GL_RENDERBUFFER, _renderbuffer);
        [_context presentRenderbuffer:GL_RENDERBUFFER atTime:CACurrentMediaTime() + 60];
    }
    const GLenum error = glGetError();
    printf("presents %d, wrong %d, error %#x\n", presents, wrong, error);
    if (presents == 3 && !wrong && !error) printf("gles window verified\n");
    fflush(stdout);
    dispatch_semaphore_signal(_finished);
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(ProbeDelegate.class)); }
}
