// Local producer for the same packed RGBA bitmap bridge used by CAContext.
// Compare consecutive submissions, including a changed final alpha byte and
// a resize with an identical byte count. No frame pacing or game workload.
#include <stdint.h>
#include "attached_abi.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>

static uint64_t bridge(uint64_t op, uint64_t data, uint64_t width, uint64_t height) {
    register uint64_t x0 __asm__("x0") = data, x1 __asm__("x1") = width, x2 __asm__("x2") = height;
    register uint64_t x16 __asm__("x16") = op;
    __asm__ volatile("svc #0x1338" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x16) : "memory");
    return x0;
}

static int send_frame(const uint8_t *pixels, unsigned width, unsigned height) {
    return bridge(6, (uintptr_t)pixels, width, height) == 0;
}

int main(int argc, char **argv) {
    const uint64_t abi = attached_abi();
    if (!abi || bridge(0, abi, 0, 0) != abi) return 1;
    const char *test = argc > 1 ? argv[1] : "pixels";
    if (!strcmp(test,"switch")) @autoreleasepool {
        uint8_t a[13 * 7 * 4] = {0};
        if (!send_frame(a,13,7) || !send_frame(a,13,7)) return 13;
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        CAMetalLayer *layer = [CAMetalLayer layer];
        layer.device = device;
        layer.drawableSize = CGSizeMake(13,7);
        layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
        id<CAMetalDrawable> drawable = layer.nextDrawable;
        if (!drawable) return 14;
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = drawable.texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(1,0,1,1);
        id<MTLCommandBuffer> cb = [[device newCommandQueue] commandBuffer];
        [[cb renderCommandEncoderWithDescriptor:pass] endEncoding];
        [cb presentDrawable:drawable];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) return 15;
        if (!send_frame(a,13,7) || !send_frame(a,13,7)) return 16;
        puts("PASS software Metal software");
        return 0;
    }
    if (!strcmp(test,"pixels") || !strcmp(test,"unreadable")) {
        uint8_t a[13 * 7 * 4] = {0}, b[sizeof a] = {0};
        if (!send_frame(a,13,7) || !send_frame(b,13,7)) return 2;
        if (!strcmp(test,"unreadable")) {
            send_frame(NULL,13,7);
            return 3;
        }
        b[sizeof b - 1] = 125;
        if (!send_frame(b,13,7) || !send_frame(b,13,7)) return 4;
        b[sizeof b / 2] = 81;
        if (!send_frame(b,13,7) || !send_frame(b,7,13) || !send_frame(b,7,13)) return 5;
        b[0] = 222;
        if (!send_frame(b,7,13) || !send_frame(a,13,7) || !send_frame(a,13,7)) return 6;
        puts("PASS 10 software submissions");
        return 0;
    }
    const unsigned w = 1170, h = 2532, size = w*h*4;
    uint8_t *pixels = malloc(size);
    if (!pixels) return 7;
    memset(pixels, 0xff, size);
    const int still = !strcmp(test,"still");
    const unsigned at = !strcmp(test,"tail") ? size-1 : !strcmp(test,"middle") ? size/2 : 0;
    if (!still && !at && strcmp(test,"first")) return 8;
    for (int i=0; i<6; ++i) {
        pixels[at] ^= 1;
        if (!send_frame(pixels,w,h)) return 9;
    }
    struct timespec start, end;
    if (clock_gettime(CLOCK_MONOTONIC,&start)) return 10;
    for (int i=0; i<96; ++i) {
        if (!still) pixels[at] ^= 1;
        if (!send_frame(pixels,w,h)) return 11;
    }
    if (clock_gettime(CLOCK_MONOTONIC,&end)) return 12;
    printf("PASS %s 96 submissions %lld us\n", test,
           (long long)(end.tv_sec-start.tv_sec)*1000000LL + (end.tv_nsec-start.tv_nsec)/1000);
    free(pixels);
    return 0;
}
