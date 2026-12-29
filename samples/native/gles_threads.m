// Two threads draw with OpenGL ES, each with a context of its own, and need the same new depth and stencil state at the
// same time (an App that plays two animations at once). 21D61 AppleMetalGLRenderer (0x21f180b6c) looks the state up in
// a table that all contexts share, makes one when there is none, and puts it into the table without holding it: the
// state of the slower thread replaces the other one, which goes on with its own. That is sound with a driver that
// answers equal descriptors with the same object, as AGXMetalG16P does (0x2216613fc; samplers 0x221655314).
#define GLES_SILENCE_DEPRECATION 1
#import <UIKit/UIKit.h>
#import <Metal/Metal.h>
#import <OpenGLES/EAGL.h>
#import <OpenGLES/ES2/gl.h>
#import <OpenGLES/ES2/glext.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

enum { Rounds = 3000 };
static atomic_int arrived[Rounds], wrong;

static GLuint compile(GLenum type, const char *source) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, NULL);
    glCompileShader(shader);
    return shader;
}
static void *draw(void *unused) {
    @autoreleasepool {
        EAGLContext *context = [[EAGLContext alloc] initWithAPI:kEAGLRenderingAPIOpenGLES2];
        [EAGLContext setCurrentContext:context];
        GLuint framebuffer, color, depth, program = glCreateProgram();
        glGenFramebuffers(1, &framebuffer);
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        glGenRenderbuffers(1, &color);
        glBindRenderbuffer(GL_RENDERBUFFER, color);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8_OES, 8, 8);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, color);
        glGenRenderbuffers(1, &depth);
        glBindRenderbuffer(GL_RENDERBUFFER, depth);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH24_STENCIL8_OES, 8, 8);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, depth);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) { printf("framebuffer\n"); exit(2); }
        glAttachShader(program, compile(GL_VERTEX_SHADER, "attribute vec2 p; void main() { gl_Position = vec4(p, 0.0, 1.0); }"));
        glAttachShader(program, compile(GL_FRAGMENT_SHADER, "precision mediump float; uniform vec4 c; void main() { gl_FragColor = c; }"));
        glBindAttribLocation(program, 0, "p");
        glLinkProgram(program);
        glUseProgram(program);
        const GLint place = glGetUniformLocation(program, "c");
        static const GLfloat corners[] = {-1, -1, 3, -1, -1, 3};
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, corners);
        glViewport(0, 0, 8, 8);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        glEnable(GL_STENCIL_TEST);
        for (int i = 0; i < Rounds; ++i) {
            const int green = i & 1;
            glUniform4f(place, !green, green, 0, 1);
            glStencilFunc(GL_ALWAYS, 0, i & 255);
            glStencilMask(1 + (i >> 8));
            glStencilOp(GL_KEEP, GL_KEEP, GL_INCR);
            atomic_fetch_add(&arrived[i], 1);
            while (atomic_load(&arrived[i]) < 2) {}
            glDrawArrays(GL_TRIANGLES, 0, 3);
            if (i % 100 < 98) continue;
            GLubyte pixel[4] = {0};
            glReadPixels(4, 4, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixel);
            if (pixel[0] != (green ? 0 : 255) || pixel[1] != (green ? 255 : 0) || glGetError()) atomic_store(&wrong, i + 1);
        }
        [EAGLContext setCurrentContext:nil];
    }
    return NULL;
}
static void states(void) {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    MTLDepthStencilDescriptor *d = [MTLDepthStencilDescriptor new];
    d.depthCompareFunction = MTLCompareFunctionLess;
    id<MTLDepthStencilState> one = [device newDepthStencilStateWithDescriptor:d], two = [device newDepthStencilStateWithDescriptor:d];
    d.label = @"named";
    id<MTLDepthStencilState> named = [device newDepthStencilStateWithDescriptor:d];
    MTLSamplerDescriptor *s = [MTLSamplerDescriptor new];
    s.minFilter = MTLSamplerMinMagFilterLinear;
    __weak id<MTLSamplerState> gone;
    BOOL same, kept;
    @autoreleasepool {
        id<MTLSamplerState> a = [device newSamplerStateWithDescriptor:s], b = [device newSamplerStateWithDescriptor:s];
        MTLSamplerDescriptor *other = [s copy];
        other.label = @"named";
        same = a == b && a != [device newSamplerStateWithDescriptor:other];
        gone = b;
    }
    kept = gone != nil; // the driver does not hold a sampler
    const BOOL again = [device newSamplerStateWithDescriptor:s] != nil;
    printf("depth states: %s, label %s; samplers: %s, let go %s, again %s\n", one == two ? "same" : "TWO", named != one ? "apart" : "IGNORED",
           same ? "same" : "TWO", kept ? "NO" : "yes", again ? "yes" : "NO");
    if (one != two || named == one || !same || kept || !again) atomic_store(&wrong, -1);
}

@interface ThreadsDelegate : UIResponder <UIApplicationDelegate>
@end
@implementation ThreadsDelegate
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    dispatch_async(dispatch_get_global_queue(0, 0), ^{
        states();
        pthread_t threads[2];
        for (int i = 0; i < 2; ++i) pthread_create(&threads[i], NULL, draw, NULL);
        for (int i = 0; i < 2; ++i) pthread_join(threads[i], NULL);
        printf("%s gles threads: %d rounds, wrong %d\n", atomic_load(&wrong) ? "FAIL" : "PASS", Rounds, atomic_load(&wrong));
        fflush(stdout);
        exit(atomic_load(&wrong) != 0);
    });
    return YES;
}
@end
int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(ThreadsDelegate.class)); }
}
