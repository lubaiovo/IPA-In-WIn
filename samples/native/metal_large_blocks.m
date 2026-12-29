// Large pictures in the block formats of phones, which the runner stores as BC7: every texel of every level against a
// model of the blocks, after whole and partial updates, copies in blocks of six texels between large and small pictures,
// copies in one level, blits with a buffer, a view of the other colour space and a place in a heap. Reads give the original blocks.
#import <Metal/Metal.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static id<MTLDevice> device;
static id<MTLCommandQueue> queue;
static id<MTLComputePipelineState> pipeline;
static int wrong;

typedef struct { id<MTLTexture> texture; unsigned w, h, side, bytes, levels; uint8_t *value[12]; } Picture; // a gray value of each block
static unsigned at_level(unsigned v, unsigned level) { return MAX(1u, v >> level); }
static unsigned columns(const Picture *p, unsigned level) { return (at_level(p->w, level) + p->side - 1) / p->side; }
static unsigned rows(const Picture *p, unsigned level) { return (at_level(p->h, level) + p->side - 1) / p->side; }
static BOOL is_etc(const Picture *p) { return p->bytes == 8; }

static void block(const Picture *p, uint8_t *to, uint8_t v) {
    if (is_etc(p)) { // differential, the same colour in both halves, the first modifier of the first table (+2)
        const uint8_t bytes[8] = {(uint8_t)(v & 0xf8), (uint8_t)(v & 0xf8), (uint8_t)(v & 0xf8), 2};
        memcpy(to, bytes, 8);
        return;
    }
    memset(to, 255, 16); // ASTC, one colour
    to[0] = 0xfc, to[1] = 0xfd;
    to[8] = to[9] = v, to[10] = to[11] = 255 - v, to[12] = to[13] = v / 2;
}
static void colour(const Picture *p, uint8_t v, int out[3]) {
    if (is_etc(p)) out[0] = out[1] = out[2] = MIN(255, ((v & 0xf8) | v >> 5) + 2);
    else out[0] = v, out[1] = 255 - v, out[2] = v / 2;
}
static MTLTextureDescriptor *describe(MTLPixelFormat format, unsigned w, unsigned h, BOOL mips) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:w height:h mipmapped:mips];
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    d.storageMode = MTLStorageModeShared;
    return d;
}
static Picture picture(MTLPixelFormat format, unsigned w, unsigned h, BOOL mips, unsigned side, unsigned bytes) {
    MTLTextureDescriptor *d = describe(format, w, h, mips);
    Picture p = {.texture = [device newTextureWithDescriptor:d], .w = w, .h = h, .side = side, .bytes = bytes, .levels = (unsigned)d.mipmapLevelCount};
    for (unsigned l = 0; l < p.levels; ++l) p.value[l] = calloc(columns(&p, l), rows(&p, l));
    return p;
}
static uint8_t gradient(unsigned x, unsigned y, unsigned seed) { const unsigned v = (x * 3 + y * 2 + seed) % 400; return 25 + (v < 200 ? v : 399 - v); }
static MTLRegion region(const Picture *p, unsigned level, unsigned x, unsigned y, unsigned nx, unsigned ny) {
    return MTLRegionMake2D(x * p->side, y * p->side, MIN(nx * p->side, at_level(p->w, level) - x * p->side), MIN(ny * p->side, at_level(p->h, level) - y * p->side));
}
static NSMutableData *fill(Picture *p, unsigned level, unsigned x, unsigned y, unsigned nx, unsigned ny, unsigned seed, unsigned stride) {
    NSMutableData *data = [NSMutableData dataWithLength:stride * ny];
    for (unsigned j = 0; j < ny; ++j) for (unsigned i = 0; i < nx; ++i) {
        const uint8_t v = p->value[level][(y + j) * columns(p, level) + x + i] = gradient(x + i, y + j, seed);
        block(p, (uint8_t *)data.mutableBytes + j * stride + i * p->bytes, v);
    }
    return data;
}
static void upload(Picture *p, unsigned level, unsigned x, unsigned y, unsigned nx, unsigned ny, unsigned seed) {
    const unsigned stride = nx * p->bytes + 32;
    NSMutableData *data = fill(p, level, x, y, nx, ny, seed, stride);
    [p->texture replaceRegion:region(p, level, x, y, nx, ny) mipmapLevel:level withBytes:data.bytes bytesPerRow:stride];
}
static void upload_all(Picture *p, unsigned seed) { for (unsigned l = 0; l < p->levels; ++l) upload(p, l, 0, 0, columns(p, l), rows(p, l), seed + l * 40); }

static NSData *texels(id<MTLTexture> texture, unsigned level, unsigned w, unsigned h) {
    id<MTLBuffer> out = [device newBufferWithLength:w * h * 4 options:MTLResourceStorageModeShared];
    const uint32_t info[2] = {level, texture.pixelFormat == MTLPixelFormatASTC_6x6_sRGB};
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
    [encoder setComputePipelineState:pipeline];
    [encoder setTexture:texture atIndex:0];
    [encoder setBuffer:out offset:0 atIndex:0];
    [encoder setBytes:info length:sizeof info atIndex:1];
    [encoder dispatchThreads:MTLSizeMake(w, h, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
    [encoder endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    return [NSData dataWithBytes:out.contents length:out.length];
}
static void check(const Picture *p, id<MTLTexture> view, const char *name) {
    int most = 0;
    size_t bad = 0;
    for (unsigned l = 0; l < p->levels; ++l) {
        const unsigned w = at_level(p->w, l), h = at_level(p->h, l);
        NSData *data = texels(view ?: p->texture, l, w, h);
        const uint8_t *t = data.bytes;
        for (unsigned y = 0; y < h; ++y) for (unsigned x = 0; x < w; ++x, t += 4) {
            int want[3], off = abs(t[3] - 255);
            colour(p, p->value[l][y / p->side * columns(p, l) + x / p->side], want);
            for (int i = 0; i < 3; ++i) off = MAX(off, abs(t[i] - want[i]));
            if (off > 6 && !bad++) printf("  level %u texel %u,%u: %d %d %d %d, not %d %d %d\n", l, x, y, t[0], t[1], t[2], t[3], want[0], want[1], want[2]);
            most = MAX(most, off);
        }
        const unsigned stride = columns(p, l) * p->bytes;
        NSMutableData *blocks = [NSMutableData dataWithLength:stride * rows(p, l)];
        if (p->texture.storageMode == MTLStorageModeShared)
            [p->texture getBytes:blocks.mutableBytes bytesPerRow:stride fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:l];
        else { // only the graphics processor reaches it
            id<MTLBuffer> buffer = [device newBufferWithLength:blocks.length options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> commands = [queue commandBuffer];
            id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
            [blit copyFromTexture:p->texture sourceSlice:0 sourceLevel:l sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
                         toBuffer:buffer destinationOffset:0 destinationBytesPerRow:stride destinationBytesPerImage:blocks.length];
            [blit endEncoding];
            [commands commit];
            [commands waitUntilCompleted];
            memcpy(blocks.mutableBytes, buffer.contents, blocks.length);
        }
        for (unsigned i = 0; i < columns(p, l) * rows(p, l); ++i) {
            uint8_t want[16];
            block(p, want, p->value[l][i]);
            if (memcmp((const uint8_t *)blocks.bytes + i * p->bytes, want, p->bytes) && !bad++) printf("  level %u block %u: other bytes\n", l, i);
        }
    }
    printf("%s %s: at most %d off\n", bad ? "FAIL" : "PASS", name, most);
    wrong += bad != 0;
}
static void copy(id<MTLBlitCommandEncoder> blit, const Picture *a, unsigned al, unsigned ax, unsigned ay, const Picture *b, unsigned bl, unsigned bx, unsigned by, unsigned nx, unsigned ny) {
    const MTLRegion from = region(a, al, ax, ay, nx, ny), to = region(b, bl, bx, by, nx, ny);
    [blit copyFromTexture:a->texture sourceSlice:0 sourceLevel:al sourceOrigin:from.origin sourceSize:MTLSizeMake(MIN(from.size.width, to.size.width), MIN(from.size.height, to.size.height), 1)
                toTexture:b->texture destinationSlice:0 destinationLevel:bl destinationOrigin:to.origin];
    uint8_t *moved = malloc(nx * ny);
    for (unsigned j = 0; j < ny; ++j) memcpy(moved + j * nx, a->value[al] + (ay + j) * columns(a, al) + ax, nx);
    for (unsigned j = 0; j < ny; ++j) memcpy(b->value[bl] + (by + j) * columns(b, bl) + bx, moved + j * nx, nx);
    free(moved);
}

int main(void) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0);
        device = MTLCreateSystemDefaultDevice();
        queue = [device newCommandQueue];
        NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
            "kernel void texels(texture2d<float,access::read> image [[texture(0)]], device uint *out [[buffer(0)]], constant uint2 &info [[buffer(1)]],"
            "uint2 p [[thread_position_in_grid]], uint2 size [[threads_per_grid]]) { float4 c = image.read(p, info.x);"
            "if (info.y) c.rgb = select(1.055 * pow(c.rgb, 1 / 2.4) - 0.055, c.rgb * 12.92, c.rgb <= 0.0031308);"
            "uint4 v = uint4(c * 255 + 0.5); out[p.y * size.x + p.x] = v.r | v.g << 8 | v.b << 16 | v.a << 24; }";
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
        pipeline = library ? [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"texels"] error:&error] : nil;
        if (!pipeline) { printf("shader: %s\n", error.localizedDescription.UTF8String); return 1; }

        Picture a = picture(MTLPixelFormatASTC_6x6_LDR, 1024, 768, YES, 6, 16);
        upload_all(&a, 0);
        check(&a, nil, "all levels of a large ASTC picture");
        upload(&a, 0, 7, 9, 11, 12, 150);
        upload(&a, 0, 165, 120, columns(&a, 0) - 165, 8, 90); // up to the right and the bottom edge, where blocks are cut
        upload(&a, 1, 0, 1, 1, 1, 300);
        check(&a, nil, "parts of it changed");
        check(&a, [a.texture newTextureViewWithPixelFormat:MTLPixelFormatASTC_6x6_sRGB], "its sRGB view");

        Picture small = picture(MTLPixelFormatASTC_6x6_LDR, 192, 192, NO, 6, 16), second = picture(MTLPixelFormatASTC_6x6_LDR, 192, 192, NO, 6, 16);
        Picture b = picture(MTLPixelFormatASTC_6x6_LDR, 1024, 768, YES, 6, 16);
        upload_all(&small, 220);
        upload_all(&second, 10);
        upload_all(&b, 120);
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
        for (unsigned l = 0; l < a.levels; ++l) copy(blit, &a, l, 0, 0, &b, l, 0, 0, columns(&a, l), rows(&a, l)); // whole levels
        copy(blit, &small, 0, 1, 1, &a, 1, 3, 5, 10, 12);
        copy(blit, &a, 1, 2, 4, &second, 0, 5, 3, 13, 15); // of what the copy before has written
        copy(blit, &b, 0, 20, 20, &b, 0, 23, 21, 9, 8);    // overlapping, in one level
        copy(blit, &b, 0, 40, 40, &a, 0, 51, 62, 30, 21);
        copy(blit, &b, 0, 150, 100, &a, 0, 150, 100, columns(&b, 0) - 150, rows(&b, 0) - 100);
        [blit endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        check(&a, nil, "copies into a large picture");
        check(&b, nil, "whole levels copied, then a part in one level");
        check(&second, nil, "a copy into a small picture");

        const unsigned stride = columns(&b, 1) * 16;
        id<MTLBuffer> bytes = [device newBufferWithLength:stride * rows(&b, 1) * 2 options:MTLResourceStorageModeShared];
        NSMutableData *level = fill(&b, 1, 0, 0, columns(&b, 1), rows(&b, 1), 330, stride);
        memcpy(bytes.contents, level.bytes, level.length);
        commands = [queue commandBuffer];
        blit = [commands blitCommandEncoder];
        [blit copyFromBuffer:bytes sourceOffset:0 sourceBytesPerRow:stride sourceBytesPerImage:level.length sourceSize:MTLSizeMake(512, 384, 1)
                   toTexture:b.texture destinationSlice:0 destinationLevel:1 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit copyFromTexture:b.texture sourceSlice:0 sourceLevel:1 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(512, 384, 1)
                     toBuffer:bytes destinationOffset:level.length destinationBytesPerRow:stride destinationBytesPerImage:level.length];
        [blit endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        check(&b, nil, "a level from a buffer");
        const BOOL returned = !memcmp((const uint8_t *)bytes.contents + level.length, level.bytes, level.length);
        printf("%s its blocks back in a buffer\n", returned ? "PASS" : "FAIL");
        wrong += !returned;

        MTLTextureDescriptor *d = describe(MTLPixelFormatASTC_6x6_LDR, 1024, 768, YES);
        d.storageMode = MTLStorageModePrivate;
        const MTLSizeAndAlign size = [device heapTextureSizeAndAlignWithDescriptor:d];
        MTLHeapDescriptor *h = [MTLHeapDescriptor new];
        h.size = size.size + size.align;
        h.storageMode = MTLStorageModePrivate;
        id<MTLHeap> heap = [device newHeapWithDescriptor:h];
        Picture c = picture(MTLPixelFormatASTC_6x6_LDR, 1024, 768, YES, 6, 16);
        c.texture = [heap newTextureWithDescriptor:d];
        if (!c.texture) { puts("FAIL no texture in the heap"); return 1; }
        commands = [queue commandBuffer];
        blit = [commands blitCommandEncoder];
        for (unsigned l = 0; l < b.levels; ++l) copy(blit, &b, l, 0, 0, &c, l, 0, 0, columns(&b, l), rows(&b, l));
        [blit endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        check(&c, nil, "a picture in a heap");
        printf("memory: %.2f bytes a texel\n", size.size / (1024 * 768 * 4 / 3.0));

        Picture e = picture(MTLPixelFormatETC2_RGB8, 1024, 512, YES, 4, 8), f = picture(MTLPixelFormatETC2_RGB8, 256, 128, YES, 4, 8);
        upload_all(&e, 30);
        upload_all(&f, 200);
        upload(&e, 0, 3, 5, 60, 41, 111);
        commands = [queue commandBuffer];
        blit = [commands blitCommandEncoder];
        copy(blit, &f, 0, 0, 0, &e, 2, 0, 0, 64, 32);
        copy(blit, &e, 1, 9, 9, &f, 1, 2, 3, 20, 10);
        [blit endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        check(&e, nil, "a large ETC2 picture");
        check(&f, nil, "a small ETC2 picture");

        // PVRTC, 4 bits: equal words give one colour, from a small picture that is stored as texels.
        id<MTLTexture> flat[2];
        for (int i = 0; i < 2; ++i) {
            const unsigned side = i ? 1024 : 256, words = side * side / 16;
            MTLTextureDescriptor *d = describe(MTLPixelFormatPVRTC_RGBA_4BPP, side, side, i);
            d.usage = MTLTextureUsageShaderRead;
            flat[i] = [device newTextureWithDescriptor:d];
            uint32_t *w = malloc(words * 8);
            for (unsigned k = 0; k < words; ++k) w[2 * k] = 0, w[2 * k + 1] = i ? 0xffffc210 : 0xaaaa9d4e;
            [flat[i] replaceRegion:MTLRegionMake2D(0, 0, side, side) mipmapLevel:0 withBytes:w bytesPerRow:0];
            free(w);
        }
        commands = [queue commandBuffer];
        blit = [commands blitCommandEncoder];
        [blit copyFromTexture:flat[0] sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(256, 256, 1)
                    toTexture:flat[1] destinationSlice:0 destinationLevel:2 destinationOrigin:MTLOriginMake(0, 0, 0)];
        [blit endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        const uint8_t *one = texels(flat[0], 0, 256, 256).bytes, *two = texels(flat[1], 2, 256, 256).bytes, *three = texels(flat[1], 0, 1024, 1024).bytes;
        int off = 0, spread = 0;
        for (unsigned i = 0; i < 256 * 256 * 4; ++i) off = MAX(off, abs(one[i] - two[i])), spread = MAX(spread, abs(three[i * 16 + i % 4 - i * 16 % 4] - three[i % 4]));
        const BOOL same = off <= 2 && spread <= 1 && one[1] != three[1];
        printf("%s PVRTC: a small picture as a level of a large one, at most %d off\n", same ? "PASS" : "FAIL", off);
        wrong += !same;
        printf("%s large block pictures\n", wrong ? "FAIL" : "PASS");
        return wrong != 0;
    }
}
