// A framebuffer object whose only depth/stencil storage is a stencil
// renderbuffer (GL_STENCIL_INDEX8), as UI engines use for clipping masks.
// AppleMetalGLRenderer gives it MTLPixelFormatStencil8. A square marks the
// stencil, then a red quad passes where it is 1 and a green one elsewhere.
// GL_DEPTH_TEST is on with GL_NEVER: without a depth buffer the depth test
// always passes (OpenGL ES 2.0, 4.1.5), so both quads must still be drawn.
// A second framebuffer has a packed GL_DEPTH24_STENCIL8_OES renderbuffer,
// which the renderer stores as two textures, Depth32Float and Stencil8.
#define GLES_SILENCE_DEPRECATION 1
#import <UIKit/UIKit.h>
#import <OpenGLES/EAGL.h>
#import <OpenGLES/ES2/gl.h>
#include <stdio.h>
#include <stdlib.h>

enum { kSize = 64 };

@interface ProbeDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@end

static GLuint compile(GLenum type, const char *source) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, NULL);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) { printf("shader compile failed\n"); exit(2); }
    return shader;
}

@implementation ProbeDelegate
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    [self.window makeKeyAndVisible];
    EAGLContext *context = [[EAGLContext alloc] initWithAPI:kEAGLRenderingAPIOpenGLES2];
    if (!context || ![EAGLContext setCurrentContext:context]) { printf("EAGLContext unavailable\n"); exit(3); }

    GLuint target = 0, stencil = 0, framebuffer = 0;
    glGenTextures(1, &target);
    glBindTexture(GL_TEXTURE_2D, target);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, kSize, kSize, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glGenRenderbuffers(1, &stencil);
    glBindRenderbuffer(GL_RENDERBUFFER, stencil);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_STENCIL_INDEX8, kSize, kSize);
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, stencil);
    GLint bits = 0;
    glGetIntegerv(GL_STENCIL_BITS, &bits);
    const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    printf("GLES stencil framebuffer status %#x, stencil bits %d\n", status, bits);
    if (status != GL_FRAMEBUFFER_COMPLETE) exit(4);

    GLuint program = glCreateProgram();
    glAttachShader(program, compile(GL_VERTEX_SHADER,
        "attribute vec2 position; uniform float scale; void main() { gl_Position = vec4(position * scale, 0.0, 1.0); }"));
    glAttachShader(program, compile(GL_FRAGMENT_SHADER,
        "precision mediump float; uniform vec4 color; void main() { gl_FragColor = color; }"));
    glBindAttribLocation(program, 0, "position");
    glLinkProgram(program);
    GLint linked = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &linked);
    if (!linked) { printf("link failed\n"); exit(5); }
    glUseProgram(program);
    const GLint scale = glGetUniformLocation(program, "scale"), color = glGetUniformLocation(program, "color");
    static const GLfloat corners[] = {-1, -1, 1, -1, -1, 1, 1, 1};
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, corners);

    glViewport(0, 0, kSize, kSize);
    glClearColor(0, 0, 0, 1);
    glClearStencil(0);
    glClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_NEVER);
    glEnable(GL_STENCIL_TEST);
    // The centre square (half the width and height) writes stencil 1 only.
    glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    glStencilFunc(GL_ALWAYS, 1, 0xff);
    glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
    glUniform1f(scale, 0.5f);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
    glUniform1f(scale, 1);
    glStencilFunc(GL_EQUAL, 1, 0xff);
    glUniform4f(color, 1, 0, 0, 1);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glStencilFunc(GL_NOTEQUAL, 1, 0xff);
    glUniform4f(color, 0, 1, 0, 1);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);

    uint8_t pixels[kSize * kSize * 4];
    glReadPixels(0, 0, kSize, kSize, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    const GLenum error = glGetError();
    unsigned red = 0, inside = 0, green = 0, outside = 0;
    for (int y = 0; y < kSize; ++y)
        for (int x = 0; x < kSize; ++x) {
            const uint8_t *p = pixels + (y * kSize + x) * 4;
            // The square covers pixels 16..47; one pixel of margin at its edges.
            if (x >= 17 && x < 47 && y >= 17 && y < 47) {
                ++inside;
                red += p[0] == 255 && !p[1] && !p[2];
            } else if (x < 15 || x >= 49 || y < 15 || y >= 49) {
                ++outside;
                green += !p[0] && p[1] == 255 && !p[2];
            }
        }
    printf("GLES stencil red %u/%u, green %u/%u, error %#x\n", red, inside, green, outside, error);
    const BOOL ok = bits == 8 && red == inside && green == outside && !error;
    const BOOL separate = [self separateDepthAndStencil:program scale:scale color:color];
    if (ok && separate) printf("gles stencil verified\n");
    exit(ok && separate ? 0 : 1);
}

// A packed depth/stencil renderbuffer: AppleMetalGLRenderer gives the pass
// a Depth32Float depth texture and a separate Stencil8 one. glFlush ends the renderer's pass, so the depth written by the
// first draw has to be stored and loaded again: the blue quad behind it is
// hidden outside the stencilled square, and the red one in front shows inside.
- (BOOL)separateDepthAndStencil:(GLuint)program scale:(GLint)scale color:(GLint)color {
    GLuint target = 0, depth = 0, stencil = 0, framebuffer = 0;
    glGenTextures(1, &target);
    glBindTexture(GL_TEXTURE_2D, target);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, kSize, kSize, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glGenRenderbuffers(1, &depth);
    glBindRenderbuffer(GL_RENDERBUFFER, depth);
    glRenderbufferStorage(GL_RENDERBUFFER, 0x88F0 /* GL_DEPTH24_STENCIL8_OES */, kSize, kSize);
    stencil = depth;
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, stencil);
    const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    printf("GLES separate depth and stencil framebuffer status %#x\n", status);
    if (status != GL_FRAMEBUFFER_COMPLETE) return NO;
    glUseProgram(program);
    // A draw first: the clear after it falls inside the renderer's pass and is
    // drawn as a quad (GLDContextRec::clearBuffers, with setDepthCleared and
    // setStencilCleared).
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glUniform1f(scale, 1);
    glUniform4f(color, 1, 1, 1, 1);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glClearColor(0, 0, 0, 1);
    glClearDepthf(1);
    glClearStencil(0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    glEnable(GL_STENCIL_TEST);
    // Green at depth 0.75 everywhere (z = 0.5), marking the centre square with stencil 1.
    // gl_Position.z is 0: the vertex shader is shared, so the depth comes from glDepthRangef.
    glDepthRangef(0.75f, 0.75f);
    glStencilFunc(GL_ALWAYS, 0, 0xff);
    glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
    glUniform1f(scale, 1);
    glUniform4f(color, 0, 1, 0, 1);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDepthMask(GL_FALSE);
    glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
    glDepthFunc(GL_ALWAYS);
    glStencilFunc(GL_ALWAYS, 1, 0xff);
    glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
    glUniform1f(scale, 0.5f);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glFlush();
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDepthFunc(GL_LESS);
    glStencilOp(GL_KEEP, GL_KEEP, GL_KEEP);
    glUniform1f(scale, 1);
    // Red in front (depth 0.25) where the stencil is 1.
    glDepthRangef(0.25f, 0.25f);
    glStencilFunc(GL_EQUAL, 1, 0xff);
    glUniform4f(color, 1, 0, 0, 1);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glFlush();
    // Blue behind (depth 0.9) where it is not: the depth test keeps the green.
    glDepthRangef(0.9f, 0.9f);
    glStencilFunc(GL_NOTEQUAL, 1, 0xff);
    glUniform4f(color, 0, 0, 1, 1);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glDepthMask(GL_TRUE);
    glDepthRangef(0, 1);
    uint8_t pixels[kSize * kSize * 4];
    glReadPixels(0, 0, kSize, kSize, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
    const GLenum error = glGetError();
    unsigned red = 0, inside = 0, green = 0, outside = 0;
    for (int y = 0; y < kSize; ++y)
        for (int x = 0; x < kSize; ++x) {
            const uint8_t *p = pixels + (y * kSize + x) * 4;
            if (x >= 17 && x < 47 && y >= 17 && y < 47) {
                ++inside;
                red += p[0] == 255 && !p[1] && !p[2];
            } else if (x < 15 || x >= 49 || y < 15 || y >= 49) {
                ++outside;
                green += !p[0] && p[1] == 255 && !p[2];
            }
        }
    const uint8_t *corner = pixels;
    printf("GLES separate depth and stencil red %u/%u, green %u/%u (corner %u,%u,%u), error %#x\n",
           red, inside, green, outside, corner[0], corner[1], corner[2], error);
    return red == inside && green == outside && !error;
}
@end

int main(int argc, char **argv) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass(ProbeDelegate.class));
    }
}
