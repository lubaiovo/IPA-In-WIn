// A switch over a few bits, which older compilers narrow to an integer of an odd
// width (trunc i32 to i3, i31; libraries in apps have it, the device's compiler
// keeps i32), and integer textures read through a filtering constexpr sampler,
// for which Metal returns the nearest texel.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>

static NSString *const source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "static float blend(uint mode, float a, float b) {\n"
     "    switch (mode & 7) {\n"
     "    case 0: return a + b;\n"
     "    case 1: return a * b;\n"
     "    case 2: return max(a, b);\n"
     "    case 3: return a - b * a;\n"
     "    case 5: return sqrt(a) + b;\n"
     "    default: return a;\n"
     "    }\n"
     "}\n"
     "static float half_range(uint v, float a, float b) {\n"
     "    switch (v >> 1) {\n"
     "    case 0: return a - b;\n"
     "    case 9: return a * 3 + b;\n"
     "    case 0x7fffffff: return b * b;\n"
     "    default: return -a;\n"
     "    }\n"
     "}\n"
     "kernel void widths(device const uint *in [[buffer(0)]], device float2 *out [[buffer(1)]], uint i [[thread_position_in_grid]]) {\n"
     "    const float a = 4, b = float(i) * 0.25;\n"
     "    out[i] = float2(blend(in[i], a, b), half_range(in[i], a, b));\n"
     "}\n"
     "kernel void texels(texture2d<uint> whole [[texture(0)]], texture2d<float> real [[texture(1)]], sampler given [[sampler(0)]],\n"
     "                   device float4 *out [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
     "    constexpr sampler smooth(filter::linear, address::clamp_to_edge);\n"
     "    const float2 at = float2((float(i) + 0.4) / 8, 0.5);\n"
     "    out[i] = float4(whole.sample(smooth, at, level(0)).x, real.sample(smooth, at, level(0)).x,\n"
     "                    whole.sample(given, at, level(0)).x, float(whole.read(uint2(i / 2, 0)).x));\n"
     "}\n";

static float blend(uint32_t mode, float a, float b) {
    switch (mode & 7) {
    case 0: return a + b;
    case 1: return a * b;
    case 2: return a > b ? a : b;
    case 3: return a - b * a;
    case 5: return 2 + b; // sqrt(4)
    default: return a;
    }
}
static float half_range(uint32_t v, float a, float b) {
    switch (v >> 1) {
    case 0: return a - b;
    case 9: return a * 3 + b;
    case 0x7fffffff: return b * b;
    default: return -a;
    }
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
        if (!library) { printf("FAIL library %s\n", error.localizedDescription.UTF8String); return 1; }
        id<MTLComputePipelineState> widths = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"widths"] error:&error];
        id<MTLComputePipelineState> texels = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"texels"] error:&error];
        const uint32_t in[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 18, 19, 0xffffffff, 0xfffffffe, 0x80000001, 0x80000012, 0x7fffffff};
        id<MTLBuffer> numbers = [device newBufferWithBytes:in length:sizeof in options:0];
        id<MTLBuffer> out = [device newBufferWithLength:16 * 8 options:0], read = [device newBufferWithLength:8 * 16 options:0];
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Uint width:4 height:1 mipmapped:NO];
        id<MTLTexture> whole = [device newTextureWithDescriptor:d];
        d.pixelFormat = MTLPixelFormatR32Float;
        id<MTLTexture> real = [device newTextureWithDescriptor:d];
        const uint32_t counts[4] = {10, 20, 40, 80};
        const float values[4] = {10, 20, 40, 80};
        [whole replaceRegion:MTLRegionMake2D(0, 0, 4, 1) mipmapLevel:0 withBytes:counts bytesPerRow:16];
        [real replaceRegion:MTLRegionMake2D(0, 0, 4, 1) mipmapLevel:0 withBytes:values bytesPerRow:16];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> given = [device newSamplerStateWithDescriptor:sd];

        id<MTLCommandBuffer> commands = [[device newCommandQueue] commandBuffer];
        id<MTLComputeCommandEncoder> e = [commands computeCommandEncoder];
        [e setComputePipelineState:widths];
        [e setBuffer:numbers offset:0 atIndex:0];
        [e setBuffer:out offset:0 atIndex:1];
        [e dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
        [e setComputePipelineState:texels];
        [e setTexture:whole atIndex:0];
        [e setTexture:real atIndex:1];
        [e setSamplerState:given atIndex:0];
        [e setBuffer:read offset:0 atIndex:0];
        [e dispatchThreads:MTLSizeMake(8, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
        [e endEncoding];
        [commands commit];
        [commands waitUntilCompleted];

        int failures = commands.status != MTLCommandBufferStatusCompleted;
        const float *got = out.contents;
        for (int i = 0; i < 16; ++i) {
            const float a = blend(in[i], 4, i * .25f), b = half_range(in[i], 4, i * .25f);
            if (fabsf(got[2 * i] - a) > 1e-4f || fabsf(got[2 * i + 1] - b) > 1e-4f) {
                printf("FAIL %#x gives %g %g, not %g %g\n", in[i], got[2 * i], got[2 * i + 1], a, b);
                ++failures;
            }
        }
        const float *t = read.contents;
        for (int i = 0; i < 8; ++i) {
            const float x = (i + .4f) / 8 * 4, at = fminf(fmaxf(x - .5f, 0), 3);
            const int low = (int)at, high = low < 3 ? low + 1 : 3;
            const float nearest = values[(int)x], mixed = values[low] + (values[high] - values[low]) * (at - low);
            if (t[4 * i] != nearest || fabsf(t[4 * i + 1] - mixed) > .5f || t[4 * i + 2] != nearest || t[4 * i + 3] != values[i / 2]) {
                printf("FAIL texel %d gives %g %g %g %g, not %g %g\n", i, t[4 * i], t[4 * i + 1], t[4 * i + 2], t[4 * i + 3], nearest, mixed);
                ++failures;
            }
        }
        printf(failures ? "FAIL narrow integers %d\n" : "PASS narrow integers\n", failures);
        return failures != 0;
    }
}
