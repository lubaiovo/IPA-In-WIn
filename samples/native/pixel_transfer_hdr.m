// Ten bit video pictures ('x420' and 'xf20', what HEVC Main 10 decodes to) through VTPixelTransferSession, on the CPU and
// with Metal, to the formats that players ask for, and from 8 bit pictures to them.
#import <Foundation/Foundation.h>
#import <CoreVideo/CoreVideo.h>
#import <VideoToolbox/VideoToolbox.h>
#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { W = 320, H = 240 };
// Y, Cb, Cr of BT.709 colours as fractions of the range; 4 columns.
static const double kY[4] = {0.2, 0.5, 0.75, 0.9}, kB[4] = {0, 0.2, -0.2, 0}, kR[4] = {0, -0.15, 0.1, 0};

static CVPixelBufferRef make(OSType format, unsigned w, unsigned h) {
    NSDictionary *attrs = @{(id)kCVPixelBufferIOSurfacePropertiesKey:@{}, (id)kCVPixelBufferMetalCompatibilityKey:@YES};
    CVPixelBufferRef b = NULL;
    if (CVPixelBufferCreate(NULL, w, h, format, (__bridge CFDictionaryRef)attrs, &b)) return NULL;
    CVBufferSetAttachment(b, kCVImageBufferYCbCrMatrixKey, kCVImageBufferYCbCrMatrix_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(b, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(b, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_ITU_R_709_2, kCVAttachmentMode_ShouldPropagate);
    return b;
}
static BOOL full(OSType f) { return f == 'xf20' || f == '420f'; }
static BOOL ten(OSType f) { return f == 'xf20' || f == 'x420'; }

static void fill(CVPixelBufferRef b) {
    const OSType f = CVPixelBufferGetPixelFormatType(b);
    const double top = ten(f) ? 1023 : 255, unit = ten(f) ? 4 : 1;
    CVPixelBufferLockBaseAddress(b, 0);
    const size_t w = CVPixelBufferGetWidth(b), h = CVPixelBufferGetHeight(b);
    for (int plane = 0; plane < 2; ++plane) {
        uint8_t *base = CVPixelBufferGetBaseAddressOfPlane(b, plane);
        const size_t row = CVPixelBufferGetBytesPerRowOfPlane(b, plane);
        for (size_t y = 0; y < (plane ? h / 2 : h); ++y)
            for (size_t x = 0; x < w; ++x) {
                const unsigned c = (unsigned)(x * 4 / w);
                double v;
                if (!plane) v = full(f) ? kY[c] * top : (16 + 219 * kY[c]) * unit;
                else {
                    const double k = x & 1 ? kR[c] : kB[c];
                    v = full(f) ? (top + 1) / 2 + k * top : (128 + 224 * k) * unit;
                }
                if (ten(f)) ((uint16_t *)(base + y * row))[x] = (uint16_t)((unsigned)lround(v) << 6);
                else base[y * row + x] = (uint8_t)lround(v);
            }
    }
    CVPixelBufferUnlockBaseAddress(b, 0);
}

static double at(CVPixelBufferRef b, unsigned column, int channel) { // 0..1, channel 0..2 = R G B, or Y Cb Cr
    const OSType f = CVPixelBufferGetPixelFormatType(b);
    CVPixelBufferLockBaseAddress(b, kCVPixelBufferLock_ReadOnly);
    const size_t w = CVPixelBufferGetWidth(b), h = CVPixelBufferGetHeight(b), x = (w * (2 * column + 1) / 8) & ~(size_t)1, y = h / 2 & ~(size_t)1;
    double v = 0;
    if (CVPixelBufferGetPlaneCount(b) == 2) {
        const uint8_t *p = CVPixelBufferGetBaseAddressOfPlane(b, channel ? 1 : 0);
        p += CVPixelBufferGetBytesPerRowOfPlane(b, channel ? 1 : 0) * (channel ? y / 2 : y);
        const size_t i = channel ? x + channel - 1 : x;
        const double unit = ten(f) ? 4 : 1, raw = ten(f) ? ((const uint16_t *)p)[i] >> 6 : p[i];
        v = channel ? (full(f) ? (raw - 128 * unit) / (256 * unit - 1) : (raw / unit - 128) / 224) : full(f) ? raw / (256 * unit - 1) : (raw / unit - 16) / 219;
    } else {
        const uint8_t *p = (uint8_t *)CVPixelBufferGetBaseAddress(b) + CVPixelBufferGetBytesPerRow(b) * y;
        if (f == 'BGRA') v = p[4 * x + 2 - channel] / 255.0;
        else if (f == 'l10r') { uint32_t t; memcpy(&t, p + 4 * x, 4); v = (t >> (20 - 10 * channel) & 1023) / 1023.0; }
        else if (f == 'RGhA') { __fp16 t; memcpy(&t, p + 8 * x + 2 * channel, 2); v = t; }
    }
    CVPixelBufferUnlockBaseAddress(b, kCVPixelBufferLock_ReadOnly);
    return v;
}
static double want(unsigned c, int channel, BOOL rgb) {
    if (!rgb) return channel == 0 ? kY[c] : channel == 1 ? kB[c] : kR[c];
    return channel == 0 ? kY[c] + 1.5748 * kR[c] : channel == 2 ? kY[c] + 1.8556 * kB[c] : kY[c] - 0.187324 * kB[c] - 0.468124 * kR[c];
}

int main(void) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IONBF, 0);
        typedef OSStatus (*Create)(CFAllocatorRef, CFDictionaryRef, CFTypeRef *);
        typedef OSStatus (*Transfer)(CFTypeRef, CVPixelBufferRef, CVPixelBufferRef, CFDictionaryRef);
        Create create = (Create)dlsym(RTLD_DEFAULT, "VTMetalTransferSessionCreate");
        Transfer transfer = (Transfer)dlsym(RTLD_DEFAULT, "VTMetalTransferSessionTransferImageSync");
        static const struct { OSType from, to; unsigned w, h; } cases[] = {
            {'x420', 'BGRA', W, H}, {'xf20', 'BGRA', W, H}, {'x420', 'BGRA', W / 2, H / 2}, {'x420', '420v', W, H}, {'x420', '420f', W, H},
            {'420v', 'x420', W, H}, {'x420', 'x420', W / 2, H / 2}, {'x420', 'l10r', W, H}, {'x420', 'RGhA', W, H}, {'xf20', 'x420', W, H}};
        int bad = 0, done = 0;
        for (int gpu = 0; gpu < 2; ++gpu) {
            CFTypeRef metal = NULL;
            VTPixelTransferSessionRef session = NULL;
            const OSStatus made = gpu ? create(NULL, NULL, &metal) : VTPixelTransferSessionCreate(NULL, &session);
            if (made) { printf("create %d: %d\n", gpu, (int)made); return 1; }
            for (unsigned i = 0; i < sizeof cases / sizeof *cases; ++i) {
                CVPixelBufferRef from = make(cases[i].from, W, H), to = make(cases[i].to, cases[i].w, cases[i].h);
                if (!from || !to) { printf("buffers %u\n", i); return 2; }
                fill(from);
                const OSStatus err = gpu ? transfer(metal, from, to, NULL) : VTPixelTransferSessionTransferImage(session, from, to);
                double worst = 0;
                const BOOL rgb = CVPixelBufferGetPlaneCount(to) != 2;
                for (unsigned c = 0; c < 4 && !err; ++c)
                    for (int k = 0; k < 3; ++k) worst = fmax(worst, fabs(at(to, c, k) - want(c, k, rgb)));
                const OSType a = CFSwapInt32(cases[i].from), b = CFSwapInt32(cases[i].to);
                printf("%s %.4s -> %.4s %ux%u: %d, off by %.4f\n", gpu ? "metal" : "session", (char *)&a, (char *)&b, cases[i].w, cases[i].h, (int)err, worst);
                if (!err) ++done;
                if (err ? !gpu : worst > 0.012) ++bad;
                CVPixelBufferRelease(from);
                CVPixelBufferRelease(to);
            }
        }
        printf("%d ten bit transfers, %d wrong\n", done, bad);
        return bad ? 3 : 0;
    }
}
