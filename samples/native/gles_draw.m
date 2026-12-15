// OpenGL ES 2 the way Cocos2d-x and older engines use it: a CAEAGLLayer
// renderbuffer with a depth buffer, compiled shader programs, a texture
// sampled through a varying, per-vertex colours, a depth test, glReadPixels
// and presentRenderbuffer, driven by CADisplayLink. The right half is a green
// quad at z = -0.5 in front of a blue one at z = 0.5: it is drawn only with
// OpenGL clip space (-w <= z <= w) and depth range.
#define GLES_SILENCE_DEPRECATION 1
#import <UIKit/UIKit.h>
#import <OpenGLES/EAGL.h>
#import <OpenGLES/ES2/gl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
@property(nonatomic) GLuint program, colorProgram, framebuffer, colorbuffer, depthbuffer, vbo, colorVbo, texture;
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
    GLuint depthbuffer = 0;
    glGenRenderbuffers(1, &depthbuffer);
    glBindRenderbuffer(GL_RENDERBUFFER, depthbuffer);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT16, w, h);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depthbuffer);
    self.depthbuffer = depthbuffer;
    const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    printf("GLES renderer %s, framebuffer %dx%d status %#x\n", glGetString(GL_RENDERER), w, h, status);
    if (status != GL_FRAMEBUFFER_COMPLETE || w <= 0 || h <= 0) exit(5);
    self.framebuffer = framebuffer; self.colorbuffer = colorbuffer; self.width = w; self.height = h;

    // Left half: a 2x2 texture (red, scaled by a uniform of 1) through a varying.
    GLuint program = glCreateProgram();
    glAttachShader(program, compile(GL_VERTEX_SHADER,
        "attribute vec2 position; attribute vec2 uv; varying vec2 v_uv;"
        "void main() { v_uv = uv; gl_Position = vec4(position, 0.0, 1.0); }"));
    glAttachShader(program, compile(GL_FRAGMENT_SHADER,
        "precision mediump float; uniform sampler2D tex; uniform vec4 color; varying vec2 v_uv;"
        "void main() { gl_FragColor = texture2D(tex, v_uv) * color; }"));
    glBindAttribLocation(program, 0, "position");
    glBindAttribLocation(program, 1, "uv");
    glLinkProgram(program);
    GLint linked = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (!linked) { printf("link failed\n"); exit(6); }
    self.program = program;
    // Right half: per-vertex colours with a depth test.
    GLuint colorProgram = glCreateProgram();
    glAttachShader(colorProgram, compile(GL_VERTEX_SHADER,
        "attribute vec3 position; attribute vec4 color; varying vec4 v_color;"
        "void main() { v_color = color; gl_Position = vec4(position, 1.0); }"));
    glAttachShader(colorProgram, compile(GL_FRAGMENT_SHADER,
        "precision mediump float; varying vec4 v_color; void main() { gl_FragColor = v_color; }"));
    glBindAttribLocation(colorProgram, 0, "position");
    glBindAttribLocation(colorProgram, 1, "color");
    glLinkProgram(colorProgram);
    glGetProgramiv(colorProgram, GL_LINK_STATUS, &linked);
    if (!linked) { printf("colour program link failed\n"); exit(6); }
    self.colorProgram = colorProgram;
    // Two triangles that cover the left half (x < 0), with texture coordinates.
    static const GLfloat vertices[] = {-1, -1, 0, 0,  0, -1, 1, 0,  -1, 1, 0, 1,
                                        0, -1, 1, 0,  0, 1, 1, 1,   -1, 1, 0, 1};
    GLuint vbo = 0;
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof vertices, vertices, GL_STATIC_DRAW);
    self.vbo = vbo;
    // The right half twice: green at z = -0.5, then blue at z = 0.5 behind it.
    GLfloat quads[2][6][7];
    static const GLfloat corners[6][2] = {{0, -1}, {1, -1}, {0, 1}, {1, -1}, {1, 1}, {0, 1}};
    for (int q = 0; q < 2; ++q)
        for (int v = 0; v < 6; ++v) {
            const GLfloat values[7] = {corners[v][0], corners[v][1], q ? 0.5f : -0.5f, 0, q ? 0 : 1, q ? 1 : 0, 1};
            memcpy(quads[q][v], values, sizeof values);
        }
    GLuint colorVbo = 0;
    glGenBuffers(1, &colorVbo);
    glBindBuffer(GL_ARRAY_BUFFER, colorVbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof quads, quads, GL_STATIC_DRAW);
    self.colorVbo = colorVbo;
    static const uint8_t texels[4][4] = {{255, 0, 0, 255}, {255, 0, 0, 255}, {255, 0, 0, 255}, {255, 0, 0, 255}};
    GLuint texture = 0;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 2, 2, 0, GL_RGBA, GL_UNSIGNED_BYTE, texels);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    self.texture = texture;

    self.link = [CADisplayLink displayLinkWithTarget:self selector:@selector(frame:)];
    self.link.preferredFramesPerSecond = 30;
    [self.link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{ [self finish]; });
    return YES;
}
- (void)draw {
    [EAGLContext setCurrentContext:self.context];
    glBindFramebuffer(GL_FRAMEBUFFER, self.framebuffer);
    glViewport(0, 0, self.width, self.height);
    glClearColor(0, 0, 0, 1);
    glClearDepthf(1);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glDisable(GL_DEPTH_TEST);
    glUseProgram(self.program);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, self.texture);
    glUniform1i(glGetUniformLocation(self.program, "tex"), 0);
    glUniform4f(glGetUniformLocation(self.program, "color"), 1, 1, 1, 1);
    glBindBuffer(GL_ARRAY_BUFFER, self.vbo);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), 0);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(GLfloat), (const void *)(2 * sizeof(GLfloat)));
    glDrawArrays(GL_TRIANGLES, 0, 6);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    glUseProgram(self.colorProgram);
    glBindBuffer(GL_ARRAY_BUFFER, self.colorVbo);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 7 * sizeof(GLfloat), 0);
    glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 7 * sizeof(GLfloat), (const void *)(3 * sizeof(GLfloat)));
    glDrawArrays(GL_TRIANGLES, 0, 12);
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
    unsigned left_red = 0, right_green = 0;
    for (GLint y = 0; y < h; ++y)
        for (GLint x = 0; x < w; ++x) {
            const uint8_t *p = pixels + ((size_t)y * w + x) * 4;
            if (x < w / 2 - 1 && p[0] == 255 && p[1] == 0 && p[2] == 0) ++left_red;
            if (x > w / 2 && p[0] == 0 && p[1] == 255 && p[2] == 0) ++right_green;
        }
    free(pixels);
    const unsigned half = (unsigned)((w / 2 - 1) * h);
    printf("GLES presents %lu, left red %u/%u, right green %u/%u, error %#x\n", (unsigned long)self.presents,
           left_red, half, right_green, (unsigned)((w - w / 2 - 1) * h), error);
    const BOOL ok = self.presents >= 10 && left_red == half && right_green == (unsigned)((w - w / 2 - 1) * h) && !error;
    if (ok) printf("gles verified\n");
    exit(ok ? 0 : 1);
}
@end

int main(int argc, char **argv) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass(ProbeDelegate.class));
    }
}
