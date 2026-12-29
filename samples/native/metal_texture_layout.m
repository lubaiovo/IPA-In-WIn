// The arrangement of a texture in memory that a client fills itself (SPI MTLTextureLayout), and the images that need it:
// the ASTC thumbnails of the photo library, which ImageIO arranges for the GPU and QuartzCore shows without a copy.
#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <ImageIO/ImageIO.h>
#import <QuartzCore/QuartzCore.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { uint64_t words[2]; } Mark;
@protocol Layout <NSObject>
- (NSUInteger)size;
- (NSUInteger)alignment;
- (MTLSize)copyGranularity;
- (Mark)watermark;
- (void)initializeTextureMemory:(void *)memory;
- (void)finalizeTextureMemory:(void *)memory;
- (void)copyFromLinearBytes:(const void *)bytes linearOffset:(NSUInteger)offset linearBytesPerRow:(NSUInteger)row linearBytesPerImage:(NSUInteger)image
            toTextureMemory:(void *)memory textureSlice:(NSUInteger)slice textureLevel:(NSUInteger)level textureRegion:(MTLRegion)region;
- (void)copyFromTextureMemory:(const void *)memory textureSlice:(NSUInteger)slice textureLevel:(NSUInteger)level textureRegion:(MTLRegion)region
                toLinearBytes:(void *)bytes linearOffset:(NSUInteger)offset linearBytesPerRow:(NSUInteger)row linearBytesPerImage:(NSUInteger)image;
@end
@protocol Device <MTLDevice>
- (id<Layout>)newTextureLayoutWithDescriptor:(MTLTextureDescriptor *)desc isHeapOrBufferBacked:(BOOL)backed;
- (id<MTLTexture>)newTextureWithBytesNoCopy:(void *)pointer length:(NSUInteger)length descriptor:(MTLTextureDescriptor *)desc
                                deallocator:(void (^)(void *pointer, NSUInteger length))deallocator;
@end

static int failures;
static void check(const char *what, BOOL good) { printf("%s %s\n", good ? "RESULT ok" : "FAIL", what); failures += !good; }

// One block of a single colour (Khronos ASTC, void-extent block).
static void block(uint8_t *out, unsigned r, unsigned g, unsigned b) {
    memset(out, 0xff, 16);
    out[0] = 0xfc; out[1] = 0xfd;
    const unsigned c[4] = {r, g, b, 255};
    for (int i = 0; i < 4; ++i) out[8 + 2 * i] = out[9 + 2 * i] = (uint8_t)c[i];
}
static void color(NSUInteger n, unsigned c[3]) { c[0] = n * 37 % 256; c[1] = n * 91 % 256; c[2] = n * 151 % 256; }
static NSMutableData *blocks(NSUInteger across, NSUInteger down, NSUInteger first) {
    NSMutableData *data = [NSMutableData dataWithLength:across * down * 16];
    for (NSUInteger i = 0; i < across * down; ++i) {
        unsigned c[3];
        color(first + i, c);
        block((uint8_t *)data.mutableBytes + 16 * i, c[0], c[1], c[2]);
    }
    return data;
}

static NSString *const source = @"#include <metal_stdlib>\nusing namespace metal;\n"
    "kernel void read(texture2d_array<float> t [[texture(0)]], device uchar4 *out [[buffer(0)]], constant uint4 &p [[buffer(1)]],\n"
    "                 uint2 at [[thread_position_in_grid]]) {\n"
    "    out[at.y * p.x + at.x] = uchar4(round(t.read(at, p.z, p.y) * 255));\n}\n";

// A texture array with levels, filled a row of blocks at a time, as ImageIO does while it decompresses.
static void compressed(id<Device> device) {
    enum { width = 32, height = 24, levels = 3, slices = 2 };
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatASTC_4x4_LDR width:width height:height mipmapped:YES];
    desc.textureType = MTLTextureType2DArray;
    desc.arrayLength = slices;
    desc.mipmapLevelCount = levels;
    desc.usage = MTLTextureUsageShaderRead;
    id<Layout> layout = [device newTextureLayoutWithDescriptor:desc isHeapOrBufferBacked:NO];
    const NSUInteger size = layout.size, alignment = layout.alignment;
    const MTLSize step = layout.copyGranularity;
    check("size, alignment and granularity", size > (8 * 6 + 4 * 3 + 2 * 2) * 16 * slices && alignment && !(alignment & (alignment - 1)) &&
          step.width % 4 == 0 && step.height % 4 == 0 && step.width && step.height);
    void *memory = NULL;
    posix_memalign(&memory, alignment < 16 ? 16 : alignment, size);
    memset(memory, 0x5a, size);
    [layout initializeTextureMemory:memory];
    BOOL back = YES;
    for (NSUInteger s = 0; s < slices; ++s) for (NSUInteger l = 0; l < levels; ++l) {
        const NSUInteger w = width >> l, h = height >> l, across = (w + 3) / 4, down = (h + 3) / 4;
        NSData *linear = blocks(across, down, s * 1000 + l * 100);
        for (NSUInteger y = 0; y < down; ++y)
            [layout copyFromLinearBytes:linear.bytes linearOffset:y * across * 16 linearBytesPerRow:across * 16 linearBytesPerImage:0
                        toTextureMemory:memory textureSlice:s textureLevel:l textureRegion:MTLRegionMake2D(0, y * 4, w, MIN(4, h - y * 4))];
        NSMutableData *again = [NSMutableData dataWithLength:linear.length];
        [layout copyFromTextureMemory:memory textureSlice:s textureLevel:l textureRegion:MTLRegionMake2D(0, 0, w, h)
                        toLinearBytes:again.mutableBytes linearOffset:0 linearBytesPerRow:across * 16 linearBytesPerImage:0];
        back = back && [again isEqual:linear];
    }
    [layout finalizeTextureMemory:memory];
    check("texels come back out of the memory", back);
    const Mark mark = layout.watermark;
    const Mark agx = {{0x56dba4c54b1c9228, 0x65e056880e5f9578}};
    check("the memory ends with the mark", !memcmp((char *)memory + size - 16, &mark, 16));
    check("the mark is not that of AGX", memcmp(&agx, &mark, 16) != 0);
    __block int freed = 0;
    check("memory that is too small", ![device newTextureWithBytesNoCopy:memory length:size / 2 descriptor:desc deallocator:^(void *p, NSUInteger n) { ++freed; }] && !freed);
    @autoreleasepool {
        id<MTLTexture> texture = [device newTextureWithBytesNoCopy:memory length:size descriptor:desc
                                                       deallocator:^(void *p, NSUInteger n) { freed += p == memory && n == size; }];
        check("texture of the memory", texture && texture.mipmapLevelCount == levels && texture.arrayLength == slices && !freed);
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
        id<MTLComputePipelineState> state = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"read"] error:&error];
        id<MTLCommandQueue> queue = [device newCommandQueue];
        BOOL same = state != nil;
        for (uint32_t s = 0; same && s < slices; ++s) for (uint32_t l = 0; l < levels; ++l) {
            const uint32_t w = width >> l, h = height >> l, p[4] = {w, l, s, 0};
            id<MTLBuffer> out = [device newBufferWithLength:w * h * 4 options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> commands = [queue commandBuffer];
            id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
            [encoder setComputePipelineState:state];
            [encoder setTexture:texture atIndex:0];
            [encoder setBuffer:out offset:0 atIndex:0];
            [encoder setBytes:p length:sizeof p atIndex:1];
            [encoder dispatchThreads:MTLSizeMake(w, h, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            [encoder endEncoding];
            [commands commit];
            [commands waitUntilCompleted];
            const uint8_t *pixels = out.contents;
            for (uint32_t y = 0; y < h; ++y) for (uint32_t x = 0; x < w; ++x) {
                unsigned c[3];
                color(s * 1000 + l * 100 + y / 4 * ((w + 3) / 4) + x / 4, c);
                for (int k = 0; k < 3; ++k) same = same && abs((int)pixels[(y * w + x) * 4 + k] - (int)c[k]) <= 1;
            }
        }
        check("every slice and level as it was written", same);
    }
    check("the memory is given back once", freed == 1);
    free(memory);
}

// An .astc file in a layer, drawn by QuartzCore's own renderer.
static void image(id<Device> device, unsigned side) {
    enum { width = 96, height = 64 };
    const NSUInteger across = (width + side - 1) / side, down = (height + side - 1) / side;
    const uint8_t header[16] = {0x13, 0xab, 0xa1, 0x5c, (uint8_t)side, (uint8_t)side, 1, width, 0, 0, height, 0, 0, 1, 0, 0};
    NSMutableData *file = [NSMutableData dataWithBytes:header length:16];
    [file appendData:blocks(across, down, 7)];
    CGImageSourceRef reader = CGImageSourceCreateWithData((__bridge CFDataRef)file, NULL);
    CGImageRef picture = reader ? CGImageSourceCreateImageAtIndex(reader, 0, NULL) : NULL;
    char name[64];
    snprintf(name, sizeof name, "ImageIO reads an ASTC %ux%u file", side, side);
    check(name, picture && CGImageGetWidth(picture) == width && CGImageGetHeight(picture) == height);
    if (!picture) return;
    CALayer *layer = [CALayer layer];
    layer.geometryFlipped = YES;
    layer.frame = CGRectMake(0, 0, width, height);
    layer.magnificationFilter = layer.minificationFilter = kCAFilterNearest;
    layer.contents = (__bridge id)picture;
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:width height:height mipmapped:NO];
    desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> target = [device newTextureWithDescriptor:desc];
    id<MTLCommandQueue> queue = [device newCommandQueue];
    CARenderer *renderer = [CARenderer rendererWithMTLTexture:target options:@{kCARendererMetalCommandQueue: queue}];
    renderer.layer = layer;
    renderer.bounds = CGRectMake(0, 0, width, height);
    [CATransaction flush];
    [renderer beginFrameAtTime:CACurrentMediaTime() timeStamp:NULL];
    [renderer addUpdateRect:renderer.bounds];
    [renderer render];
    [renderer endFrame];
    id<MTLCommandBuffer> last = [queue commandBuffer];
    [last commit];
    [last waitUntilCompleted];
    NSMutableData *pixels = [NSMutableData dataWithLength:width * height * 4];
    [target getBytes:pixels.mutableBytes bytesPerRow:width * 4 fromRegion:MTLRegionMake2D(0, 0, width, height) mipmapLevel:0];
    const uint8_t *p = pixels.bytes;
    int worst = 0, upside = 0;
    for (NSUInteger y = 0; y < height; ++y) for (NSUInteger x = 0; x < width; ++x) for (int k = 0; k < 3; ++k) {
        unsigned c[3], d[3];
        color(7 + y / side * across + x / side, c);
        color(7 + (height - 1 - y) / side * across + x / side, d);
        const int got = p[(y * width + x) * 4 + 2 - k];
        worst = MAX(worst, abs(got - (int)c[k]));
        upside = MAX(upside, abs(got - (int)d[k]));
    }
    printf("RESULT ASTC %u drawn, largest difference %d (upside down %d)\n", side, worst, upside);
    snprintf(name, sizeof name, "QuartzCore draws the ASTC %ux%u image", side, side);
    check(name, MIN(worst, upside) <= 2);
    CGImageRelease(picture);
    CFRelease(reader);
}

int main(void) {
    @autoreleasepool {
        id<Device> device = (id<Device>)MTLCreateSystemDefaultDevice();
        compressed(device);
        image(device, 4);
        image(device, 8);
    }
    if (!failures) printf("PASS texture layouts\n");
    return failures != 0;
}
