// Observe the last drawable of the composed windows, independently of the
// app's own layer. Metal.m publishes lastTexture after the host present
// returns. WindowRenderer.m uses BGRA8Unorm for this display. Main thread only.
#import <UIKit/UIKit.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>

static int display_pixel(size_t x, size_t y) {
    static id (*display)(void);
    static id (*image)(id);
    if (!display) {
        display = dlsym(RTLD_DEFAULT, "ipa_window_display");
        image = dlsym(RTLD_DEFAULT, "ipa_drawable_image");
        if (!display || !image) {
            fprintf(stderr, "cannot observe the window display\n");
            exit(3);
        }
    }
    @autoreleasepool {
        __attribute__((objc_precise_lifetime)) id picture = image(display());
        CGImageRef frame = (__bridge CGImageRef)picture;
        if (!frame || x >= CGImageGetWidth(frame) || y >= CGImageGetHeight(frame) ||
            CGImageGetBitsPerPixel(frame) != 32) return -1;
        CFDataRef pixels = CGDataProviderCopyData(CGImageGetDataProvider(frame));
        if (!pixels) return -1;
        const uint8_t *p = CFDataGetBytePtr(pixels) + y * CGImageGetBytesPerRow(frame) + x * 4;
        const int rgb = p[2] << 16 | p[1] << 8 | p[0];
        CFRelease(pixels);
        return rgb;
    }
}
