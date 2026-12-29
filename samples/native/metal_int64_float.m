// float to 64-bit integer for every exponent in range, compared with the CPU.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static NSString *const kSource = @"#include <metal_stdlib>\nusing namespace metal;\n"
"kernel void convert(const device float *src [[buffer(0)]], device ulong *dst [[buffer(1)]], uint i [[thread_position_in_grid]]) {\n"
"    float f = src[i];\n"
"    dst[i * 3] = ulong(fabs(f));\n"
"    dst[i * 3 + 1] = ulong(long(f));\n"
"    dst[i * 3 + 2] = ulong(half(clamp(f, 0.0f, 60000.0f)));\n"
"}\n";

int main(void) {
    @autoreleasepool {
        enum { kExponents = 63 + 8, kMantissas = 16, kCount = kExponents * kMantissas * 2 };
        static float values[kCount];
        const uint32_t mantissas[kMantissas] = {0, 1, 0x7fffff, 0x7ffffe, 0x400000, 0x3fffff, 0x555555, 0x2aaaaa,
                                               0x100, 0xff, 0x7fff00, 0x7f8000, 0x123456, 0x654321, 0x80, 0x7fff7f};
        for (int k = 0; k < kCount; ++k) {
            const uint32_t bits = (uint32_t)(127 - 8 + k / 32) << 23 | mantissas[k % 16] | (k & 16 ? 1u << 31 : 0);
            memcpy(values + k, &bits, 4);
        }
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:kSource options:nil error:&error];
        id<MTLComputePipelineState> pipeline = library ? [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"convert"] error:&error] : nil;
        if (!pipeline) return printf("%s\n", error.localizedDescription.UTF8String), 1;
        id<MTLBuffer> output = [device newBufferWithLength:kCount * 24 options:0];
        id<MTLCommandBuffer> commands = [[device newCommandQueue] commandBuffer];
        id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
        [encoder setComputePipelineState:pipeline];
        [encoder setBuffer:[device newBufferWithBytes:values length:sizeof(values) options:0] offset:0 atIndex:0];
        [encoder setBuffer:output offset:0 atIndex:1];
        [encoder dispatchThreadgroups:MTLSizeMake(kCount / 32, 1, 1) threadsPerThreadgroup:MTLSizeMake(32, 1, 1)];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        if (commands.status != MTLCommandBufferStatusCompleted) return 2;
        const uint64_t *got = output.contents;
        int wrong[3] = {0};
        for (int k = 0; k < kCount; ++k) {
            const float f = values[k], h = f < 0 ? 0 : f > 60000 ? 60000 : f;
            // half keeps 11 bits, rounded to even; use what the CPU says.
            const uint64_t want[3] = {(uint64_t)__builtin_fabsf(f), (uint64_t)(int64_t)f, (uint64_t)(float)(__fp16)h};
            for (int j = 0; j < 3; ++j) if (got[k * 3 + j] != want[j] && wrong[j]++ < 6)
                printf("%s %a got=%llx want=%llx\n", j == 0 ? "ulong" : j == 1 ? "long" : "half", f, got[k * 3 + j], want[j]);
        }
        printf("%d values: ulong %d, long %d, half %d wrong\n", kCount, wrong[0], wrong[1], wrong[2]);
        return wrong[0] || wrong[1] || wrong[2];
    }
}
