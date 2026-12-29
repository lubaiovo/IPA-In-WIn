// Every built-in function of GLSL ES 3.00 and the texture functions of the
// GLSL ES 1.00 extensions of iOS, compiled by the system's own GLSL compiler
// (libGLProgrammability), which calls AIR functions that no Metal source does:
// air.mod, the projective coordinates, packs of its own. Each expression fills
// one pixel of an RGBA32UI picture with the bits of its value; all its inputs
// are uniforms or textures. The arithmetic runs with highp and with mediump.
// Then every form of vertex data, and gl_VertexID and gl_InstanceID.
#define GLES_SILENCE_DEPRECATION 1
#import <Foundation/Foundation.h>
#import <OpenGLES/EAGL.h>
#import <OpenGLES/ES3/gl.h>
#import <OpenGLES/ES2/glext.h>
#include <math.h>
#include <stdio.h>

typedef struct { const char *expression; float value[4]; } Test;
static const float A[4] = {0.3f, -0.7f, 2.5f, -1.5f}, B[4] = {0.5f, 2.0f, -0.75f, 1.25f}, C[4] = {0.2f, 0.6f, 0.9f, 0.1f};
static const int I[4] = {-7, 5, 1 << 20, 3};
static const unsigned U[4] = {7, 4000000000u, 1, 12};
#define EACH(f) {f(0), f(1), f(2), f(3)}
#define MOD(k) A[k] - B[k] * floorf(A[k] / B[k])
#define MODF(k) A[k] - 0.4f * floorf(A[k] / 0.4f)
#define SMOOTH(k) hermite(0.0f, 1.0f, A[k])
static float limited(float x, float low, float high) { return fminf(fmaxf(x, low), high); }
static float hermite(float low, float high, float x) { const float t = limited((x - low) / (high - low), 0, 1); return t * t * (3 - 2 * t); }
#define F1(name, f) static float name##_(int k) { return f; }
F1(sin, sinf(A[k])) F1(cos, cosf(A[k])) F1(tan, tanf(A[k])) F1(asin, asinf(C[k])) F1(acos, acosf(C[k])) F1(atan, atanf(A[k]))
F1(atan2, atan2f(A[k], B[k])) F1(sinh, sinhf(A[k])) F1(cosh, coshf(A[k])) F1(tanh, tanhf(A[k])) F1(asinh, asinhf(A[k]))
F1(acosh, acoshf(C[k] + 1)) F1(atanh, atanhf(C[k])) F1(pow, powf(C[k], B[k])) F1(exp, expf(A[k])) F1(log, logf(C[k]))
F1(exp2, exp2f(A[k])) F1(log2, log2f(C[k])) F1(sqrt, sqrtf(C[k])) F1(rsqrt, 1 / sqrtf(C[k])) F1(floor, floorf(A[k]))
F1(trunc, truncf(A[k])) F1(ceil, ceilf(A[k])) F1(even, rintf(A[k])) F1(fract, A[k] - floorf(A[k])) F1(min, fminf(A[k], B[k]))
F1(max, fmaxf(A[k], B[k])) F1(clamp, limited(A[k], -0.5f, 0.5f)) F1(mix, A[k] + (B[k] - A[k]) * C[k]) F1(step, B[k] < A[k] ? 0 : 1)

static GLuint compile(GLenum type, NSString *source) {
    GLuint shader = glCreateShader(type);
    const char *text = source.UTF8String;
    glShaderSource(shader, 1, &text, NULL);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[2048] = {0};
        glGetShaderInfoLog(shader, sizeof log, NULL, log);
        printf("shader: %s\n", log);
        exit(2);
    }
    return shader;
}

static GLuint linked(NSString *vertex, NSString *fragment) {
    GLuint program = glCreateProgram();
    glAttachShader(program, compile(GL_VERTEX_SHADER, vertex));
    glAttachShader(program, compile(GL_FRAGMENT_SHADER, fragment));
    glLinkProgram(program);
    GLint ok = 0;
    glGetProgramiv(program, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[2048] = {0};
        glGetProgramInfoLog(program, sizeof log, NULL, log);
        printf("link: %s\n", log);
        exit(3);
    }
    return program;
}

static int wrong = 0, total = 0;
static void judge(const char *title, const char *expression, const float *got, const float *value, float tolerance) {
    ++total;
    for (int k = 0; k < 4; ++k) {
        if (isnan(value[k]) || fabsf(got[k] - value[k]) <= tolerance * fmaxf(1, fabsf(value[k]))) continue;
        ++wrong;
        printf("%s %s: %g %g %g %g instead of %g %g %g %g\n", title, expression, got[0], got[1], got[2], got[3], value[0], value[1], value[2], value[3]);
        return;
    }
}

static void uniforms(GLuint program) {
    glUseProgram(program);
    glUniform4fv(glGetUniformLocation(program, "a"), 1, A);
    glUniform4fv(glGetUniformLocation(program, "b"), 1, B);
    glUniform4fv(glGetUniformLocation(program, "c"), 1, C);
    glUniform4iv(glGetUniformLocation(program, "i"), 1, I);
    glUniform4uiv(glGetUniformLocation(program, "u"), 1, U);
    const char *samplers[] = {"flat2", "solid", "cube", "layers", "shade", "shadeCube", "shadeLayers", "ints", "words", "s", "sc", "sh"};
    const int units[] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 0, 2, 4};
    for (int k = 0; k < 12; ++k) glUniform1i(glGetUniformLocation(program, samplers[k]), units[k]);
}

// Draws one pixel for each expression and compares.
static void run(const char *title, NSString *head, const Test *tests, int count, float tolerance) {
    NSMutableString *fragment = [NSMutableString stringWithFormat:@"#version 300 es\n%@"
        "uniform vec4 a, b, c;\nuniform highp ivec4 i;\nuniform highp uvec4 u;\nout highp uvec4 color;\nin highp vec2 place;\n"
        "vec4 whole(vec4 x) { vec4 n; vec4 f = modf(x, n); return vec4(f.xy, n.zw); }\nvoid main() {\nhighp vec4 r = vec4(0);\n"
        "int k = int(gl_FragCoord.x);\n", head];
    for (int k = 0; k < count; ++k) [fragment appendFormat:@"vec4 r%d = vec4(%s);\n", k, tests[k].expression];
    for (int k = 0; k < count; ++k) [fragment appendFormat:@"if (k == %d) r = r%d;\n", k, k];
    [fragment appendString:@"color = floatBitsToUint(r);\n}\n"];
    const GLuint program = linked(@"#version 300 es\nout highp vec2 place;\nvoid main() { vec2 p = vec2(gl_VertexID & 1, gl_VertexID >> 1);"
                                 "place = p; gl_Position = vec4(p * 2.0 - 1.0, 0, 1); }", fragment);
    uniforms(program);
    glViewport(0, 0, count, 1);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    float *pixels = calloc(count, 16);
    glReadPixels(0, 0, count, 1, GL_RGBA_INTEGER, GL_UNSIGNED_INT, pixels);
    for (int k = 0; k < count; ++k) judge(title, tests[k].expression, pixels + 4 * k, tests[k].value, tolerance);
    free(pixels);
    printf("%s: %d expressions, error %#x\n", title, count, glGetError());
    fflush(stdout);
}

// The functions that work lane by lane once more, with vec3, vec2 and float.
static void lanes(const char *title, NSString *head, const Test *tests, int count, float tolerance) {
    static const char *whole[] = {"vec4(", ".x", "whole", "length", "distance", "dot", "normalize", "faceforward", "mat", "determinant", "inverse(", "outerProduct", "transpose", "lessThan"};
    NSRegularExpression *names = [NSRegularExpression regularExpressionWithPattern:@"\\b([abc])\\b(?!\\.)" options:0 error:NULL];
    Test *list = calloc(count * 3, sizeof *list);
    int n = 0;
    for (int k = 0; k < count; ++k) {
        BOOL other = NO;
        for (size_t w = 0; w < sizeof whole / sizeof *whole; ++w) other |= strstr(tests[k].expression, whole[w]) != NULL;
        if (other) continue;
        NSString *all = @(tests[k].expression);
        NSString *(^part)(NSString *) = ^(NSString *swizzle) {
            return [names stringByReplacingMatchesInString:all options:0 range:NSMakeRange(0, all.length) withTemplate:[@"$1." stringByAppendingString:swizzle]];
        };
        NSArray<NSString *> *forms = @[[NSString stringWithFormat:@"vec4(%@, %@, %@, %@)", part(@"x"), part(@"y"), part(@"z"), part(@"w")],
            [NSString stringWithFormat:@"vec4(%@, %@)", part(@"xy"), part(@"zw")], [NSString stringWithFormat:@"vec4(%@, %@)", part(@"xyz"), part(@"w")]];
        for (NSString *form in forms) {
            list[n].expression = strdup(form.UTF8String);
            memcpy(list[n++].value, tests[k].value, sizeof list->value);
        }
    }
    run(title, head, list, n, tolerance);
    for (int k = 0; k < n; ++k) free((char *)list[k].expression);
    free(list);
}

// A 4x4 picture whose level 0 holds x/3, y/3, layer; level 1 is 0.25, 0.75, layer, 0.5.
static void picture(GLenum target, GLenum face, int layer, int depth) {
    float base[4 * 4 * 4], small[2 * 2 * 4];
    for (int y = 0; y < 4; ++y) for (int x = 0; x < 4; ++x) {
        const float p[4] = {x / 4.0f, y / 4.0f, layer / 4.0f, 1};
        memcpy(base + (y * 4 + x) * 4, p, 16);
    }
    for (int n = 0; n < 4; ++n) { const float p[4] = {0.25f, 0.75f, layer / 4.0f, 0.5f}; memcpy(small + n * 4, p, 16); }
    if (depth) {
        glTexSubImage3D(target, 0, 0, 0, layer, 4, 4, 1, GL_RGBA, GL_FLOAT, base);
        if (target != GL_TEXTURE_3D || layer < depth / 2) glTexSubImage3D(target, 1, 0, 0, layer, 2, 2, 1, GL_RGBA, GL_FLOAT, small);
    } else {
        glTexSubImage2D(face, 0, 0, 0, 4, 4, GL_RGBA, GL_FLOAT, base);
        glTexSubImage2D(face, 1, 0, 0, 2, 2, GL_RGBA, GL_FLOAT, small);
    }
}
static void sampling(GLenum target, BOOL shadow) {
    glTexParameteri(target, GL_TEXTURE_MIN_FILTER, shadow ? GL_NEAREST : GL_NEAREST_MIPMAP_NEAREST);
    glTexParameteri(target, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(target, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(target, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    if (!shadow) return;
    glTexParameteri(target, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
    glTexParameteri(target, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
}
static void textures(void) {
    GLuint names[9];
    glGenTextures(9, names);
    const GLenum targets[9] = {GL_TEXTURE_2D, GL_TEXTURE_3D, GL_TEXTURE_CUBE_MAP, GL_TEXTURE_2D_ARRAY, GL_TEXTURE_2D, GL_TEXTURE_CUBE_MAP,
                               GL_TEXTURE_2D_ARRAY, GL_TEXTURE_2D, GL_TEXTURE_2D};
    for (int k = 0; k < 9; ++k) {
        glActiveTexture(GL_TEXTURE0 + k);
        glBindTexture(targets[k], names[k]);
        const GLenum format = k < 4 ? GL_RGBA16F : k < 7 ? GL_DEPTH_COMPONENT32F : k == 7 ? GL_RGBA32I : GL_RGBA32UI;
        if (targets[k] == GL_TEXTURE_3D || targets[k] == GL_TEXTURE_2D_ARRAY) glTexStorage3D(targets[k], k < 4 ? 2 : 1, format, 4, 4, 4);
        else glTexStorage2D(targets[k], k < 4 ? 2 : 1, format, 4, 4);
        sampling(targets[k], k >= 4 && k < 7);
        if (k >= 7) glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    }
    glActiveTexture(GL_TEXTURE0); picture(GL_TEXTURE_2D, GL_TEXTURE_2D, 0, 0);
    glActiveTexture(GL_TEXTURE1); for (int n = 0; n < 4; ++n) picture(GL_TEXTURE_3D, 0, n, 4);
    glActiveTexture(GL_TEXTURE2); for (int n = 0; n < 6; ++n) picture(GL_TEXTURE_CUBE_MAP, GL_TEXTURE_CUBE_MAP_POSITIVE_X + n, n, 0);
    glActiveTexture(GL_TEXTURE3); for (int n = 0; n < 4; ++n) picture(GL_TEXTURE_2D_ARRAY, 0, n, 4);
    float depth[4][16]; // the left half is 0.25 deep, the right half 0.75
    for (int k = 0; k < 64; ++k) depth[k / 16][k % 16] = k % 4 < 2 ? 0.25f : 0.75f;
    glActiveTexture(GL_TEXTURE4); glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 4, 4, GL_DEPTH_COMPONENT, GL_FLOAT, depth);
    glActiveTexture(GL_TEXTURE5);
    for (int n = 0; n < 6; ++n) glTexSubImage2D(GL_TEXTURE_CUBE_MAP_POSITIVE_X + n, 0, 0, 0, 4, 4, GL_DEPTH_COMPONENT, GL_FLOAT, depth);
    glActiveTexture(GL_TEXTURE6); glTexSubImage3D(GL_TEXTURE_2D_ARRAY, 0, 0, 0, 0, 4, 4, 4, GL_DEPTH_COMPONENT, GL_FLOAT, depth);
    int whole[64]; unsigned words[64];
    for (int k = 0; k < 64; ++k) whole[k] = k - 32, words[k] = k + 100;
    glActiveTexture(GL_TEXTURE7); glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 4, 4, GL_RGBA_INTEGER, GL_INT, whole);
    glActiveTexture(GL_TEXTURE8); glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 4, 4, GL_RGBA_INTEGER, GL_UNSIGNED_INT, words);
    printf("textures: error %#x\n", glGetError());
}

static GLuint target(GLenum format, int width) {
    GLuint buffer = 0, framebuffer = 0;
    glGenRenderbuffers(1, &buffer);
    glBindRenderbuffer(GL_RENDERBUFFER, buffer);
    glRenderbufferStorage(GL_RENDERBUFFER, format, width, 1);
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, buffer);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) { printf("incomplete framebuffer\n"); exit(4); }
    return framebuffer;
}

// Vertex data of every type and lane count that OpenGL ES 3.0 takes, normalized
// or not, for floating point and for integer inputs. The renderer hands each to
// Metal as it is, also three lanes of 8 or 16 bits. A point shows vertex 2.
static double field(GLenum type, const unsigned char *p, int lane, BOOL normalized) {
    signed char b; short s; unsigned short us; int i; unsigned u; float f;
    switch (type) {
    case GL_BYTE: memcpy(&b, p + lane, 1); return normalized ? fmax(b / 127.0, -1) : b;
    case GL_UNSIGNED_BYTE: return normalized ? p[lane] / 255.0 : p[lane];
    case GL_SHORT: memcpy(&s, p + 2 * lane, 2); return normalized ? fmax(s / 32767.0, -1) : s;
    case GL_UNSIGNED_SHORT: memcpy(&us, p + 2 * lane, 2); return normalized ? us / 65535.0 : us;
    case GL_HALF_FLOAT: { __fp16 h; memcpy(&h, p + 2 * lane, 2); return h; }
    case GL_INT: memcpy(&i, p + 4 * lane, 4); return normalized ? fmax(i / 2147483647.0, -1) : i;
    case GL_UNSIGNED_INT: memcpy(&u, p + 4 * lane, 4); return normalized ? u / 4294967295.0 : u;
    case GL_FIXED: memcpy(&i, p + 4 * lane, 4); return i / 65536.0;
    case GL_FLOAT: memcpy(&f, p + 4 * lane, 4); return f;
    }
    memcpy(&u, p, 4); // the packed types, x in the low bits
    const int width = lane < 3 ? 10 : 2;
    const unsigned raw = u >> 10 * lane & ((1u << width) - 1);
    if (type == GL_UNSIGNED_INT_2_10_10_10_REV) return normalized ? raw / (double)((1u << width) - 1) : raw;
    const int whole = (int)(raw << (32 - width)) >> (32 - width);
    return normalized ? fmax(whole / (double)((1 << (width - 1)) - 1), -1) : whole;
}
static void vertices(void) {
    target(GL_RGBA32UI, 128);
    glViewport(0, 0, 128, 1);
    GLuint programs[3];
    const char *kinds[] = {"vec4", "ivec4", "uvec4"};
    for (int k = 0; k < 3; ++k)
        programs[k] = linked([NSString stringWithFormat:@"#version 300 es\nlayout(location = 2) in highp %s value;\nuniform float at;\nflat out highp vec4 seen;\n"
            "void main() { seen = vec4(value); gl_PointSize = 1.0; gl_Position = vec4((at + 0.5) / 64.0 - 1.0, 0, 0, 1); }", kinds[k]],
            @"#version 300 es\nflat in highp vec4 seen;\nout highp uvec4 color;\nvoid main() { color = floatBitsToUint(seen); }");
    static const GLenum types[] = {GL_BYTE, GL_UNSIGNED_BYTE, GL_SHORT, GL_UNSIGNED_SHORT, GL_INT, GL_UNSIGNED_INT, GL_HALF_FLOAT, GL_FIXED, GL_FLOAT,
                                   GL_INT_2_10_10_10_REV, GL_UNSIGNED_INT_2_10_10_10_REV};
    static const int widths[] = {1, 1, 2, 2, 4, 4, 2, 4, 4, 1, 1}; // of a lane; the packed ones as a whole of four
    unsigned char data[72];
    struct { char name[48]; float value[4]; } tests[128];
    int count = 0;
    GLuint buffer;
    glGenBuffers(1, &buffer);
    glEnableVertexAttribArray(2);
    for (int kind = 0; kind < 3; ++kind) for (int type = 0; type < 11; ++type) for (int size = 1; size <= 4; ++size) for (int normalized = 0; normalized < 2; ++normalized) {
        const BOOL whole = kind > 0, packed = type >= 9;
        if (whole ? normalized || type > 5 || (type & 1) != kind - 1 : (packed && size < 4) || (normalized && type >= 6 && type <= 8)) continue;
        for (int k = 0; k < 64; ++k) data[k] = (unsigned char)(k * 53 + 91 + type);
        if (types[type] == GL_FLOAT) for (int k = 0; k < 16; ++k) { const float f = k * 0.75f - 3; memcpy(data + 4 * k, &f, 4); }
        if (types[type] == GL_HALF_FLOAT) for (int k = 0; k < 32; ++k) { const __fp16 f = k * 0.75f - 3; memcpy(data + 2 * k, &f, 2); }
        const int stride = widths[type] * size;
        glBindBuffer(GL_ARRAY_BUFFER, buffer);
        glBufferData(GL_ARRAY_BUFFER, 4 * stride, data, GL_STREAM_DRAW);
        if (whole) glVertexAttribIPointer(2, size, types[type], 0, 0);
        else glVertexAttribPointer(2, size, types[type], normalized, 0, 0);
        for (int lane = 0; lane < 4; ++lane) tests[count].value[lane] = lane < size ? (float)field(types[type], data + 2 * stride, lane, normalized) : lane == 3;
        snprintf(tests[count].name, sizeof tests[count].name, "%s type %#x x%d%s", kinds[kind], types[type], size, normalized ? " normalized" : "");
        glUseProgram(programs[kind]);
        glUniform1f(glGetUniformLocation(programs[kind], "at"), count++);
        glDrawArrays(GL_POINTS, 2, 1);
    }
    float *pixels = calloc(128, 16);
    glReadPixels(0, 0, 128, 1, GL_RGBA_INTEGER, GL_UNSIGNED_INT, pixels);
    for (int k = 0; k < count; ++k) judge("vertex data", tests[k].name, pixels + 4 * k, tests[k].value, 1e-3f);
    printf("vertex data: %d forms, error %#x\n", count, glGetError());

    // gl_InstanceID and a three-byte value that advances every second instance;
    // gl_VertexID of an indexed draw.
    const GLuint program = linked(@"#version 300 es\nlayout(location = 2) in highp vec3 value;\nflat out highp vec4 seen;\nvoid main() { seen = vec4(value.xz, gl_InstanceID, gl_VertexID);"
        " gl_PointSize = 1.0; gl_Position = vec4((float(gl_InstanceID) + 0.5) / 64.0 - 1.0, 0, 0, 1); }",
        @"#version 300 es\nflat in highp vec4 seen;\nout highp uvec4 color;\nvoid main() { color = floatBitsToUint(seen); }");
    glUseProgram(program);
    for (int k = 0; k < 12; ++k) data[k] = (unsigned char)(k + 40);
    glBufferData(GL_ARRAY_BUFFER, 12, data, GL_STREAM_DRAW);
    glVertexAttribPointer(2, 3, GL_UNSIGNED_BYTE, GL_FALSE, 0, 0);
    glVertexAttribDivisor(2, 2);
    const unsigned short one = 5;
    GLuint indices;
    glGenBuffers(1, &indices);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, indices);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, 2, &one, GL_STATIC_DRAW);
    glDrawElementsInstanced(GL_POINTS, 1, GL_UNSIGNED_SHORT, 0, 8);
    glReadPixels(0, 0, 8, 1, GL_RGBA_INTEGER, GL_UNSIGNED_INT, pixels);
    for (int k = 0; k < 8; ++k) judge("instances", "vec4(value.xz, gl_InstanceID, gl_VertexID)", pixels + 4 * k, (float[4]){40 + k / 2 * 3, 42 + k / 2 * 3, k, 5}, 0);
    // The same numbers for plain draws, with data that the renderer passes on
    // as it is and data that it must rearrange.
    glVertexAttribDivisor(2, 0);
    for (int k = 0; k < 6; ++k) for (int l = 0; l < 3; ++l) ((float *)(void *)data)[3 * k + l] = 10 * k + l;
    glBufferData(GL_ARRAY_BUFFER, 72, data, GL_STREAM_DRAW);
    for (int k = 0; k < 4; ++k) {
        if (k & 1) glVertexAttribPointer(2, 3, GL_UNSIGNED_BYTE, GL_FALSE, 0, 0);
        else glVertexAttribPointer(2, 3, GL_FLOAT, GL_FALSE, 0, 0);
        if (k & 2) glDrawElements(GL_POINTS, 1, GL_UNSIGNED_SHORT, 0);
        else glDrawArrays(GL_POINTS, 5, 1);
        glReadPixels(0, 0, 1, 1, GL_RGBA_INTEGER, GL_UNSIGNED_INT, pixels);
        const float bytes[4] = {data[15], data[17], 0, 5}, plain[4] = {50, 52, 0, 5};
        judge("one instance", k & 2 ? "an indexed draw" : "a draw", pixels, k & 1 ? bytes : plain, 0);
    }
    glDisableVertexAttribArray(2);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    free(pixels);
    printf("instances: error %#x\n", glGetError());
}

// Drawing into textures with fewer than four channels. AppleMetalGLRenderer lets the writes of every GL texture go
// through its swizzle, which names 0 and 1 for the channels that the format has not. The missing alpha is one to
// blending and to glReadPixels: over a clear with alpha 0, DST_ALPHA takes all of the source.
static void channels(void) {
    static const struct { const char *name; GLenum format; BOOL swizzled; float value[4]; } targets[] = {
        {"RGBA8", GL_RGBA8, NO, {0.2f, 0.4f, 0.6f, 0}}, {"RGB8", GL_RGB8, NO, {0.8f, 0.6f, 0.2f, 1}}, {"RGB", GL_RGB, NO, {0.8f, 0.6f, 0.2f, 1}},
        {"RGB565", GL_RGB565, NO, {0.8f, 0.6f, 0.2f, 1}}, {"RG8", GL_RG8, NO, {0.8f, 0.6f, 0, 1}}, {"R8", GL_R8, NO, {0.8f, 0, 0, 1}},
        {"RGB sampled", GL_RGB, YES, {0.8f, 0.6f, 0.2f, 1}}, {"RG8 sampled", GL_RG8, YES, {0.8f, 0.6f, 0, 1}}, {"R8 sampled", GL_R8, YES, {0.8f, 0, 0, 1}}};
    NSString *vertex = @"#version 300 es\nout highp vec2 place;\nvoid main() { vec2 p = vec2(gl_VertexID & 1, gl_VertexID >> 1);"
                        "place = p; gl_Position = vec4(p * 2.0 - 1.0, 0, 1); }";
    const GLuint color = linked(vertex, @"#version 300 es\nout highp vec4 color;\nvoid main() { color = vec4(0.8, 0.6, 0.2, 0.5); }");
    const GLuint copy = linked(vertex, @"#version 300 es\nuniform highp sampler2D from;\nin highp vec2 place;\nout highp vec4 color;\nvoid main() { color = texture(from, place); }");
    GLuint whole = 0, framebuffer = 0, plain = 0;
    glGenTextures(1, &plain);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, plain);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 4, 4);
    glGenFramebuffers(1, &whole);
    glBindFramebuffer(GL_FRAMEBUFFER, whole);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, plain, 0);
    glGenFramebuffers(1, &framebuffer);
    glViewport(0, 0, 4, 4);
    for (size_t k = 0; k < sizeof targets / sizeof *targets; ++k) {
        GLuint texture = 0;
        glGenTextures(1, &texture);
        glBindTexture(GL_TEXTURE_2D, texture);
        if (targets[k].format == GL_RGB) glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, 4, 4, 0, GL_RGB, GL_UNSIGNED_BYTE, NULL);
        else glTexStorage2D(GL_TEXTURE_2D, 1, targets[k].format, 4, 4);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
        const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
        if (status != GL_FRAMEBUFFER_COMPLETE) { printf("%s framebuffer: %#x\n", targets[k].name, status); ++wrong; continue; }
        glClearColor(0.2f, 0.4f, 0.6f, 0);
        glClear(GL_COLOR_BUFFER_BIT);
        glEnable(GL_BLEND);
        glBlendFunc(GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA);
        glUseProgram(color);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glDisable(GL_BLEND);
        if (targets[k].swizzled) {
            glBindFramebuffer(GL_FRAMEBUFFER, whole);
            glUseProgram(copy);
            glUniform1i(glGetUniformLocation(copy, "from"), 0);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        }
        uint8_t bytes[4] = {9, 9, 9, 9};
        glReadPixels(1, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, bytes);
        const float got[4] = {bytes[0] / 255.0f, bytes[1] / 255.0f, bytes[2] / 255.0f, bytes[3] / 255.0f};
        judge("channels", targets[k].name, got, targets[k].value, targets[k].format == GL_RGB565 ? 0.03f : 0.005f);
        glDeleteTextures(1, &texture);
    }
    printf("channels: error %#x\n", glGetError());
}

// ASTC textures: void-extent blocks of one color. AppleMetalGLRenderer keeps the linear ones in Metal's HDR format and
// samples a view of the LDR one.
static void compressed(void) {
    static const struct { const char *name; GLenum format; float value[4]; } kinds[] = {
        {"ASTC 4x4", 0x93b0, {1, 0.502f, 0.2f, 1}}, {"ASTC 5x5", 0x93b2, {1, 0.502f, 0.2f, 1}}, {"ASTC 8x8", 0x93b7, {1, 0.502f, 0.2f, 1}},
        {"ASTC 5x5 sRGB", 0x93d2, {1, 0.2159f, 0.0331f, 1}}};
    const GLuint copy = linked(@"#version 300 es\nout highp vec2 place;\nvoid main() { vec2 p = vec2(gl_VertexID & 1, gl_VertexID >> 1);"
                                "place = p; gl_Position = vec4(p * 2.0 - 1.0, 0, 1); }",
                               @"#version 300 es\nuniform highp sampler2D from;\nin highp vec2 place;\nout highp vec4 color;\nvoid main() { color = texture(from, place); }");
    GLuint names[2], framebuffer = 0;
    glGenTextures(2, names);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, names[0]);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 4, 4);
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, names[0], 0);
    glViewport(0, 0, 4, 4);
    glUseProgram(copy);
    glUniform1i(glGetUniformLocation(copy, "from"), 0);
    glBindTexture(GL_TEXTURE_2D, names[1]);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    const uint8_t block[16] = {0xfc, 0xfd, 255, 255, 255, 255, 255, 255, 0xff, 0xff, 0x80, 0x80, 0x33, 0x33, 0xff, 0xff};
    uint8_t blocks[4][16];
    for (int k = 0; k < 4; ++k) memcpy(blocks[k], block, 16);
    for (size_t k = 0; k < sizeof kinds / sizeof *kinds; ++k) {
        const int side = k == 0 ? 8 : k == 2 ? 16 : 10; // two blocks by two
        glCompressedTexImage2D(GL_TEXTURE_2D, 0, kinds[k].format, side, side, 0, sizeof blocks, blocks);
        glClear(GL_COLOR_BUFFER_BIT);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        uint8_t bytes[4] = {9, 9, 9, 9};
        glReadPixels(1, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, bytes);
        const float got[4] = {bytes[0] / 255.0f, bytes[1] / 255.0f, bytes[2] / 255.0f, bytes[3] / 255.0f};
        judge("compressed", kinds[k].name, got, kinds[k].value, 0.005f);
    }
    printf("compressed: error %#x\n", glGetError());
}

int main(void) {
    @autoreleasepool {
        EAGLContext *context = [[EAGLContext alloc] initWithAPI:kEAGLRenderingAPIOpenGLES3];
        [EAGLContext setCurrentContext:context];
        target(GL_RGBA32UI, 128);
        GLuint array = 0;
        glGenVertexArrays(1, &array);
        glBindVertexArray(array);
        textures();
        const float n = NAN;
        const Test arithmetic[] = {
            {"mod(a, b)", EACH(MOD)}, {"mod(a, 0.4 + 0.0 * a.x)", EACH(MODF)}, {"vec4(mod(a.x, b.x), mod(a.xy, b.xy), 0)", {MOD(0), MOD(0), MOD(1), 0}},
            {"radians(a)", {A[0] * (float)M_PI / 180, A[1] * (float)M_PI / 180, A[2] * (float)M_PI / 180, A[3] * (float)M_PI / 180}},
            {"degrees(a)", {A[0] * 180 / (float)M_PI, A[1] * 180 / (float)M_PI, A[2] * 180 / (float)M_PI, A[3] * 180 / (float)M_PI}},
            {"sin(a)", EACH(sin_)}, {"cos(a)", EACH(cos_)}, {"tan(a)", EACH(tan_)}, {"asin(c)", EACH(asin_)}, {"acos(c)", EACH(acos_)},
            {"atan(a)", EACH(atan_)}, {"atan(a, b)", EACH(atan2_)}, {"sinh(a)", EACH(sinh_)}, {"cosh(a)", EACH(cosh_)}, {"tanh(a)", EACH(tanh_)},
            {"asinh(a)", EACH(asinh_)}, {"acosh(c + 1.0)", EACH(acosh_)}, {"atanh(c)", EACH(atanh_)}, {"pow(c, b)", EACH(pow_)}, {"exp(a)", EACH(exp_)},
            {"log(c)", EACH(log_)}, {"exp2(a)", EACH(exp2_)}, {"log2(c)", EACH(log2_)}, {"sqrt(c)", EACH(sqrt_)}, {"inversesqrt(c)", EACH(rsqrt_)},
            {"abs(a)", {0.3f, 0.7f, 2.5f, 1.5f}}, {"sign(a)", {1, -1, 1, -1}}, {"floor(a)", EACH(floor_)}, {"trunc(a)", EACH(trunc_)},
            {"round(a.xyxy * 2.0)", {1, -1, 1, -1}}, {"roundEven(a)", EACH(even_)}, {"ceil(a)", EACH(ceil_)}, {"fract(a)", EACH(fract_)}, {"min(a, b)", EACH(min_)},
            {"max(a, b)", EACH(max_)}, {"min(a, 0.1)", {0.1f, -0.7f, 0.1f, -1.5f}}, {"clamp(a, -0.5, 0.5)", EACH(clamp_)}, {"mix(a, b, c)", EACH(mix_)},
            {"mix(a, b, 0.25)", {0.35f, -0.025f, 1.6875f, -0.8125f}}, {"mix(a, b, lessThan(a, b))", {0.5f, 2, 2.5f, 1.25f}}, {"step(a, b)", EACH(step_)},
            {"smoothstep(0.0, 1.0, a)", EACH(SMOOTH)}, {"whole(a)", {0.3f, -0.7f, 2, -1}}, {"isnan(a)", {0, 0, 0, 0}}, {"isinf(a / (b - b))", {1, 1, 1, 1}},
            {"length(a)", {sqrtf(0.09f + 0.49f + 6.25f + 2.25f), sqrtf(9.08f), sqrtf(9.08f), sqrtf(9.08f)}},
            {"distance(a, b)", {sqrtf(0.04f + 7.29f + 10.5625f + 7.5625f), n, n, n}}, {"dot(a, b)", {0.15f - 1.4f - 1.875f - 1.875f, n, n, n}},
            {"vec4(cross(a.xyz, b.xyz), 1)", {-0.7f * -0.75f - 2.5f * 2, 2.5f * 0.5f + 0.3f * 0.75f, 0.3f * 2 + 0.7f * 0.5f, 1}},
            {"normalize(a)", {0.3f / sqrtf(9.08f), -0.7f / sqrtf(9.08f), 2.5f / sqrtf(9.08f), -1.5f / sqrtf(9.08f)}},
            {"faceforward(a, b, c)", {-0.3f, 0.7f, -2.5f, 1.5f}}, // dot(c, b) = 0.75: turned round
            {"vec4(reflect(a.xy, vec2(0.6, 0.8)), refract(vec2(0.6, -0.8), vec2(0, 1), 0.5))",
             {0.3f + 2 * 0.38f * 0.6f, -0.7f + 2 * 0.38f * 0.8f, 0.3f, -sqrtf(1 - 0.25f * 0.36f)}},
            {"matrixCompMult(mat2(a), mat2(b))", {0.15f, -1.4f, -1.875f, -1.875f}}, {"outerProduct(a.xy, b.xy)", {0.15f, -0.35f, 0.6f, -1.4f}},
            {"transpose(mat2(a))", {0.3f, 2.5f, -0.7f, -1.5f}}, {"determinant(mat2(a))", {-0.45f + 1.75f, n, n, n}},
            {"inverse(mat2(a))", {-1.5f / 1.3f, 0.7f / 1.3f, -2.5f / 1.3f, 0.3f / 1.3f}}, {"mat4(a, b, c, a) * c", {0.57f, 1.53f, 1.11f, 0.39f}},
            {"vec4(lessThan(a, b))", {1, 1, 0, 1}}, {"vec4(greaterThanEqual(a, b))", {0, 0, 1, 0}}, {"vec4(not(equal(a, a)))", {0, 0, 0, 0}},
            {"vec4(any(lessThan(a, b)), all(lessThan(a, b)), notEqual(a.xy, b.xy))", {1, 0, 1, 1}},
            {"vec4(dFdx(place.x * 128.0), dFdy(place.y), fwidth(place.x * 128.0), 0)", {n, 1, n, 0}},
        };
        run("highp", @"precision highp float;\n", arithmetic, sizeof arithmetic / sizeof *arithmetic, 2e-3f);
        run("mediump", @"precision mediump float;\n", arithmetic, sizeof arithmetic / sizeof *arithmetic, 1.5e-2f);
        lanes("highp lanes", @"precision highp float;\n", arithmetic, sizeof arithmetic / sizeof *arithmetic, 2e-3f);
        lanes("mediump lanes", @"precision mediump float;\n", arithmetic, sizeof arithmetic / sizeof *arithmetic, 1.5e-2f);
#define M3 "mat3(a.xyz, b.xyz, c.xyz)"
#define M4 "mat4(a, b, c, vec4(1, 2, 3, 4))"
        const Test sizes[] = {
            {"vec4(dot(a.x, b.x), dot(a.xy, b.xy), dot(a.xyz, b.xyz), length(a.w))", {0.15f, -1.25f, -3.125f, 1.5f}},
            {"vec4(length(a.xy), length(a.xyz), distance(a.x, b.y), distance(a.xyz, b.xyz))", {sqrtf(0.58f), sqrtf(6.83f), 1.7f, sqrtf(17.8925f)}},
            {"vec4(normalize(a.y), normalize(a.xy), distance(a.xy, b.xy))", {-1, 0.3f / sqrtf(0.58f), -0.7f / sqrtf(0.58f), sqrtf(7.33f)}},
            {"vec4(normalize(a.xyz), 0)", {0.3f / sqrtf(6.83f), -0.7f / sqrtf(6.83f), 2.5f / sqrtf(6.83f), 0}},
            {"vec4(faceforward(a.x, b.x, c.x), reflect(a.x, 1.0 + c.x - c.x), refract(a.x, 1.0, 0.5), 0)", {-0.3f, -0.3f, -sqrtf(0.7725f), 0}},
            {"vec4(faceforward(a.xy, b.xy, c.xy), faceforward(a.zw, b.zw, c.zw))", {-0.3f, 0.7f, 2.5f, -1.5f}},
            {"vec4(reflect(a.xyz, vec3(0.6, 0, 0.8)), 0)", {-2.316f, -0.7f, -0.988f, 0}},
            {"vec4(refract(vec3(0.6, 0, -0.8), vec3(0, 0, 1), 0.5), 0)", {0.3f, 0, -sqrtf(0.91f), 0}},
            {"vec4(refract(vec2(0.8, -0.6), vec2(0, 1), 2.0), 0, 0)", {0, 0, 0, 0}}, // total reflection
            {"vec4(" M3 " * c.xyz, 0)", {0.54f, 1.6f, 0.86f, 0}}, {"vec4(c.xyz * " M3 ", 0)", {1.89f, 0.625f, 1.21f, 0}},
            {"vec4(determinant(" M3 "), determinant(" M4 "), 0, 0)", {0.845f, 3.485f, 0, 0}},
            {"vec4(inverse(" M3 ") * (" M3 " * c.xyz), 1)", {0.2f, 0.6f, 0.9f, 1}}, {"inverse(" M4 ") * (" M4 " * c)", {0.2f, 0.6f, 0.9f, 0.1f}},
            {"vec4(mat2x3(a.xyz, b.xyz) * c.xy, 0)", {0.36f, 1.06f, 0.05f, 0}}, {"mat3x4(a, b, c) * c.xyz", {0.54f, 1.6f, 0.86f, 0.54f}},
            {"vec4(transpose(mat2x3(a.xyz, b.xyz)) * c.xyz, 0, 0)", {1.89f, 0.625f, 0, 0}}, {"(" M4 " * " M4 ")[3]", {5.9f, 13.1f, 15.7f, 17.3f}},
            {M4 "[i.w - 1]", {0.2f, 0.6f, 0.9f, 0.1f}}, {"vec4(a[i.w], float[3](a.x, b.x, c.x)[i.w - 1], vec2[2](a.xy, b.xy)[i.w / 2])", {-1.5f, 0.2f, 0.5f, 2}},
            {"vec4(mix(a.x, b.x, a.x < b.x), mix(a.xyz, b.xyz, bvec3(true, false, true)))", {0.5f, 0.5f, -0.7f, -0.75f}},
            {"vec4(any(bvec2(a.x < 0.0, a.y < 0.0)), all(bvec3(a.x > 0.0, a.y > 0.0, true)), a.x > 0.0 ^^ a.y > 0.0, !(a.x > 0.0))", {1, 0, 1, 0}},
            {"vec4(abs(i.x), sign(i.x), min(i.x, 4), max(i.y, 9))", {7, -1, -7, 9}}, {"vec4(clamp(i.xy, -2, 4), min(u.xy, 9u))", {-2, 4, 7, 9}},
            {"vec4(abs(i.xyw), clamp(u.x, 1u, 5u))", {7, 5, 3, 5}}, {"vec4(max(u.xzw, 9u), i.x * i.y)", {9, 9, 12, -35}},
            {"vec4(uvec2(b.yy), ivec2(a.zw))", {2, 2, 2, -1}}, {"vec4(bvec4(a.x, i.x, u.x, 0))", {1, 1, 1, 0}},
        };
        run("sizes", @"precision highp float;\nprecision highp int;\n", sizes, sizeof sizes / sizeof *sizes, 2e-3f);
        const Test bits[] = {
            {"abs(i)", {7, 5, 1 << 20, 3}}, {"sign(i)", {-1, 1, 1, 1}}, {"min(i, 4)", {-7, 4, 4, 3}}, {"max(i, ivec4(1, 9, 2, 3))", {1, 9, 1 << 20, 3}},
            {"clamp(i, -2, 4)", {-2, 4, 4, 3}}, {"min(u, 9u)", {7, 9, 1, 9}}, {"max(u, 9u)", {9, 4e9f, 9, 12}}, {"clamp(u, 2u, 10u)", {7, 10, 2, 10}},
            {"i % 4", {n, 1, 0, 3}}, {"i / 2", {-3, 2, 1 << 19, 1}}, {"u % 5u", {2, 0, 1, 2}}, {"u / 3u", {2, 1333333333.0f, 0, 4}}, {"i >> 1", {-4, 2, 1 << 19, 1}},
            {"u >> 28u", {0, 14, 0, 0}}, {"(i & 6) | 8", {8, 12, 8, 10}}, {"ivec4(~u ^ 1u)", {-7, 294967296.0f, -1, -14}}, {"intBitsToFloat(floatBitsToInt(a))", {0.3f, -0.7f, 2.5f, -1.5f}},
            {"uintBitsToFloat(floatBitsToUint(a))", {0.3f, -0.7f, 2.5f, -1.5f}}, {"vec4(unpackSnorm2x16(packSnorm2x16(a.xy)), 0, 1)", {0.3f, -0.7f, 0, 1}},
            {"vec4(unpackUnorm2x16(packUnorm2x16(c.xy)), 0, 1)", {0.2f, 0.6f, 0, 1}}, {"vec4(unpackHalf2x16(packHalf2x16(a.xz)), 0, 1)", {0.3f, 2.5f, 0, 1}},
            {"vec4(packSnorm2x16(vec2(1, -1) * step(0.0, c.x)), packUnorm2x16(vec2(1, 0) * step(0.0, c.x)), packHalf2x16(vec2(1, 2) * step(0.0, c.x)), 0)",
             {2147581952.0f, 65535, 1073757184.0f, 0}},
            {"vec4(notEqual(i, ivec4(-7, 5, 0, 0)))", {0, 0, 1, 1}}, {"vec4(greaterThan(u, uvec4(8)))", {0, 1, 0, 1}}, {"vec4(i) + vec4(uvec4(a.zzzz))", {-5, 7, (1 << 20) + 2, 5}},
            {"vec4(gl_FrontFacing, gl_FragCoord.y, gl_FragCoord.zw)", {1, 0.5f, 0.5f, 1}},
        };
        run("integers", @"precision highp float;\nprecision highp int;\n", bits, sizeof bits / sizeof *bits, 2e-4f);
        // Texel (2, 1) of a picture is 0.5, 0.25, layer / 4, 1; p = (0.625, 0.375).
#define P "(c.xy + vec2(0.425, -0.225))"
        const Test sampled[] = {
            {"textureSize(flat2, 0).xyxy", {4, 4, 4, 4}}, {"vec4(textureSize(flat2, 1), textureSize(cube, 1))", {2, 2, 2, 2}},
            {"vec4(textureSize(solid, 0), 0)", {4, 4, 4, 0}}, {"vec4(textureSize(layers, 1), 0)", {2, 2, 4, 0}}, {"vec4(textureSize(shade, 0), textureSize(shadeCube, 0))", {4, 4, 4, 4}},
            {"vec4(textureSize(shadeLayers, 0), 0)", {4, 4, 4, 0}},
            {"texture(flat2, " P ")", {0.5f, 0.25f, 0, 1}}, {"texture(flat2, " P ", -4.0)", {0.5f, 0.25f, 0, 1}}, {"texture(flat2, " P ", 5.0)", {n, n, 0, n}},
            {"textureLod(flat2, " P ", 0.0)", {0.5f, 0.25f, 0, 1}}, {"textureLod(flat2, " P ", 1.0)", {0.25f, 0.75f, 0, 0.5f}},
            {"textureOffset(flat2, " P ", ivec2(1, 2))", {0.75f, 0.75f, 0, 1}}, {"textureLodOffset(flat2, " P ", 0.0, ivec2(-1, 1))", {0.25f, 0.5f, 0, 1}},
            {"texelFetch(flat2, ivec2(3, 2), 0)", {0.75f, 0.5f, 0, 1}}, {"texelFetchOffset(flat2, i.ww - 2, 0, ivec2(1, 2))", {0.5f, 0.75f, 0, 1}},
            {"textureProj(flat2, vec3(" P " * 2.0, 2.0))", {0.5f, 0.25f, 0, 1}}, {"textureProj(flat2, vec4(" P " * 2.0, 7.0, 2.0))", {0.5f, 0.25f, 0, 1}},
            {"textureProjLod(flat2, vec3(" P " * 2.0, 2.0), 1.0)", {0.25f, 0.75f, 0, 0.5f}}, {"textureProjOffset(flat2, vec3(" P " * 2.0, 2.0), ivec2(1, 0))", {0.75f, 0.25f, 0, 1}},
            {"textureProjLodOffset(flat2, vec4(" P " * 2.0, 0, 2.0), 0.0, ivec2(1, 1))", {0.75f, 0.5f, 0, 1}},
            {"textureGrad(flat2, " P ", vec2(0.1), vec2(0.1))", {0.5f, 0.25f, 0, 1}}, {"textureGrad(flat2, " P ", vec2(1, 0), vec2(0, 1))", {0.25f, 0.75f, 0, 0.5f}},
            {"textureGradOffset(flat2, " P ", vec2(0.1), vec2(0.1), ivec2(1, 0))", {0.75f, 0.25f, 0, 1}},
            {"textureProjGrad(flat2, vec3(" P " * 2.0, 2.0), vec2(0.1), vec2(0.1))", {0.5f, 0.25f, 0, 1}},
            {"textureProjGradOffset(flat2, vec3(" P " * 2.0, 2.0), vec2(0.1), vec2(0.1), ivec2(0, 1))", {0.5f, 0.5f, 0, 1}},
            {"texture(solid, vec3(" P ", 0.625))", {0.5f, 0.25f, 0.5f, 1}}, {"textureLod(solid, vec3(" P ", 0.9), 1.0)", {0.25f, 0.75f, 0.25f, 0.5f}},
            {"textureOffset(solid, vec3(" P ", 0.625), ivec3(1, 0, -1))", {0.75f, 0.25f, 0.25f, 1}}, {"textureProj(solid, vec4(" P " * 2.0, 1.25, 2.0))", {0.5f, 0.25f, 0.5f, 1}},
            {"texelFetch(solid, ivec3(1, 2, 3), 0)", {0.25f, 0.5f, 0.75f, 1}}, {"textureGrad(solid, vec3(" P ", 0.625), vec3(0.1), vec3(0.1))", {0.5f, 0.25f, 0.5f, 1}},
            {"textureProjLod(solid, vec4(" P " * 2.0, 1.25, 2.0), 0.0)", {0.5f, 0.25f, 0.5f, 1}},
            {"texture(cube, vec3(0.2, 0.3, -2.0))", {n, n, 1.25f, 1}}, {"textureLod(cube, vec3(2.0, 0.3, 0.2), 1.0)", {0.25f, 0.75f, 0, 0.5f}},
            {"textureGrad(cube, vec3(0.2, -2.0, 0.1), vec3(0.01), vec3(0.01))", {n, n, 0.75f, 1}}, {"texture(layers, vec3(" P ", 2.0))", {0.5f, 0.25f, 0.5f, 1}},
            {"textureLod(layers, vec3(" P ", 3.0), 1.0)", {0.25f, 0.75f, 0.75f, 0.5f}}, {"textureOffset(layers, vec3(" P ", 1.0), ivec2(1, 1))", {0.75f, 0.5f, 0.25f, 1}},
            {"texelFetch(layers, ivec3(1, 2, 3), 0)", {0.25f, 0.5f, 0.75f, 1}}, {"textureGrad(layers, vec3(" P ", 2.0), vec2(0.1), vec2(0.1))", {0.5f, 0.25f, 0.5f, 1}},
            {"vec4(texture(shade, vec3(0.2, 0.5, 0.5)), texture(shade, vec3(0.8, 0.5, 0.5)), texture(shade, vec3(0.2, 0.5, 0.2)), textureProj(shade, vec4(1.6, 1.0, 1.0, 2.0)))", {0, 1, 1, 1}},
            {"vec4(textureLod(shade, vec3(0.2, 0.5, 0.5), 0.0), textureOffset(shade, vec3(0.3, 0.5, 0.5), ivec2(2, 0)), textureLodOffset(shade, vec3(0.8, 0.5, 0.5), 0.0, ivec2(-2, 0)), textureGrad(shade, vec3(0.8, 0.5, 0.5), vec2(0.1), vec2(0.1)))", {0, 1, 0, 1}},
            {"vec4(textureProjLod(shade, vec4(1.6, 1.0, 1.0, 2.0), 0.0), textureProjOffset(shade, vec4(1.6, 1.0, 1.0, 2.0), ivec2(-2, 0)), textureProjGrad(shade, vec4(1.6, 1.0, 1.0, 2.0), vec2(0.1), vec2(0.1)), 0)", {1, 0, 1, 0}},
            {"vec4(texture(shadeCube, vec4(0.0, 0.0, 1.0, 0.8)), texture(shadeCube, vec4(0.0, 0.0, 1.0, 0.1)), texture(shadeLayers, vec4(0.2, 0.5, 1.0, 0.5)), texture(shadeLayers, vec4(0.8, 0.5, 1.0, 0.5)))", {0, 1, 0, 1}},
            {"vec4(textureGrad(shadeLayers, vec4(0.8, 0.5, 1.0, 0.5), vec2(0.1), vec2(0.1)), textureGrad(shadeCube, vec4(0.0, 0.0, 1.0, 0.1), vec3(0.1), vec3(0.1)), 0, 0)", {1, 1, 0, 0}},
            {"texture(ints, " P ")", {-8, -7, -6, -5}}, {"texelFetch(ints, ivec2(1, 0), 0)", {-28, -27, -26, -25}}, {"texture(words, " P ")", {124, 125, 126, 127}},
        };
        run("textures", @"precision highp float;\nprecision highp int;\nuniform highp sampler2D flat2;\nuniform highp sampler3D solid;\nuniform highp samplerCube cube;\n"
            "uniform highp sampler2DArray layers;\nuniform highp sampler2DShadow shade;\nuniform highp samplerCubeShadow shadeCube;\n"
            "uniform highp sampler2DArrayShadow shadeLayers;\nuniform highp isampler2D ints;\nuniform highp usampler2D words;\n",
            sampled, sizeof sampled / sizeof *sampled, 2e-3f);

        vertices();

        // GLSL ES 1.00 with its extensions, one program and one pixel each, 8 bits deep.
        target(GL_RGBA8_OES, 4);
        glViewport(0, 0, 4, 1);
        glClearColor(0.2f, 0.4f, 0.6f, 1);
        static const Test old[] = {
            {"texture2D(s, " P ")", {0.5f, 0.25f, 0, 1}}, {"texture2D(s, " P ", -3.0)", {0.5f, 0.25f, 0, 1}}, {"texture2DProj(s, vec3(" P " * 2.0, 2.0))", {0.5f, 0.25f, 0, 1}},
            {"texture2DProj(s, vec4(" P " * 2.0, 5.0, 2.0))", {0.5f, 0.25f, 0, 1}}, {"textureCube(sc, vec3(0.2, 0.1, 2.0))", {NAN, NAN, 1, 1}},
            {"texture2DLodEXT(s, " P ", 1.0)", {0.25f, 0.75f, 0, 0.5f}}, {"texture2DProjLodEXT(s, vec3(" P " * 2.0, 2.0), 1.0)", {0.25f, 0.75f, 0, 0.5f}},
            {"textureCubeLodEXT(sc, vec3(2.0, 0.1, 0.2), 1.0)", {0.25f, 0.75f, 0, 0.5f}}, {"texture2DGradEXT(s, " P ", vec2(1, 0), vec2(0, 1))", {0.25f, 0.75f, 0, 0.5f}},
            {"texture2DProjGradEXT(s, vec3(" P " * 2.0, 2.0), vec2(0.1), vec2(0.1))", {0.5f, 0.25f, 0, 1}},
            {"vec4(shadow2DEXT(sh, vec3(0.2, 0.5, 0.5)), shadow2DEXT(sh, vec3(0.8, 0.5, 0.5)), shadow2DProjEXT(sh, vec4(1.6, 1.0, 1.0, 2.0)), 1)", {0, 1, 1, 1}},
            {"gl_LastFragData[0].zyxw", {0.6f, 0.4f, 0.2f, 1}}, {"vec4(mod(a.y, b.x), mod(a.xy, b.xy), 1)", {0.3f, 0.3f, 1, 1}},
            {"vec4(dFdx(gl_FragCoord.x), dFdy(gl_FragCoord.y), fwidth(gl_FragCoord.x), 1)", {1, 1, 1, 1}},
        };
        for (int k = 0; k < (int)(sizeof old / sizeof *old); ++k) {
            const GLuint program = linked(@"attribute vec2 position; uniform sampler2D s; varying vec4 seen; void main() { seen = texture2DLod(s, vec2(0.625, 0.375), 0.0);"
                                         " gl_Position = vec4(position, 0, 1); }", [NSString stringWithFormat:
                @"#extension GL_EXT_shader_texture_lod : enable\n#extension GL_EXT_shadow_samplers : enable\n#extension GL_EXT_shader_framebuffer_fetch : enable\n"
                "#extension GL_OES_standard_derivatives : enable\nprecision highp float;\nuniform vec4 a, b, c;\nuniform sampler2D s;\nuniform samplerCube sc;\nuniform sampler2DShadow sh;\n"
                "varying vec4 seen;\nvoid main() { gl_FragColor = %s; if (gl_FragCoord.x > 3.0) gl_FragColor = seen; }", old[k].expression]);
            uniforms(program);
            const float corners[8] = {-1, -1, 1, -1, -1, 1, 1, 1};
            const GLint position = glGetAttribLocation(program, "position");
            glEnableVertexAttribArray(position);
            GLuint buffer = 0;
            glGenBuffers(1, &buffer);
            glBindBuffer(GL_ARRAY_BUFFER, buffer);
            glBufferData(GL_ARRAY_BUFFER, sizeof corners, corners, GL_STATIC_DRAW);
            glVertexAttribPointer(position, 2, GL_FLOAT, GL_FALSE, 0, 0);
            glClear(GL_COLOR_BUFFER_BIT);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            unsigned char pixels[4][4];
            glReadPixels(0, 0, 4, 1, GL_RGBA, GL_UNSIGNED_BYTE, pixels);
            const float got[4] = {pixels[0][0] / 255.0f, pixels[0][1] / 255.0f, pixels[0][2] / 255.0f, pixels[0][3] / 255.0f};
            const float side[4] = {pixels[3][0] / 255.0f, pixels[3][1] / 255.0f, pixels[3][2] / 255.0f, pixels[3][3] / 255.0f};
            judge("GLSL 1.00", old[k].expression, got, old[k].value, 5e-3f);
            judge("vertex texture", old[k].expression, side, (float[4]){0.5f, 0.25f, 0, 1}, 5e-3f);
        }
        printf("GLSL 1.00: error %#x\n", glGetError());
        channels();
        compressed();
        printf("%d of %d wrong\n", wrong, total);
        if (!wrong) printf("PASS gles functions\n");
        fflush(stdout);
        return wrong ? 1 : 0;
    }
}
