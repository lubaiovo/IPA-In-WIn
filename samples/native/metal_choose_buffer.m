// A pointer or reference that is one of several buffers, picked at run time
// (`constant float4 &c = x ? first : second`): by a select, by the branches of
// an if, at a computed offset, and in a loop.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>

static NSString *const kSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct Stop { float4 color; float at; uchar tag; };\n"
     "static constant Stop &pick(constant Stop &a, constant Stop &b, constant Stop &c, uint i) {\n"
     "    if (i % 3 == 0) return a;\n"
     "    if (i % 3 == 1) return b;\n"
     "    return c;\n"
     "}\n"
     "kernel void choose(constant Stop *a [[buffer(0)]], constant Stop *b [[buffer(1)]], constant Stop *c [[buffer(2)]],\n"
     "                   device const float *d [[buffer(3)]], device const float *e [[buffer(4)]],\n"
     "                   device float4 *out [[buffer(5)]], uint i [[thread_position_in_grid]]) {\n"
     "    constant Stop &one = pick(a[0], b[0], c[0], i);\n"          // branches
     "    constant Stop *two = (i & 1) ? a + 1 : b + i / 4;\n"        // a select, a computed offset
     "    device const float *walk = i < 3 ? d : e;\n"
     "    float sum = 0;\n"
     "    for (uint k = 0; k < 4; ++k, ++walk) sum += *walk;\n"       // carried by a loop
     "    out[i] = float4(one.color.y + one.at, float(one.tag), two->color.z, sum);\n"
     "}\n";

typedef struct { float color[4]; float at; unsigned char tag, pad[11]; } Stop;

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:kSource options:nil error:&error];
        if (!library) { printf("FAIL library %s\n", error.localizedDescription.UTF8String); return 1; }
        id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"choose"] error:&error];
        if (!pipeline) { printf("FAIL pipeline %s\n", error.localizedDescription.UTF8String); return 1; }
        Stop stops[3][3];
        float numbers[2][4];
        for (int b = 0; b < 3; ++b)
            for (int k = 0; k < 3; ++k) {
                stops[b][k] = (Stop){{0, 10 * b + k, 100 * b + 7 * k, 0}, .5f * b, (unsigned char)(200 + 10 * b + k)};
                if (b < 2) for (int n = 0; n < 4; ++n) numbers[b][n] = 1000 * b + n * n;
            }
        const NSUInteger count = 9;
        id<MTLBuffer> out = [device newBufferWithLength:16 * count options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> commands = [[device newCommandQueue] commandBuffer];
        id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
        [encoder setComputePipelineState:pipeline];
        for (int b = 0; b < 3; ++b) [encoder setBytes:stops[b] length:sizeof stops[b] atIndex:b];
        for (int b = 0; b < 2; ++b) [encoder setBytes:numbers[b] length:sizeof numbers[b] atIndex:3 + b];
        [encoder setBuffer:out offset:0 atIndex:5];
        [encoder dispatchThreads:MTLSizeMake(count, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        const float *got = out.contents;
        for (unsigned i = 0; i < count; ++i, got += 4) {
            const Stop *one = &stops[i % 3][0], *two = i & 1 ? &stops[0][1] : &stops[1][i / 4];
            const float *walk = numbers[i < 3 ? 0 : 1];
            const float expected[4] = {one->color[1] + one->at, one->tag, two->color[2], walk[0] + walk[1] + walk[2] + walk[3]};
            for (int k = 0; k < 4; ++k)
                if (got[k] != expected[k]) {
                    printf("FAIL item %u.%d: %g, expected %g\n", i, k, got[k], expected[k]);
                    return 1;
                }
        }
        puts("PASS a run-time choice of buffers");
    }
    return 0;
}
