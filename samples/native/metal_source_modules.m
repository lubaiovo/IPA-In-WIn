// Metal source compiled at run time, in every language version and with and
// without fast math. The device's compiler has metal_stdlib prebuilt as clang
// modules and uses them only when it is given a folder for modules; the
// regression reads in the kernel trace which files it opened.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <time.h>
#pragma clang diagnostic ignored "-Wunguarded-availability-new" // Metal 2.4 and later
#pragma clang diagnostic ignored "-Wdeprecated-declarations"    // fastMathEnabled

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        static const MTLLanguageVersion versions[] = {MTLLanguageVersion2_0, MTLLanguageVersion2_1, MTLLanguageVersion2_2, MTLLanguageVersion2_3,
                                                      MTLLanguageVersion2_4, MTLLanguageVersion3_0};
        // The second time round every module is there: built into the system or by the first.
        for (unsigned n = 0; n < 4 * sizeof versions / sizeof *versions; ++n) {
            const unsigned i = n / 2 % (sizeof versions / sizeof *versions);
            const int fast = n % 2;
            MTLCompileOptions *options = [MTLCompileOptions new];
            options.languageVersion = versions[i];
            options.fastMathEnabled = fast;
            NSString *source = [NSString stringWithFormat:@"#include <metal_stdlib>\nusing namespace metal;\n"
                "kernel void work(device float *v [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
                "    v[i] = sqrt(float(i * i)) + clamp(float(__METAL_VERSION__), 0.f, 1.f) * %u.f; }\n", n];
            NSError *error = nil;
            const double from = now();
            id<MTLLibrary> library = [device newLibraryWithSource:source options:options error:&error];
            const double took = now() - from;
            if (!library) { printf("FAIL version %#lx: %s\n", (unsigned long)versions[i], error.description.UTF8String); return 1; }
            id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"work"] error:&error];
            id<MTLBuffer> values = [device newBufferWithLength:64 options:0];
            id<MTLCommandBuffer> commands = [queue commandBuffer];
            id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
            [encoder setComputePipelineState:pipeline];
            [encoder setBuffer:values offset:0 atIndex:0];
            [encoder dispatchThreads:MTLSizeMake(16, 1, 1) threadsPerThreadgroup:MTLSizeMake(16, 1, 1)];
            [encoder endEncoding];
            [commands commit];
            [commands waitUntilCompleted];
            for (int k = 0; k < 16; ++k)
                if (((float *)values.contents)[k] != k + (int)n) { printf("FAIL version %#lx value %d\n", (unsigned long)versions[i], k); return 1; }
            printf("RESULT %u version %#lx fast math %d: compiled in %.0f ms\n", n, (unsigned long)versions[i], fast, took);
        }
        puts("PASS Metal source in every version");
    }
}
