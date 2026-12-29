// Precompiled Metal library: every kernel result is compared with the same
// algorithms compiled for the CPU, every pixel with a value known beforehand.
#import <Metal/Metal.h>
#import <objc/message.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>

int probe_setup(void *params, void *inputs, int count);
uint32_t probe_cpu(void *out, const void *params, const void *inputs, uint32_t id);

static id<MTLDevice> dev;
static id<MTLLibrary> lib;
static id<MTLCommandQueue> queue;

static int fail(const char *what, NSError *error) {
    printf("%s: %s\n", what, error.localizedDescription.UTF8String);
    return 1;
}
static id<MTLComputePipelineState> kernel(NSString *name) {
    NSError *error = nil;
    id<MTLComputePipelineState> state = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:name] error:&error];
    if (!state) fail(name.UTF8String, error);
    return state;
}
static id<MTLTexture> target(MTLPixelFormat format, int size, MTLTextureUsage usage) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:size height:size mipmapped:NO];
    d.usage = usage;
    return [dev newTextureWithDescriptor:d];
}
static int near_word(uint32_t got, uint32_t want, float relative) {
    float a, b;
    memcpy(&a, &got, 4);
    memcpy(&b, &want, 4);
    return fabsf(a - b) <= 2e-5f + relative * fabsf(b); // fast math and the precision D3D12 asks of trigonometry
}

static int integer_sampling(void) {
    const uint32_t words[] = {0x12345678, 0x80000001, UINT32_MAX, 17};
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:4 height:1 mipmapped:NO];
    desc.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> input = [dev newTextureWithDescriptor:desc];
    [input replaceRegion:MTLRegionMake2D(0,0,4,1) mipmapLevel:0 withBytes:words bytesPerRow:sizeof(words)];
    id<MTLBuffer> output = [dev newBufferWithLength:sizeof(words) options:MTLResourceStorageModeShared];
    NSError *error = nil;
    id<MTLComputePipelineState> pipeline = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"integer_pixels"] error:&error];
    if (!pipeline) return fail("integer sampling pipeline", error);
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
    [enc setComputePipelineState:pipeline]; [enc setTexture:input atIndex:0];
    [enc setSamplerState:[dev newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]] atIndex:0];
    [enc setBuffer:output offset:0 atIndex:0];
    [enc dispatchThreadgroups:MTLSizeMake(4,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
    [enc endEncoding]; [cmd commit]; [cmd waitUntilCompleted];
    if (memcmp(output.contents, words, sizeof(words))) return puts("integer sampling pixel mismatch"), 1;
    puts("four point-sampled R32Uint texels retained all 32 bits");
    return 0;
}

// SIMD-group functions (simd_lanes) over two threadgroups of 46 threads,
// checked against threadExecutionWidth: a group's last SIMD-group is partial
// unless the width divides 46. Lanes that would read an inactive lane are
// undefined in Metal and skipped.
static int simd_groups(void) {
    enum { T = 46, N = 2 * T, WORDS = 12 };
    NSError *error = nil;
    id<MTLComputePipelineState> pipeline = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"simd_lanes"] error:&error];
    if (!pipeline) return fail("SIMD-group pipeline", error);
    const uint32_t W = (uint32_t)pipeline.threadExecutionWidth;
    if (!W || W > 128) return printf("SIMD-group width %u\n", W), 1;
    id<MTLBuffer> output = [dev newBufferWithLength:N * WORDS * 4 options:MTLResourceStorageModeShared];
    memset(output.contents, 0xff, output.length);
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
    [enc setComputePipelineState:pipeline]; [enc setBuffer:output offset:0 atIndex:0];
    [enc dispatchThreadgroups:MTLSizeMake(2,1,1) threadsPerThreadgroup:MTLSizeMake(T,1,1)];
    [enc endEncoding]; [cmd commit]; [cmd waitUntilCompleted];
    const uint32_t *o = output.contents;
    unsigned checked = 0;
    for (uint32_t id = 0; id < N; ++id) {
        const uint32_t local = id % T, lane = local % W, group = local / W, base = id - lane;
        const uint32_t n = T - group * W < W ? T - group * W : W;
        uint32_t sum = 0, prefix = 0; float lanes = 0;
        for (uint32_t k = 0; k < n; ++k) { sum += (base + k) * 7 + 3; lanes += k; if (k < lane) prefix += (base + k) * 7 + 3; }
        const uint32_t *w = o + id * WORDS, v = id * 7 + 3;
        uint32_t lanes_bits; memcpy(&lanes_bits, &lanes, 4);
        int64_t expect[WORDS] = {lane, group, W, (T + W - 1) / W, sum, -1, -1, base * 7 + 3, prefix, (base + n - 1) * 7 + 3, lanes_bits, -1};
        if (lane + 1 >= W) expect[5] = v; else if (lane + 1 < n) expect[5] = (id + 1) * 7 + 3;
        if ((lane ^ 1) < n) expect[6] = (base + (lane ^ 1)) * 7 + 3;
        if (lane >= 2) expect[11] = (id - 2) * 7 + 3;
        else if (lane + W - 2 < n) expect[11] = (base + lane + W - 2) * 7 + 3 + 1000;
        for (unsigned k = 0; k < WORDS; ++k) {
            if (expect[k] < 0) continue;
            if (w[k] != (uint32_t)expect[k])
                return printf("SIMD-group thread %u word %u: %u, expected %u (width %u)\n", id, k, w[k], (uint32_t)expect[k], W), 1;
            ++checked;
        }
    }
    printf("SIMD-groups of %u lanes: %u words equal to the CPU\n", W, checked);
    return 0;
}

// pack_float_to_*, inverse hyperbolic functions and structure copies (packs),
// sixteen threads of twelve words each.
static uint32_t packed(const float *v, unsigned lanes, int snorm) {
    const unsigned width = 32 / lanes;
    const float scale = snorm ? (float)((1u << (width - 1)) - 1) : (float)((1u << width) - 1);
    uint32_t word = 0;
    for (unsigned k = 0; k < lanes; ++k) {
        const float x = fminf(fmaxf(v[k], snorm ? -1.0f : 0.0f), 1.0f);
        word |= ((uint32_t)(int32_t)rintf(x * scale) & ((1u << width) - 1)) << (k * width);
    }
    return word;
}
static int packs_and_copies(void) {
    enum { N = 16, WORDS = 12 };
    struct blob { uint32_t words[6]; float reals[2]; } blobs[4];
    for (unsigned b = 0; b < 4; ++b) {
        for (unsigned k = 0; k < 6; ++k) blobs[b].words[k] = b * 100 + k;
        blobs[b].reals[0] = b + 0.5f; blobs[b].reals[1] = b + 0.25f;
    }
    id<MTLBuffer> input = [dev newBufferWithBytes:blobs length:sizeof(blobs) options:MTLResourceStorageModeShared];
    id<MTLBuffer> output = [dev newBufferWithLength:N * WORDS * 4 options:MTLResourceStorageModeShared];
    NSError *error = nil;
    id<MTLComputePipelineState> pipeline = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"packs"] error:&error];
    if (!pipeline) return fail("packs pipeline", error);
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
    [enc setComputePipelineState:pipeline]; [enc setBuffer:output offset:0 atIndex:0]; [enc setBuffer:input offset:0 atIndex:1];
    [enc dispatchThreadgroups:MTLSizeMake(N,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
    [enc endEncoding]; [cmd commit]; [cmd waitUntilCompleted];
    const uint32_t *o = output.contents;
    for (uint32_t i = 0; i < N; ++i) {
        const uint32_t *w = o + i * WORDS;
        const float x = (float)((int)(i * 37 % 300) - 20) / 255.0f;
        const float v[4] = {x, x * 0.5f + 0.101f, 1.0f - x, 0.33f};
        const float s[4] = {v[0] * 2.0f - 1.0f, v[1] * 2.0f - 1.0f, v[2] * 2.0f - 1.0f, v[3] * 2.0f - 1.0f};
        const struct blob *b = &blobs[i & 3];
        uint32_t real; memcpy(&real, &b->reals[i & 1], 4);
        const uint32_t exact[WORDS] = {packed(v, 4, 0), packed(s, 4, 1), packed(v, 2, 0), 0, 0, 0, b->words[(i + 1) % 6],
                                       b->words[i % 6] + 1000, b->words[(i + 5) % 6], real, b->words[i % 6], i};
        for (unsigned k = 0; k < WORDS; ++k) {
            if (k >= 3 && k <= 5) continue;
            if (w[k] != exact[k]) return printf("packs thread %u word %u: %#x, expected %#x\n", i, k, w[k], exact[k]), 1;
        }
        const float h[3] = {asinhf(i * 0.25f - 2.0f), acoshf(i * 0.5f + 1.0f), atanhf(i * 0.11f - 0.9f)};
        for (unsigned k = 0; k < 3; ++k) {
            float got; memcpy(&got, &w[3 + k], 4);
            if (!(fabsf(got - h[k]) <= 1e-4f * fmaxf(1.0f, fabsf(h[k]))))
                return printf("packs thread %u inverse hyperbolic %u: %g, expected %g\n", i, k, got, h[k]), 1;
        }
    }
    puts("packed, inverse hyperbolic and copied values: 192 words verified");
    return 0;
}

// Constexpr samplers written as pointer constants (legacy_samplers), the form
// of older libraries: pixel coordinates with linear filtering and a gather,
// repeat addressing, and nearest filtering, on a 4x2 R32Float texture.
static int legacy_sampling(void) {
    float texels[8];
    for (unsigned k = 0; k < 8; ++k) texels[k] = (float)(k * 8);
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float width:4 height:2 mipmapped:NO];
    desc.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> input = [dev newTextureWithDescriptor:desc];
    [input replaceRegion:MTLRegionMake2D(0,0,4,2) mipmapLevel:0 withBytes:texels bytesPerRow:16];
    id<MTLBuffer> output = [dev newBufferWithLength:3 * 7 * sizeof(float) options:MTLResourceStorageModeShared];
    NSError *error = nil;
    id<MTLComputePipelineState> pipeline = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"legacy_samplers"] error:&error];
    if (!pipeline) return fail("legacy sampler pipeline", error);
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
    [enc setComputePipelineState:pipeline]; [enc setTexture:input atIndex:0]; [enc setBuffer:output offset:0 atIndex:0];
    [enc dispatchThreadgroups:MTLSizeMake(3,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
    [enc endEncoding]; [cmd commit]; [cmd waitUntilCompleted];
    const float *got = output.contents;
    for (unsigned i = 0; i < 3; ++i) {
        // The point (i + 1, 1) is the corner shared by columns i and i + 1 of both rows.
        // A gather returns the texels at (-,+), (+,+), (+,-), (-,-) of that corner.
        const float expect[7] = {8*i + 20, 8*(4 + i), 8*(5 + i), 8*(i + 1), 8*i, 8*i, 8*(4 + i)};
        for (unsigned k = 0; k < 7; ++k)
            if (got[i*7 + k] != expect[k])
                return printf("legacy sampler thread %u value %u: %g, expected %g\n", i, k, got[i*7 + k], expect[k]), 1;
    }
    puts("constexpr samplers of older libraries: 21 values equal to the CPU");
    return 0;
}

// sampler_choice: a linear or a nearest constexpr sampler picked at run time,
// by a select (odd threads linear) and by a phi (threads 2 and 3 linear), at
// u 0.3125 of a 4x1 R32Float texture of 0, 4, 8, 12: linear 3, nearest 4.
// Also the SPI -[MTLFunction returnType] of a kernel and of the fragment and
// vertex functions, which build_air_library.py makes return structures.
static int sampler_choice(void) {
    const float texels[4] = {0, 4, 8, 12};
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float width:4 height:1 mipmapped:NO];
    desc.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> input = [dev newTextureWithDescriptor:desc];
    [input replaceRegion:MTLRegionMake2D(0,0,4,1) mipmapLevel:0 withBytes:texels bytesPerRow:16];
    id<MTLBuffer> output = [dev newBufferWithLength:12 * sizeof(float) options:MTLResourceStorageModeShared];
    memset(output.contents, 0, 12 * sizeof(float));
    NSError *error = nil;
    id<MTLFunction> function = [lib newFunctionWithName:@"sampler_choice"];
    id<MTLComputePipelineState> pipeline = [dev newComputePipelineStateWithFunction:function error:&error];
    if (!pipeline) return fail("sampler choice pipeline", error);
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
    [enc setComputePipelineState:pipeline]; [enc setTexture:input atIndex:0]; [enc setBuffer:output offset:0 atIndex:0];
    [enc dispatchThreadgroups:MTLSizeMake(4,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
    [enc endEncoding]; [cmd commit]; [cmd waitUntilCompleted];
    const float *got = output.contents;
    const float expect[12] = {4, 4, 3, 4, 4, 3, 3, 3, 0, 0, 1, 1};
    for (unsigned k = 0; k < 12; ++k)
        if (fabsf(got[k] - expect[k]) > 1.0f / 64)
            return printf("sampler choice value %u: %g, expected %g\n", k, got[k], expect[k]), 1;
    SEL returnType = sel_registerName("returnType");
    const MTLDataType kernel = [((id (*)(id, SEL))objc_msgSend)(function, returnType) dataType];
    const MTLDataType fragment = [((id (*)(id, SEL))objc_msgSend)([lib newFunctionWithName:@"textured"], returnType) dataType];
    const MTLDataType vertex = [((id (*)(id, SEL))objc_msgSend)([lib newFunctionWithName:@"vertex_main"], returnType) dataType];
    if (kernel != MTLDataTypeNone || fragment != MTLDataTypeStruct || vertex != MTLDataTypeStruct)
        return printf("return types %lu %lu %lu\n", (unsigned long)kernel, (unsigned long)fragment, (unsigned long)vertex), 1;
    puts("run-time choice of constexpr samplers by select and phi: 12 values; return types none, struct, struct");
    return 0;
}

// constexpr samplers (constexpr_samplers): a comparison sampler (less, linear,
// clamp_to_zero) on a 2x1 depth texture of 0.25 and 0.75 against 0.5, and a
// point sampler on a 2x1 uint texture of 7 and 9, at u 0.25, 0.75 and -0.5;
// the comparison sampler also samples the depth plainly.
static int constexpr_samplers(void) {
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float width:2 height:1 mipmapped:NO];
    desc.usage = MTLTextureUsageShaderRead;
    desc.storageMode = MTLStorageModePrivate;
    id<MTLTexture> depth = [dev newTextureWithDescriptor:desc];
    MTLTextureDescriptor *idesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:2 height:1 mipmapped:NO];
    idesc.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> integers = [dev newTextureWithDescriptor:idesc];
    const uint32_t texels[2] = {7, 9};
    [integers replaceRegion:MTLRegionMake2D(0, 0, 2, 1) mipmapLevel:0 withBytes:texels bytesPerRow:8];
    const float depths[2] = {0.25f, 0.75f};
    id<MTLBuffer> staging = [dev newBufferWithBytes:depths length:sizeof(depths) options:MTLResourceStorageModeShared];
    id<MTLBuffer> out = [dev newBufferWithLength:9 * sizeof(float) options:MTLResourceStorageModeShared];
    NSError *error = nil;
    id<MTLComputePipelineState> pipeline = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"constexpr_samplers"] error:&error];
    if (!pipeline) return fail("constexpr sampler pipeline", error);
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cmd blitCommandEncoder];
    [blit copyFromBuffer:staging sourceOffset:0 sourceBytesPerRow:8 sourceBytesPerImage:8 sourceSize:MTLSizeMake(2, 1, 1)
               toTexture:depth destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
    [blit endEncoding];
    id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
    [enc setComputePipelineState:pipeline];
    [enc setTexture:depth atIndex:0];
    [enc setTexture:integers atIndex:1];
    [enc setBuffer:out offset:0 atIndex:0];
    [enc dispatchThreads:MTLSizeMake(3,1,1) threadsPerThreadgroup:MTLSizeMake(3,1,1)];
    [enc endEncoding]; [cmd commit]; [cmd waitUntilCompleted];
    const float *got = out.contents;
    // 0.5 < 0.25 fails, 0.5 < 0.75 passes, 0.5 < 0 (outside, zero) fails;
    // clamp_to_edge keeps u = -0.5 at the first texel. Plain sampling with the
    // comparison sampler: linear filtering at texel centres, zero outside.
    const float expect[9] = {0, 7, 0.25f, 1, 9, 0.75f, 0, 7, 0};
    for (int k = 0; k < 9; ++k)
        if (got[k] != expect[k]) return printf("constexpr sampler word %d: %g, expected %g\n", k, got[k], expect[k]), 1;
    puts("constexpr comparison and integer point samplers: 9 values as expected");
    return 0;
}

// A pointer advancing from a computed offset (pointer_walk): thread i writes
// i * 10 + k to words i * 8 + 1 + k for k up to i & 3.
static int pointer_walk(void) {
    id<MTLBuffer> out = [dev newBufferWithLength:64 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
    memset(out.contents, 0xee, 64 * sizeof(uint32_t));
    NSError *error = nil;
    id<MTLComputePipelineState> pipeline = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"pointer_walk"] error:&error];
    if (!pipeline) return fail("pointer walk pipeline", error);
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
    [enc setComputePipelineState:pipeline];
    [enc setBuffer:out offset:0 atIndex:0];
    [enc dispatchThreads:MTLSizeMake(8,1,1) threadsPerThreadgroup:MTLSizeMake(8,1,1)];
    [enc endEncoding]; [cmd commit]; [cmd waitUntilCompleted];
    const uint32_t *got = out.contents;
    for (uint32_t w = 0; w < 64; ++w) {
        const uint32_t i = w / 8, k = w % 8 - 1;
        const uint32_t expect = w % 8 >= 1 && k <= (i & 3) ? i * 10 + k : 0xeeeeeeeeu;
        if (got[w] != expect) return printf("pointer walk word %u: %#x, expected %#x\n", w, got[w], expect), 1;
    }
    puts("pointer phi from a computed offset: 64 words as expected");
    return 0;
}

// Quad reductions in a kernel (quad_lanes): 32 threads, those with id % 8 == 5
// inactive, which the reductions of their quads leave out.
static int quad_lanes(void) {
    id<MTLBuffer> out = [dev newBufferWithLength:64 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
    memset(out.contents, 0xee, 64 * sizeof(uint32_t));
    NSError *error = nil;
    id<MTLComputePipelineState> pipeline = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"quad_lanes"] error:&error];
    if (!pipeline) return fail("quad pipeline", error);
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
    [enc setComputePipelineState:pipeline];
    [enc setBuffer:out offset:0 atIndex:0];
    [enc dispatchThreads:MTLSizeMake(32,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
    [enc endEncoding]; [cmd commit]; [cmd waitUntilCompleted];
    const uint32_t *got = out.contents;
    for (uint32_t id = 0; id < 32; ++id) {
        uint32_t sum = 0, max_bits;
        float max = -1;
        for (uint32_t j = id & ~3u; j < (id & ~3u) + 4; ++j)
            if (j % 8 != 5) { sum += j * 7 + 3; if ((float)(j % 3) > max) max = (float)(j % 3); }
        memcpy(&max_bits, &max, 4);
        const uint32_t expect[2] = {id % 8 == 5 ? 0xeeeeeeeeu : sum, id % 8 == 5 ? 0xeeeeeeeeu : max_bits};
        if (got[2 * id] != expect[0] || got[2 * id + 1] != expect[1])
            return printf("quad thread %u: %#x %#x, expected %#x %#x\n", id, got[2 * id], got[2 * id + 1], expect[0], expect[1]), 1;
    }
    puts("kernel quad_sum and quad_max over the active threads of each quad");
    return 0;
}

// Writes at mipmap levels (mip_writes): an 8x8 R32Float texture with 4 levels;
// level 1 by a constant, level 2 and level 7 (past the texture) at run time.
static int mip_writes(void) {
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float width:8 height:8 mipmapped:YES];
    desc.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
    id<MTLTexture> image = [dev newTextureWithDescriptor:desc];
    if (image.mipmapLevelCount != 4) return printf("mip levels %lu\n", (unsigned long)image.mipmapLevelCount), 1;
    const float zeros[64] = {0};
    for (NSUInteger level = 0; level < 4; ++level)
        [image replaceRegion:MTLRegionMake2D(0, 0, 8 >> level, 8 >> level) mipmapLevel:level withBytes:zeros bytesPerRow:(8 >> level) * 4];
    const uint32_t levels[2] = {2, 7};
    NSError *error = nil;
    id<MTLComputePipelineState> pipeline = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"mip_writes"] error:&error];
    if (!pipeline) return fail("mip write pipeline", error);
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
    [enc setComputePipelineState:pipeline];
    [enc setTexture:image atIndex:0];
    [enc setBytes:levels length:sizeof(levels) atIndex:0];
    [enc dispatchThreads:MTLSizeMake(8,8,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
    [enc endEncoding]; [cmd commit]; [cmd waitUntilCompleted];
    for (NSUInteger level = 0; level < 4; ++level) {
        const unsigned size = 8 >> level;
        float got[64];
        [image getBytes:got bytesPerRow:size * 4 fromRegion:MTLRegionMake2D(0, 0, size, size) mipmapLevel:level];
        for (unsigned y = 0; y < size; ++y) for (unsigned x = 0; x < size; ++x) {
            const float expect = level == 1 ? 100.0f + x + 10 * y : level == 2 ? 200.0f + x + 10 * y : 0.0f;
            if (got[y * size + x] != expect)
                return printf("mip write level %lu %u,%u: %g, expected %g\n", (unsigned long)level, x, y, got[y * size + x], expect), 1;
        }
    }
    puts("mipmap writes: level 1 by a constant, level 2 at run time, level 7 dropped, levels 0 and 3 untouched");
    return 0;
}

// Arrays bound directly (resource_arrays): three 2x1 R32Float textures at
// texture indices 1-3, sampled at u = 0.375 through samplers 1 (nearest) and 2
// (linear), the texture chosen by a constant and by the thread; and Metal's
// extract_bits / insert_bits, including a whole word and no bits.
static uint32_t field_reference(uint32_t index) {
    const uint32_t x = 0xF0F0A5C3u, insert = 0x12345678u, offset = index * 5;
    const uint32_t bits = index == 0 ? 32 : index == 5 ? 0 : index * 3;
    const uint64_t ones = bits == 32 ? 0xffffffffu : (1ull << bits) - 1, mask = (ones << offset) & 0xffffffffu;
    const uint32_t field = bits ? (uint32_t)((x >> offset) & ones) : 0;
    const uint32_t signed_field = bits && (field >> (bits - 1)) & 1 ? (uint32_t)(field | ~ones) : field;
    const uint32_t inserted = (uint32_t)((x & ~mask) | (((uint64_t)insert << offset) & mask));
    return field ^ (signed_field * 7u) ^ inserted;
}
static int resource_arrays(void) {
    id<MTLTexture> images[3];
    for (unsigned k = 0; k < 3; ++k) {
        const float texels[2] = {10.0f * k + 1, 10.0f * k + 2};
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float width:2 height:1 mipmapped:NO];
        desc.usage = MTLTextureUsageShaderRead;
        images[k] = [dev newTextureWithDescriptor:desc];
        [images[k] replaceRegion:MTLRegionMake2D(0,0,2,1) mipmapLevel:0 withBytes:texels bytesPerRow:sizeof(texels)];
    }
    MTLSamplerDescriptor *linear = [MTLSamplerDescriptor new];
    linear.minFilter = linear.magFilter = MTLSamplerMinMagFilterLinear;
    id<MTLSamplerState> samplers[2] = {[dev newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]], [dev newSamplerStateWithDescriptor:linear]};
    id<MTLBuffer> output = [dev newBufferWithLength:12 * sizeof(uint32_t) options:MTLResourceStorageModeShared];
    NSError *error = nil;
    id<MTLComputePipelineState> pipeline = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"resource_arrays"] error:&error];
    if (!pipeline) return fail("resource array pipeline", error);
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
    [enc setComputePipelineState:pipeline];
    [enc setBuffer:output offset:0 atIndex:0];
    [enc setTextures:images withRange:NSMakeRange(1, 3)];
    [enc setSamplerStates:samplers withRange:NSMakeRange(1, 2)];
    [enc dispatchThreads:MTLSizeMake(6,1,1) threadsPerThreadgroup:MTLSizeMake(6,1,1)];
    [enc endEncoding]; [cmd commit]; [cmd waitUntilCompleted];
    const uint32_t *got = output.contents;
    for (uint32_t i = 0; i < 6; ++i) {
        float value;
        memcpy(&value, &got[2 * i], sizeof(value));
        const float expect = 21.0f * 1000.0f + 10.0f * (i % 3) + (i & 1 ? 1.25f : 1.0f);
        if (value != expect) return printf("resource array thread %u: %g, expected %g\n", i, value, expect), 1;
        if (got[2 * i + 1] != field_reference(i))
            return printf("bit fields thread %u: %#x, expected %#x\n", i, got[2 * i + 1], field_reference(i)), 1;
    }
    puts("resource arrays and bit fields: 12 words equal to the CPU");
    return 0;
}

// An argument buffer filled through MTLArgumentEncoder (argument_table): two
// buffers, an array of two R32Float textures, a sampler and constant data,
// encoded as the second element of an array of tables, next to a buffer bound
// directly. The output starts 16 bytes into its buffer.
static int argument_buffers(void) {
    id<MTLFunction> function = [lib newFunctionWithName:@"argument_table"];
    id<MTLArgumentEncoder> encoder = [function newArgumentEncoderWithBufferIndex:0];
    if (encoder.encodedLength != 48 || encoder.alignment != 8)
        return printf("argument buffer length %lu alignment %lu\n", (unsigned long)encoder.encodedLength, (unsigned long)encoder.alignment), 1;
    const float source[4] = {1, 2, 3, 4}, direct[4] = {1000, 2000, 3000, 4000};
    const float texels[2][4] = {{0.25f, 0.5f, 0.75f, 1}, {1, 2, 3, 4}};
    id<MTLBuffer> src = [dev newBufferWithBytes:source length:sizeof(source) options:MTLResourceStorageModeShared];
    id<MTLBuffer> side = [dev newBufferWithBytes:direct length:sizeof(direct) options:MTLResourceStorageModeShared];
    id<MTLBuffer> dst = [dev newBufferWithLength:16 + sizeof(source) options:MTLResourceStorageModeShared];
    id<MTLTexture> images[2];
    for (unsigned k = 0; k < 2; ++k) {
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float width:4 height:1 mipmapped:NO];
        desc.usage = MTLTextureUsageShaderRead;
        images[k] = [dev newTextureWithDescriptor:desc];
        [images[k] replaceRegion:MTLRegionMake2D(0,0,4,1) mipmapLevel:0 withBytes:texels[k] bytesPerRow:sizeof(texels[k])];
    }
    id<MTLSamplerState> nearest = [dev newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
    id<MTLBuffer> tables = [dev newBufferWithLength:2 * encoder.encodedLength options:MTLResourceStorageModeShared];
    [encoder setArgumentBuffer:tables startOffset:0 arrayElement:1];
    [encoder setBuffer:src offset:0 atIndex:0];
    [encoder setBuffer:dst offset:16 atIndex:1];
    [encoder setTextures:images withRange:NSMakeRange(2, 2)];
    [encoder setSamplerState:nearest atIndex:4];
    *(float *)[encoder constantDataAtIndex:5] = 0.5f;
    NSError *error = nil;
    id<MTLComputePipelineState> pipeline = [dev newComputePipelineStateWithFunction:function error:&error];
    if (!pipeline) return fail("argument buffer pipeline", error);
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
    [enc setComputePipelineState:pipeline];
    [enc setBuffer:tables offset:encoder.encodedLength atIndex:0];
    [enc setBuffer:side offset:0 atIndex:1];
    [enc useResource:src usage:MTLResourceUsageRead];
    [enc useResource:dst usage:MTLResourceUsageWrite];
    [enc useResources:images count:2 usage:MTLResourceUsageRead];
    [enc dispatchThreads:MTLSizeMake(4,1,1) threadsPerThreadgroup:MTLSizeMake(4,1,1)];
    [enc endEncoding]; [cmd commit]; [cmd waitUntilCompleted];
    const float *got = (const float *)((const uint8_t *)dst.contents + 16);
    for (unsigned i = 0; i < 4; ++i) {
        const float expect = source[i] * 0.5f + texels[0][i] + texels[1][i] * 100.0f + direct[i];
        if (got[i] != expect) return printf("argument buffer thread %u: %g, expected %g\n", i, got[i], expect), 1;
    }
    puts("argument buffer: 2 buffers, 2 textures, a sampler and a constant reached through MTLArgumentEncoder");
    return 0;
}

// A texel offset computed in the shader (offset_pixels): texel 1 of a 4x1
// R32Float texture, shifted by -1..2.
static int offset_sampling(void) {
    const float texels[] = {10, 20, 30, 40};
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float width:4 height:1 mipmapped:NO];
    desc.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> input = [dev newTextureWithDescriptor:desc];
    [input replaceRegion:MTLRegionMake2D(0,0,4,1) mipmapLevel:0 withBytes:texels bytesPerRow:sizeof(texels)];
    id<MTLBuffer> output = [dev newBufferWithLength:sizeof(texels) options:MTLResourceStorageModeShared];
    NSError *error = nil;
    id<MTLComputePipelineState> pipeline = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"offset_pixels"] error:&error];
    if (!pipeline) return fail("offset sampling pipeline", error);
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
    [enc setComputePipelineState:pipeline]; [enc setTexture:input atIndex:0];
    [enc setSamplerState:[dev newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]] atIndex:0];
    [enc setBuffer:output offset:0 atIndex:0];
    [enc dispatchThreadgroups:MTLSizeMake(4,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
    [enc endEncoding]; [cmd commit]; [cmd waitUntilCompleted];
    if (memcmp(output.contents, texels, sizeof(texels))) {
        const float *got = output.contents;
        return printf("offset sampling %g %g %g %g\n", got[0], got[1], got[2], got[3]), 1;
    }
    puts("four texels sampled through offsets computed in the shader");
    return 0;
}

// A sampler made with normalizedCoordinates NO takes texel coordinates; the
// same pipeline then samples the same coordinates through a normalized one.
static int texel_sampling(void) {
    const float texels[] = {10, 20, 30, 40}, clamped[] = {30, 40, 40, 40};
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float width:4 height:1 mipmapped:NO];
    desc.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> input = [dev newTextureWithDescriptor:desc];
    [input replaceRegion:MTLRegionMake2D(0,0,4,1) mipmapLevel:0 withBytes:texels bytesPerRow:sizeof(texels)];
    id<MTLBuffer> pixels = [dev newBufferWithLength:sizeof(texels) options:MTLResourceStorageModeShared];
    id<MTLBuffer> normalized = [dev newBufferWithLength:sizeof(texels) options:MTLResourceStorageModeShared];
    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.normalizedCoordinates = NO;
    id<MTLSamplerState> texel = [dev newSamplerStateWithDescriptor:sd];
    id<MTLSamplerState> unit = [dev newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
    NSError *error = nil;
    id<MTLComputePipelineState> pipeline = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"texel_pixels"] error:&error];
    if (!pipeline) return fail("texel sampling pipeline", error);
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
    [enc setComputePipelineState:pipeline]; [enc setTexture:input atIndex:0];
    [enc setSamplerState:texel atIndex:0]; [enc setBuffer:pixels offset:0 atIndex:0];
    [enc dispatchThreadgroups:MTLSizeMake(4,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
    [enc setSamplerState:unit atIndex:0]; [enc setBuffer:normalized offset:0 atIndex:0];
    [enc dispatchThreadgroups:MTLSizeMake(4,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
    [enc endEncoding]; [cmd commit]; [cmd waitUntilCompleted];
    const float *a = pixels.contents, *b = normalized.contents;
    if (memcmp(a, texels, sizeof(texels)) || memcmp(b, clamped, sizeof(clamped)))
        return printf("texel sampling %g %g %g %g / %g %g %g %g\n", a[0], a[1], a[2], a[3], b[0], b[1], b[2], b[3]), 1;
    puts("a sampler without normalized coordinates samples texel centres, a normalized one the same kernel's clamped coordinates");
    return 0;
}

// Textures over the rows of a buffer: what a kernel writes through one is in
// the buffer's bytes (rows 64 apart from offset 64), for the CPU too when the
// buffer is shared, and in another texture over the same rows.
static int buffer_textures(MTLStorageMode mode) {
    id<MTLBuffer> storage = [dev newBufferWithLength:256 options:(MTLResourceOptions)mode << MTLResourceStorageModeShift];
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float width:4 height:2 mipmapped:NO];
    desc.storageMode = mode;
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
    const NSUInteger align = [dev minimumLinearTextureAlignmentForPixelFormat:MTLPixelFormatR32Float];
    id<MTLTexture> written = [storage newTextureWithDescriptor:desc offset:64 bytesPerRow:64];
    id<MTLTexture> again = [storage newTextureWithDescriptor:desc offset:64 bytesPerRow:64];
    if (align != 64 || !written || !again || written.buffer != storage || written.bufferOffset != 64 || written.bufferBytesPerRow != 64)
        return printf("buffer texture: alignment %lu or texture\n", (unsigned long)align), 1;
    NSError *error = nil;
    id<MTLComputePipelineState> fill = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"fill_texels"] error:&error];
    id<MTLComputePipelineState> read = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"read_texels"] error:&error];
    if (!fill || !read) return fail("buffer texture pipelines", error);
    id<MTLBuffer> out = [dev newBufferWithLength:32 options:MTLResourceStorageModeShared];
    id<MTLBuffer> bytes = [dev newBufferWithLength:128 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
    [enc setComputePipelineState:fill]; [enc setTexture:written atIndex:0];
    [enc dispatchThreadgroups:MTLSizeMake(4,2,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
    [enc setComputePipelineState:read]; [enc setTexture:again atIndex:0]; [enc setBuffer:out offset:0 atIndex:0];
    [enc dispatchThreadgroups:MTLSizeMake(4,2,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
    [enc endEncoding];
    id<MTLBlitCommandEncoder> blit = [cmd blitCommandEncoder];
    [blit copyFromBuffer:storage sourceOffset:64 toBuffer:bytes destinationOffset:0 size:128];
    [blit endEncoding];
    [cmd commit]; [cmd waitUntilCompleted];
    const float *got = out.contents, *raw = bytes.contents;
    for (unsigned i = 0; i < 8; ++i) {
        const float want = (float)(i % 4 + 10 * (i / 4));
        if (got[i] != want || raw[(i / 4) * 16 + i % 4] != want)
            return printf("buffer texture %u: read %g, bytes %g, want %g\n", i, got[i], raw[(i / 4) * 16 + i % 4], want), 1;
    }
    if (mode == MTLStorageModeShared && memcmp((const char *)storage.contents + 64, raw, 128)) return puts("buffer texture: the shared bytes"), 1;
    if (mode == MTLStorageModePrivate)
        puts("a kernel's writes to a texture over a private buffer are in the buffer's rows and in a second texture over them");
    else puts("the same over a shared buffer, whose bytes the CPU sees");
    return 0;
}

static int gradient_sampling(void) {
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float width:4 height:4 mipmapped:YES];
    desc.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> image = [dev newTextureWithDescriptor:desc];
    for (unsigned level=0; level<3; ++level) {
        unsigned width = 4 >> level;
        float values[16];
        for (unsigned i=0; i<width*width; ++i) values[i] = (float)(level*100 + i);
        [image replaceRegion:MTLRegionMake2D(0,0,width,width) mipmapLevel:level withBytes:values bytesPerRow:width*sizeof(float)];
    }
    MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
    sd.mipFilter = MTLSamplerMipFilterNearest;
    NSError *error = nil;
    id<MTLComputePipelineState> state = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"gradient_pixels"] error:&error];
    if (!state) return fail("gradient pipeline", error);
    id<MTLBuffer> output = [dev newBufferWithLength:8 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> command = [queue commandBuffer];
    id<MTLComputeCommandEncoder> enc = [command computeCommandEncoder];
    [enc setComputePipelineState:state]; [enc setTexture:image atIndex:0];
    [enc setSamplerState:[dev newSamplerStateWithDescriptor:sd] atIndex:0]; [enc setBuffer:output offset:0 atIndex:0];
    [enc dispatchThreadgroups:MTLSizeMake(2,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
    [enc endEncoding]; [command commit]; [command waitUntilCompleted];
    const float *actual = output.contents;
    if (actual[0]!=6 || actual[1]!=101) return printf("gradient texels %f and %f\n",actual[0],actual[1]),1;
    puts("AIR gradients selected mip levels 0 and 1 with a texel offset");
    return 0;
}

static int compute(void) {
    enum { count = 64 };
    const int size = probe_setup(NULL, NULL, 0);
    id<MTLBuffer> params = [dev newBufferWithLength:size options:0], inputs = [dev newBufferWithLength:count * 16 options:0];
    const int cases = probe_setup(params.contents, inputs.contents, count);
    id<MTLBuffer> out = [dev newBufferWithLength:count * cases * 16 options:0];
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    id<MTLComputeCommandEncoder> e = [commands computeCommandEncoder];
    [e setComputePipelineState:kernel(@"probe")];
    [e setBuffer:out offset:0 atIndex:0];
    [e setBuffer:params offset:0 atIndex:1];
    [e setBuffer:inputs offset:0 atIndex:2];
    [e dispatchThreads:MTLSizeMake(count, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
    // Variables shared by a threadgroup: 8 threads, 3 groups.
    id<MTLBuffer> shared = [dev newBufferWithLength:24 * 4 options:0], counters = [dev newBufferWithLength:8 options:0];
    [e setComputePipelineState:kernel(@"groups")];
    [e setBuffer:shared offset:0 atIndex:0];
    [e setBuffer:counters offset:0 atIndex:1];
    [e dispatchThreadgroups:MTLSizeMake(3, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
    // [[threadgroup(n)]] arguments: 16 words and 4 words per group, then 8
    // and 4 with another group size (another translation).
    id<MTLBuffer> rings = [dev newBufferWithLength:48 * 4 options:0];
    [e setComputePipelineState:kernel(@"group_arguments")];
    [e setBuffer:rings offset:0 atIndex:0];
    [e setThreadgroupMemoryLength:64 atIndex:0];
    [e setThreadgroupMemoryLength:16 atIndex:1];
    [e dispatchThreadgroups:MTLSizeMake(2, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
    [e setBufferOffset:32 * 4 atIndex:0];
    [e setThreadgroupMemoryLength:32 atIndex:0];
    [e dispatchThreadgroups:MTLSizeMake(2, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
    // Mip level 1 is read, level 0 is sampled between its four middle texels.
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:4 height:4 mipmapped:YES];
    d.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> from = [dev newTextureWithDescriptor:d];
    uint32_t level0[16], level1[4] = {0xff000001, 0xff000203, 0xff040005, 0x80060700};
    for (int i = 0; i < 16; ++i) level0[i] = 0xff000000;
    level0[5] = 0xff0000ff, level0[6] = 0xff00ff00, level0[9] = 0xffff0000, level0[10] = 0xffffffff;
    [from replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:level0 bytesPerRow:16];
    [from replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:1 withBytes:level1 bytesPerRow:8];
    id<MTLTexture> to = target(MTLPixelFormatRGBA8Unorm, 8, MTLTextureUsageShaderWrite);
    uint32_t pixels[64] = {0};
    [to replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 withBytes:pixels bytesPerRow:32];
    id<MTLTexture> srgb = target(MTLPixelFormatRGBA8Unorm_sRGB, 8, MTLTextureUsageShaderWrite);
    [srgb replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 withBytes:pixels bytesPerRow:32];
    MTLSamplerDescriptor *linear = [MTLSamplerDescriptor new];
    linear.minFilter = linear.magFilter = MTLSamplerMinMagFilterLinear;
    linear.mipFilter = MTLSamplerMipFilterNearest;
    [e setComputePipelineState:kernel(@"image")];
    [e setTexture:from atIndex:0];
    [e setTexture:to atIndex:1];
    [e setSamplerState:[dev newSamplerStateWithDescriptor:linear] atIndex:0];
    [e dispatchThreads:MTLSizeMake(7, 5, 1) threadsPerThreadgroup:MTLSizeMake(4, 4, 1)];
    [e setTexture:srgb atIndex:1];
    [e dispatchThreads:MTLSizeMake(7, 5, 1) threadsPerThreadgroup:MTLSizeMake(4, 4, 1)];
    [e endEncoding];
    [commands commit];
    [commands waitUntilCompleted];

    int wrong = 0;
    const uint32_t *got = out.contents;
    static uint32_t cpu[count * 128];
    if (cases > 32) return puts("more cases than the CPU buffer holds"), 1;
    for (uint32_t id = 0; id < count; ++id) {
        const uint32_t floats = probe_cpu(cpu, params.contents, inputs.contents, id);
        for (int i = 0; i < cases * 4; ++i) {
            const uint32_t value = got[id * cases * 4 + i], want = cpu[id * cases * 4 + i];
            if (value == want || ((floats >> (i / 4) & 1) && near_word(value, want, i == 15 ? 1.0f / 1024 : 6e-5f))) continue; // word 15 is a half
            float a, b;
            memcpy(&a, &value, 4);
            memcpy(&b, &want, 4);
            if (++wrong <= 40) printf("thread %u case %d word %d: gpu %08x (%g) cpu %08x (%g)\n", id, i / 4, i % 4, value, a, want, b);
        }
    }
    if (wrong) return printf("%d of %d words differ\n", wrong, count * cases * 4), 1;
    const uint32_t *s = shared.contents, *c = counters.contents;
    for (uint32_t id = 0; id < 24; ++id) {
        const uint32_t base = id / 8 * 8, sum = 8 * (base * 10 + 1) + 280;
        const uint32_t expect = sum + (((base + (id + 7) % 8) * 10 + 1) << 16) + id / 8 * 0x1000000;
        if (s[id] != expect) return printf("threadgroup word %u: %08x expected %08x\n", id, s[id], expect), 1;
    }
    if (c[0] != 276 || c[1] != 23) return printf("atomics %u %u\n", c[0], c[1]), 1;
    // group_arguments: out[id] = ring[(lane + 1) % size] + (bias[lane % 4] << 16),
    // ring[lane] = id * 3 + 1 within the group, bias[k] = k + 100.
    const uint32_t *ring = rings.contents;
    for (uint32_t i = 0; i < 48; ++i) {
        const uint32_t size = i < 32 ? 16 : 8, id = i < 32 ? i : i - 32, lane = id % size;
        const uint32_t expect = (id - lane + (lane + 1) % size) * 3 + 1 + ((lane % 4 + 100) << 16);
        if (ring[i] != expect) return printf("threadgroup argument word %u: %08x expected %08x\n", i, ring[i], expect), 1;
    }
    [to getBytes:pixels bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
    for (int i = 0; i < 64; ++i) {
        const int x = i % 8, y = i / 8;
        const uint32_t expect = x >= 7 || y >= 5 ? 0 : x < 4 ? level1[(y & 1) * 2 + (x & 1)] : 0xff808080;
        if (pixels[i] != expect && !(expect == 0xff808080 && pixels[i] == 0xff7f7f7f))
            return printf("image %d,%d: %08x expected %08x\n", x, y, pixels[i], expect), 1;
    }
    [srgb getBytes:pixels bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
    for (int i = 0; i < 64; ++i) {
        const int x = i % 8, y = i / 8;
        if (x >= 7 || y >= 5) {
            if (pixels[i]) return printf("sRGB write outside grid at %d,%d\n", x, y), 1;
            continue;
        }
        const uint32_t source = level1[(y & 1) * 2 + (x & 1)];
        for (int k = 0; k < 4; ++k) {
            const double v = x < 4 ? ((source >> (8 * k)) & 255) / 255.0 : k == 3 ? 1.0 : 0.5;
            const double encoded = k == 3 ? v : v <= 0.0031308 ? 12.92 * v : 1.055 * pow(v, 1.0 / 2.4) - 0.055;
            const int expected = (int)lround(encoded * 255), got = (pixels[i] >> (8 * k)) & 255;
            if (abs(got - expected) > 1)
                return printf("sRGB %d,%d channel %d: %d expected %d\n", x, y, k, got, expected), 1;
        }
    }
    puts("AIR compute matched linear and sRGB texture bytes including alpha and grid edges");
    return 0;
}

static id<MTLRenderPipelineState> pipeline(NSString *fragment, MTLPixelFormat depth, NSError **error) {
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [lib newFunctionWithName:@"vertex_main"];
    d.fragmentFunction = fragment ? [lib newFunctionWithName:fragment] : nil;
    if (fragment) d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    d.depthAttachmentPixelFormat = depth;
    MTLVertexDescriptor *v = [MTLVertexDescriptor vertexDescriptor];
    v.attributes[0].format = MTLVertexFormatFloat3;
    v.attributes[1].format = MTLVertexFormatUChar4Normalized;
    v.attributes[1].offset = 12;
    v.layouts[0].stride = 16;
    d.vertexDescriptor = v;
    return [dev newRenderPipelineStateWithDescriptor:d options:0 reflection:nil error:error];
}

struct Corner { float x, y, z; uint32_t color; };
static int point_sprites(void) {
    MTLRenderPipelineDescriptor *desc = [MTLRenderPipelineDescriptor new];
    desc.vertexFunction = [lib newFunctionWithName:@"point_vertex"];
    desc.fragmentFunction = [lib newFunctionWithName:@"point_fragment"];
    desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    NSError *error = nil;
    id<MTLRenderPipelineState> pipeline = [dev newRenderPipelineStateWithDescriptor:desc error:&error];
    if (!pipeline) return fail("point sprite pipeline", error);
    MTLTextureDescriptor *targetDesc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:8 mipmapped:NO];
    targetDesc.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> target = [dev newTextureWithDescriptor:targetDesc];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0,0,0,0);
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:pass];
    [enc setRenderPipelineState:pipeline];
    [enc drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:2];
    [enc endEncoding]; [cmd commit]; [cmd waitUntilCompleted];
    uint8_t pixels[8][16][4];
    [target getBytes:pixels bytesPerRow:64 fromRegion:MTLRegionMake2D(0,0,16,8) mipmapLevel:0];
    for (int y=0; y<8; ++y) for (int x=0; x<16; ++x) {
        int first = x>=2 && x<6 && y>=2 && y<6, second = x>=11 && x<13 && y>=3 && y<5;
        int expected[4] = {0};
        if (first || second) {
            int size = first ? 4 : 2;
            expected[0] = (int)lroundf(255*(x-(first?2:11)+0.5f)/size);
            expected[1] = (int)lroundf(255*(y-(first?2:3)+0.5f)/size);
            expected[2] = first ? 64 : 191;
            expected[3] = 255;
        }
        for (int k=0; k<4; ++k) if (abs(pixels[y][x][k]-expected[k])>1) {
            printf("point sprite %d,%d channel %d got %u expected %d\n", x,y,k,pixels[y][x][k],expected[k]);
            return 1;
        }
    }
    puts("4x4 and 2x2 point sprites, fragment coordinates and untouched pixels verified");
    return 0;
}

// MTLCommandBuffer.h: a command buffer made with retained references keeps the
// resources it encodes, render pass attachments included, until it completes.
// The client drops its texture right after encoding a clear into it.
static int released_target(void) {
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    __weak id<MTLTexture> weak = nil;
    @autoreleasepool {
        id<MTLTexture> texture = target(MTLPixelFormatRGBA8Unorm, 4, MTLTextureUsageRenderTarget);
        weak = texture;
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor new];
        pass.colorAttachments[0].texture = texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(1, 0, 0, 1);
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        [[cmd renderCommandEncoderWithDescriptor:pass] endEncoding];
    }
    if (!weak) return puts("render target released before its command buffer completed"), 1;
    uint32_t pixel = 0;
    [weak getBytes:&pixel bytesPerRow:16 fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0]; // still alive, before the clear
    [cmd commit];
    [cmd waitUntilCompleted];
    if (cmd.status != MTLCommandBufferStatusCompleted) return puts("command buffer with a released target did not complete"), 1;
    puts("render target dropped by the client stays alive until its command buffer completes");
    return 0;
}

static int render(void) {
    NSError *error = nil;
    if (pipeline(@"unlinked", 0, &error)) return puts("a fragment input without a vertex output was accepted"), 1;
    if (![error.localizedDescription containsString:@"user(missing)"]) return fail("link error", error);
    id<MTLRenderPipelineState> depth_only = pipeline(nil, MTLPixelFormatDepth32Float, &error), textured = pipeline(@"textured", 0, &error),
        blend = pipeline(@"blend", 0, &error), shadow = pipeline(@"shadow", 0, &error);
    if (!depth_only || !textured || !blend || !shadow) return fail("pipeline", error);
    // Two quads of four corners. The second, yellow one is drawn through a base vertex.
    const struct Corner quads[8] = {{-1, -1, 0, 0}, {-1, 1, 0, 0}, {1, -1, 0, 0}, {1, 1, 0, 0},
        {-1, -1, 0, 0xff00ffff}, {-1, 1, 0, 0xff00ffff}, {1, -1, 0, 0xff00ffff}, {1, 1, 0, 0xff00ffff}};
    const uint16_t strip[4] = {0, 1, 2, 3};
    id<MTLBuffer> vertices = [dev newBufferWithBytes:quads length:sizeof(quads) options:0];
    id<MTLBuffer> indices = [dev newBufferWithBytes:strip length:sizeof(strip) options:0];
    id<MTLTexture> map = target(MTLPixelFormatDepth32Float, 16, MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
    id<MTLTexture> color = target(MTLPixelFormatRGBA8Unorm, 16, MTLTextureUsageRenderTarget);
    id<MTLTexture> lit = target(MTLPixelFormatRGBA8Unorm, 16, MTLTextureUsageRenderTarget);
    id<MTLTexture> image = target(MTLPixelFormatRGBA8Unorm, 2, MTLTextureUsageShaderRead);
    const uint32_t texels[4] = {0xff0000ff, 0xff00ff00, 0xffff0000, 0xffffffff};
    [image replaceRegion:MTLRegionMake2D(0, 0, 2, 2) mipmapLevel:0 withBytes:texels bytesPerRow:8];
    MTLDepthStencilDescriptor *writes = [MTLDepthStencilDescriptor new];
    writes.depthWriteEnabled = YES;
    MTLSamplerDescriptor *compare = [MTLSamplerDescriptor new];
    compare.compareFunction = MTLCompareFunctionLess;
    id<MTLSamplerState> nearest = [dev newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]], less = [dev newSamplerStateWithDescriptor:compare];

    id<MTLCommandBuffer> commands = [queue commandBuffer];
    // Depth 0.25 on the left half (instance 1 moves the quad by -1), cleared to 1 on the right.
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor new];
    pass.depthAttachment.texture = map;
    pass.depthAttachment.loadAction = MTLLoadActionClear;
    pass.depthAttachment.clearDepth = 1;
    pass.depthAttachment.storeAction = MTLStoreActionStore;
    id<MTLRenderCommandEncoder> e = [commands renderCommandEncoderWithDescriptor:pass];
    const float offsets[8] = {9, 9, 9, 9, -1, 0, 0.25f, 0}, none[4] = {0, 0, 0, 0};
    [e setRenderPipelineState:depth_only];
    [e setDepthStencilState:[dev newDepthStencilStateWithDescriptor:writes]];
    [e setVertexBuffer:vertices offset:0 atIndex:0];
    [e setVertexBytes:offsets length:sizeof(offsets) atIndex:2];
    [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:1 baseInstance:1];
    [e endEncoding];

    pass = [MTLRenderPassDescriptor new];
    pass.colorAttachments[0].texture = color;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    e = [commands renderCommandEncoderWithDescriptor:pass];
    const float white[4] = {1, 1, 1, 1}, tint[4] = {0.25f, 0, 0.5f, 0};
    [e setVertexBuffer:vertices offset:0 atIndex:0];
    [e setVertexBytes:none length:sizeof(none) atIndex:2];
    [e setRenderPipelineState:textured];
    [e setFragmentTexture:image atIndex:3];
    [e setFragmentSamplerState:nearest atIndex:1];
    [e setFragmentBytes:white length:sizeof(white) atIndex:0];
    [e drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:4 indexType:MTLIndexTypeUInt16 indexBuffer:indices
           indexBufferOffset:0 instanceCount:1 baseVertex:4 baseInstance:0];
    // Two draws, each reads the colour that the previous one left.
    [e setRenderPipelineState:blend];
    [e setScissorRect:(MTLScissorRect){0, 8, 16, 8}];
    [e setFragmentBytes:tint length:sizeof(tint) atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    [e endEncoding];

    pass.colorAttachments[0].texture = lit;
    e = [commands renderCommandEncoderWithDescriptor:pass];
    [e setVertexBuffer:vertices offset:0 atIndex:0];
    [e setVertexBytes:none length:sizeof(none) atIndex:2];
    [e setRenderPipelineState:shadow];
    [e setFragmentTexture:map atIndex:0];
    [e setFragmentSamplerState:less atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    [e endEncoding];
    [commands commit];
    [commands waitUntilCompleted];

    uint32_t pixels[256];
    [color getBytes:pixels bytesPerRow:64 fromRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0];
    for (int i = 0; i < 256; ++i) {
        const int x = i % 16, y = i / 16;
        const uint32_t got = pixels[i], yellow = texels[(y < 8) * 2 + (x >= 8)] & 0xffff; // v grows upwards
        if (y >= 8) { // below * 0.5 + tint, twice
            for (int k = 0; k < 3; ++k) {
                const float below = (yellow >> (8 * k) & 255) / 255.0f, want = (below * 0.5f + tint[k]) * 0.5f + tint[k];
                if (fabsf((got >> (8 * k) & 255) - want * 255) > 1.01f) return printf("blend %d,%d: %08x\n", x, y, got), 1;
            }
        } else if (x < 2 && y < 2) {
            if (got) return printf("discard %d,%d: %08x\n", x, y, got), 1;
        } else {
            if ((got & 0xffffff) != yellow) return printf("textured %d,%d: %08x expected %08x\n", x, y, got, yellow), 1;
            if (got >> 24 != 4 && got >> 24 != 5) // the first vertex of each triangle, from base vertex 4
                return printf("flat vertex id %d,%d: %08x\n", x, y, got), 1;
        }
    }
    [lit getBytes:pixels bytesPerRow:64 fromRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0];
    for (int i = 0; i < 256; ++i) {
        const uint32_t expect = i % 16 < 8 ? 0xffff0000 : 0xffff00ff; // 0.5 < 0.25 is dark, 0.5 < 1 is lit
        if (pixels[i] != expect) return printf("shadow %d,%d: %08x expected %08x\n", i % 16, i / 16, pixels[i], expect), 1;
    }
    return 0;
}

// Framebuffer fetch in a 4-sample pass: each sample reads its own colour,
// twice, and the resolve averages equal samples.
static int multisample_blend(void) {
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [lib newFunctionWithName:@"vertex_main"];
    d.fragmentFunction = [lib newFunctionWithName:@"blend"];
    d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    d.rasterSampleCount = 4;
    MTLVertexDescriptor *v = [MTLVertexDescriptor vertexDescriptor];
    v.attributes[0].format = MTLVertexFormatFloat3;
    v.attributes[1].format = MTLVertexFormatUChar4Normalized;
    v.attributes[1].offset = 12;
    v.layouts[0].stride = 16;
    d.vertexDescriptor = v;
    NSError *error = nil;
    id<MTLRenderPipelineState> blend = [dev newRenderPipelineStateWithDescriptor:d options:0 reflection:nil error:&error];
    if (!blend) return fail("multisample blend pipeline", error);
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:NO];
    td.textureType = MTLTextureType2DMultisample;
    td.sampleCount = 4;
    td.usage = MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> samples = [dev newTextureWithDescriptor:td];
    id<MTLTexture> resolved = target(MTLPixelFormatRGBA8Unorm, 8, MTLTextureUsageRenderTarget);
    const struct Corner quad[4] = {{-1, -1, 0, 0}, {-1, 1, 0, 0}, {1, -1, 0, 0}, {1, 1, 0, 0}};
    const float none[4] = {0, 0, 0, 0}, tint[4] = {0.25f, 0, 0.5f, 0}, clear[3] = {0.2f, 0.4f, 0.6f};
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor new];
    pass.colorAttachments[0].texture = samples;
    pass.colorAttachments[0].resolveTexture = resolved;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(clear[0], clear[1], clear[2], 1);
    pass.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    id<MTLRenderCommandEncoder> e = [commands renderCommandEncoderWithDescriptor:pass];
    [e setRenderPipelineState:blend];
    [e setVertexBytes:quad length:sizeof(quad) atIndex:0];
    [e setVertexBytes:none length:sizeof(none) atIndex:2];
    [e setFragmentBytes:tint length:sizeof(tint) atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
    [e endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    if (commands.status != MTLCommandBufferStatusCompleted) return puts("multisample blend did not complete"), 1;
    uint32_t pixels[64];
    [resolved getBytes:pixels bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
    for (int i = 0; i < 64; ++i)
        for (int k = 0; k < 3; ++k) {
            const float want = (clear[k] * 0.5f + tint[k]) * 0.5f + tint[k];
            if (fabsf((pixels[i] >> (8 * k) & 255) - want * 255) > 1.51f)
                return printf("multisample blend %d,%d: %08x\n", i % 8, i / 8, pixels[i]), 1;
        }
    puts("framebuffer fetch of a 4-sample attachment verified");
    return 0;
}
// Relocate a valid test library's bitcode past 4 GiB. No padding is written.
// Reuse the compute/pixel tests after unlink to exercise deferred shader reads.
static id<MTLLibrary> largeLibrary(NSData *bytes, NSError **error) {
    if (bytes.length < 88) return nil;
    const uint8_t *src = bytes.bytes;
    uint64_t code, length;
    memcpy(&code, src + 72, 8);
    memcpy(&length, src + 80, 8);
    if (code < 88 || code > bytes.length || length != bytes.length - code) return nil;
    NSMutableData *directory = [NSMutableData dataWithBytes:src length:code];
    const uint64_t far = UINT64_C(0x100000000) + code;
    const uint64_t size = far + length;
    memcpy((uint8_t *)directory.mutableBytes + 16, &size, 8);
    memcpy((uint8_t *)directory.mutableBytes + 72, &far, 8);
    NSString *path = @"/private/var/tmp/test-large.metallib";
    int fd = open(path.fileSystemRepresentation, O_CREAT | O_RDWR | O_EXCL, 0600);
    if (fd < 0) return printf("large file: open errno %d\n", errno), nil;
    BOOL ok = pwrite(fd, directory.bytes, code, 0) == code &&
              pwrite(fd, src + code, length, far) == length;
    if (!ok) printf("large file: write errno %d\n", errno);
    if (close(fd)) ok = NO;
    id<MTLLibrary> library = ok ? [dev newLibraryWithFile:path error:error] : nil;
    if (unlink(path.fileSystemRepresentation)) return nil;
    return library;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        dev = MTLCreateSystemDefaultDevice();
        queue = [dev newCommandQueue];
        NSError *error = nil;
        NSString *path = [NSBundle.mainBundle pathForResource:@"default" ofType:@"metallib"];
        lib = [dev newDefaultLibrary];
        if (!lib || ![dev newLibraryWithFile:path error:&error]) return fail("library", error);
        NSData *bytes = [NSData dataWithContentsOfFile:path];
        dispatch_data_t data = dispatch_data_create(bytes.bytes, bytes.length, nil, DISPATCH_DATA_DESTRUCTOR_DEFAULT);
        if ([dev newLibraryWithData:data error:&error].functionNames.count != 27) return fail("library data", error);
        if ([dev newLibraryWithData:dispatch_data_create("MTLBx", 5, nil, DISPATCH_DATA_DESTRUCTOR_DEFAULT) error:&error] || !error)
            return puts("damaged library accepted"), 1;
        if (argc == 2 && !strcmp(argv[1], "large")) {
            lib = largeLibrary(bytes, &error);
            if (!lib || lib.functionNames.count != 27) return printf("large file: %lu functions, %s\n", (unsigned long)lib.functionNames.count, error.localizedDescription.UTF8String), 1;
        }
        if ([lib newFunctionWithName:@"none"] || [lib newFunctionWithName:@"textured"].functionType != MTLFunctionTypeFragment ||
            [lib newFunctionWithName:@"probe"].functionType != MTLFunctionTypeKernel) return puts("function lookup"), 1;
        if (argc == 2 && !strcmp(argv[1], "points")) return point_sprites();
        if (argc == 2 && !strcmp(argv[1], "gradient")) return gradient_sampling();
        if (argc == 2 && !strcmp(argv[1], "arguments")) return argument_buffers();
        if (argc == 2 && !strcmp(argv[1], "arrays")) return resource_arrays();
        if (argc == 2 && !strcmp(argv[1], "mips")) return mip_writes();
        if (argc == 2 && !strcmp(argv[1], "quads")) return quad_lanes();
        if (argc == 2 && !strcmp(argv[1], "walk")) return pointer_walk();
        if (argc == 2 && !strcmp(argv[1], "samplers")) return constexpr_samplers();
        if (argc == 2 && !strcmp(argv[1], "choice")) return sampler_choice();
        if (argc == 2 && !strcmp(argv[1], "retain")) return released_target();
        if (argc == 2 && !strcmp(argv[1], "msaa-fetch")) return multisample_blend();
        if (integer_sampling() || offset_sampling() || texel_sampling() || buffer_textures(MTLStorageModePrivate) || buffer_textures(MTLStorageModeShared) || argument_buffers() || resource_arrays() || mip_writes() || quad_lanes() || pointer_walk() || constexpr_samplers() || sampler_choice() || released_target() || legacy_sampling() || packs_and_copies() || simd_groups() || gradient_sampling() || compute() || render() || multisample_blend()) return 1;
        puts("precompiled library: 5632 kernel words equal to the CPU, 48 threadgroup argument words, 576 pixels verified");
        return 0;
    }
}
