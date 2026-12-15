// OpenGL ES 2 paths that 2D engines take every frame, after gles_draw.m:
// a framebuffer object with a texture attachment, alpha blending into it,
// glGenerateMipmap, an indexed draw (GL_UNSIGNED_SHORT) with a mat4 uniform
// that samples the offscreen texture at a lower mipmap level, a scissored
// clear, and a point sprite whose colour is gl_PointCoord: in OpenGL ES its t
// is 0 at the top of the point (higher window y) and 1 at the bottom. Checked
// with glReadPixels after the last frame.
#define GLES_SILENCE_DEPRECATION 1
#import <UIKit/UIKit.h>
#import <OpenGLES/EAGL.h>
#import <OpenGLES/ES2/gl.h>
#include <stdio.h>
#include <stdlib.h>

@interface GLView : UIView
@end
@implementation GLView
+ (Class)layerClass { return CAEAGLLayer.class; }
@end

@interface ProbeDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@property(nonatomic, strong) GLView *view;
@property(nonatomic, strong) EAGLContext *context;
@property(nonatomic, strong) CADisplayLink *link;
@property(nonatomic) GLuint fill, textured, sprite, framebuffer, colorbuffer, offscreen, target, quad, indices;
@property(nonatomic) GLint width, height;
@property(nonatomic) NSUInteger presents;
@end

static GLuint compile(GLenum type, const char *source) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, NULL);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512] = {0};
        glGetShaderInfoLog(shader, sizeof log, NULL, log);
        printf("shader: %s\n", log);
        exit(2);
    }
    return shader;
}

static GLuint program(const char *vertex, const char *fragment) {
    GLuint program = glCreateProgram();
    glAttachShader(program, compile(GL_VERTEX_SHADER, vertex));
    glAttachShader(program, compile(GL_FRAGMENT_SHADER, fragment));
    glBindAttribLocation(program, 0, "position");
    glLinkProgram(program);
    GLint linked = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (!linked) { printf("link failed\n"); exit(6); }
    return program;
}

@implementation ProbeDelegate
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *controller = [UIViewController new];
    self.view = [[GLView alloc] initWithFrame:CGRectMake(0, 0, 128, 128)];
    CAEAGLLayer *layer = (CAEAGLLayer *)self.view.layer;
    layer.opaque = YES;
    layer.drawableProperties = @{kEAGLDrawablePropertyRetainedBacking: @NO,
                                 kEAGLDrawablePropertyColorFormat: kEAGLColorFormatRGBA8};
    [controller.view addSubview:self.view];
    self.window.rootViewController = controller;
    [self.window makeKeyAndVisible];

    self.context = [[EAGLContext alloc] initWithAPI:kEAGLRenderingAPIOpenGLES2];
    if (!self.context || ![EAGLContext setCurrentContext:self.context]) { printf("EAGLContext unavailable\n"); exit(3); }
    GLuint framebuffer = 0, colorbuffer = 0;
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glGenRenderbuffers(1, &colorbuffer);
    glBindRenderbuffer(GL_RENDERBUFFER, colorbuffer);
    if (![self.context renderbufferStorage:GL_RENDERBUFFER fromDrawable:layer]) { printf("renderbufferStorage failed\n"); exit(4); }
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, colorbuffer);
    GLint w = 0, h = 0;
    glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_WIDTH, &w);
    glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_HEIGHT, &h);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE || w <= 0 || h <= 0) exit(5);
    self.framebuffer = framebuffer; self.colorbuffer = colorbuffer; self.width = w; self.height = h;

    // A 64x64 texture with a full mipmap chain, as a render target.
    GLuint target = 0, offscreen = 0;
    glGenTextures(1, &target);
    glBindTexture(GL_TEXTURE_2D, target);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 64, 64, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1, &offscreen);
    glBindFramebuffer(GL_FRAMEBUFFER, offscreen);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
    const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    printf("GLES offscreen framebuffer status %#x, screen %dx%d\n", status, w, h);
    if (status != GL_FRAMEBUFFER_COMPLETE) exit(7);
    self.target = target; self.offscreen = offscreen;

    self.fill = program("attribute vec2 position; void main() { gl_Position = vec4(position, 0.0, 1.0); }",
                     "precision mediump float; uniform vec4 color; void main() { gl_FragColor = color; }");
    self.textured = program("attribute vec2 position; uniform mat4 transform; varying vec2 v_uv;"
                         "void main() { v_uv = position * 0.5 + 0.5; gl_Position = transform * vec4(position, 0.0, 1.0); }",
                         "precision mediump float; uniform sampler2D tex; varying vec2 v_uv;"
                         "void main() { gl_FragColor = texture2D(tex, v_uv); }");
    self.sprite = program("attribute vec2 position; void main() { gl_PointSize = 32.0; gl_Position = vec4(position, 0.0, 1.0); }",
                       "precision mediump float; void main() { gl_FragColor = vec4(1.0, gl_PointCoord.y, gl_PointCoord.x, 1.0); }");
    static const GLfloat corners[] = {-1, -1, 1, -1, 1, 1, -1, 1, 0.5f, 0.5f};
    static const GLushort order[] = {0, 1, 2, 0, 2, 3};
    GLuint quad = 0, indices = 0;
    glGenBuffers(1, &quad);
    glBindBuffer(GL_ARRAY_BUFFER, quad);
    glBufferData(GL_ARRAY_BUFFER, sizeof corners, corners, GL_STATIC_DRAW);
    glGenBuffers(1, &indices);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, indices);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, sizeof order, order, GL_STATIC_DRAW);
    self.quad = quad; self.indices = indices;

    self.link = [CADisplayLink displayLinkWithTarget:self selector:@selector(frame:)];
    self.link.preferredFramesPerSecond = 30;
    [self.link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{ [self finish]; });
    return YES;
}
- (void)draw {
    [EAGLContext setCurrentContext:self.context];
    glBindBuffer(GL_ARRAY_BUFFER, self.quad);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, self.indices);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
    // Offscreen: blue, then half-transparent red blended over it: (0.5, 0, 0.5).
    glBindFramebuffer(GL_FRAMEBUFFER, self.offscreen);
    glViewport(0, 0, 64, 64);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0, 0, 1, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glUseProgram(self.fill);
    glUniform4f(glGetUniformLocation(self.fill, "color"), 1, 0, 0, 0.5f);
    glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, 0);
    glDisable(GL_BLEND);
    glBindTexture(GL_TEXTURE_2D, self.target);
    glGenerateMipmap(GL_TEXTURE_2D);
    // Screen: green, the left half cleared black by a scissored clear, then the
    // texture minified 4:1 (level 2 of the chain) into a square in the left half.
    glBindFramebuffer(GL_FRAMEBUFFER, self.framebuffer);
    glViewport(0, 0, self.width, self.height);
    glClearColor(0, 1, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_SCISSOR_TEST);
    glScissor(0, 0, self.width / 2, self.height);
    glClearColor(0, 0, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glDisable(GL_SCISSOR_TEST);
    glUseProgram(self.textured);
    // Scale to an eighth of the screen, centred in the left half.
    const GLfloat transform[16] = {0.125f, 0, 0, 0,  0, 0.125f, 0, 0,  0, 0, 1, 0,  -0.5f, 0, 0, 1};
    glUniformMatrix4fv(glGetUniformLocation(self.textured, "transform"), 1, GL_FALSE, transform);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, self.target);
    glUniform1i(glGetUniformLocation(self.textured, "tex"), 0);
    glDrawElements(GL_TRIANGLES, 6, GL_UNSIGNED_SHORT, 0);
    // A 32-pixel point at (0.5, 0.5): window x and y 80..112 on a 128 screen.
    glUseProgram(self.sprite);
    glDrawArrays(GL_POINTS, 4, 1);
}
- (void)frame:(CADisplayLink *)link {
    [self draw];
    glBindRenderbuffer(GL_RENDERBUFFER, self.colorbuffer);
    if ([self.context presentRenderbuffer:GL_RENDERBUFFER]) ++self.presents;
}
- (void)finish {
    [self.link invalidate];
    [self draw];
    const GLint w = self.width, h = self.height;
    uint8_t *pixels = calloc((size_t)w * h, 4);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    const GLenum error = glGetError();
    // The textured square spans x in [w/4 - w/16, w/4 + w/16), y likewise around h/2.
    unsigned purple = 0, black = 0, green = 0, square = 0, left = 0, right = 0;
    // The sprite: window x, y in [3w/4 - 16, 3w/4 + 16), with a pixel of margin.
    const GLint sx = w * 3 / 4, sy = h * 3 / 4;
    for (GLint y = 0; y < h; ++y)
        for (GLint x = 0; x < w; ++x) {
            const uint8_t *p = pixels + ((size_t)y * w + x) * 4;
            const BOOL inside = x >= w / 4 - w / 16 + 1 && x < w / 4 + w / 16 - 1 && y >= h / 2 - h / 16 + 1 && y < h / 2 + h / 16 - 1;
            const BOOL outside = !(x >= w / 4 - w / 16 - 1 && x < w / 4 + w / 16 + 1 && y >= h / 2 - h / 16 - 1 && y < h / 2 + h / 16 + 1);
            if (inside) {
                ++square;
                if (abs(p[0] - 128) <= 3 && p[1] == 0 && abs(p[2] - 127) <= 3) ++purple;
            } else if (x < w / 2 && outside) {
                ++left;
                if (!p[0] && !p[1] && !p[2]) ++black;
            } else if (x >= w / 2 && !(x >= sx - 17 && x < sx + 17 && y >= sy - 17 && y < sy + 17)) {
                ++right;
                if (!p[0] && p[1] == 255 && !p[2]) ++green;
            }
        }
    const uint8_t *centre = pixels + ((size_t)(h / 2) * w + w / 4) * 4;
    // gl_PointCoord along the sprite: the row nearest its top (y = sy + 15)
    // has t near 0, the bottom row (y = sy - 16) t near 1; x runs 0..1 left to right.
    const uint8_t *top = pixels + ((size_t)(sy + 15) * w + sx) * 4, *bottom = pixels + ((size_t)(sy - 16) * w + sx) * 4;
    const uint8_t *leftmost = pixels + ((size_t)sy * w + sx - 16) * 4, *rightmost = pixels + ((size_t)sy * w + sx + 15) * 4;
    // The sprite covers exactly its 32 x 32 pixels.
    unsigned covered = 0;
    for (GLint y = sy - 17; y < sy + 17; ++y)
        for (GLint x = sx - 17; x < sx + 17; ++x) covered += pixels[((size_t)y * w + x) * 4] == 255;
    const BOOL sprite = top[0] == 255 && top[1] < 16 && bottom[0] == 255 && bottom[1] > 239 &&
                        leftmost[2] < 16 && rightmost[2] > 239 && covered == 32 * 32;
    printf("GLES point sprite %u pixels\n", covered);
    printf("GLES point sprite top %u,%u,%u bottom %u,%u,%u left %u,%u,%u right %u,%u,%u\n", top[0], top[1], top[2],
           bottom[0], bottom[1], bottom[2], leftmost[0], leftmost[1], leftmost[2], rightmost[0], rightmost[1], rightmost[2]);
    printf("GLES offscreen presents %lu, blended %u/%u (centre %u,%u,%u), scissored black %u/%u, green %u/%u, error %#x\n",
           (unsigned long)self.presents, purple, square, centre[0], centre[1], centre[2], black, left, green, right, error);
    free(pixels);
    const BOOL ok = self.presents >= 10 && square && purple == square && black == left && green == right && sprite && !error;
    if (ok) printf("gles offscreen verified\n");
    exit(ok ? 0 : 1);
}
@end

int main(int argc, char **argv) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass(ProbeDelegate.class));
    }
}
