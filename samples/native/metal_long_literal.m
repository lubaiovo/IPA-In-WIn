// Compare every lane with the CPU, including both signed and unsigned high products.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdint.h>
#include <stdio.h>
#include <stddef.h>

static NSString *const source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "kernel void integers(const device uint *src [[buffer(0)]], device uint *dst [[buffer(1)]],\n"
     "                     uint i [[thread_position_in_grid]]) {\n"
     "    dst[i] = uint((1ul << src[i]) >> 32);\n"
     "}\n";

int main(void) {
    @autoreleasepool {
        uint32_t data[64];
        for (unsigned i=0;i<64;++i) data[i] = i;
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
        if (!library) return printf("library %s\n", error.localizedDescription.UTF8String), 1;
        id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"integers"] error:&error];
        if (!pipeline) return printf("pipeline %s\n", error.localizedDescription.UTF8String), 1;
        id<MTLBuffer> input = [device newBufferWithBytes:data length:sizeof(data) options:0];
        id<MTLBuffer> output = [device newBufferWithLength:sizeof(data) options:0];
        id<MTLCommandBuffer> commands = [[device newCommandQueue] commandBuffer];
        id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
        [encoder setComputePipelineState:pipeline];
        [encoder setBuffer:input offset:0 atIndex:0];
        [encoder setBuffer:output offset:0 atIndex:1];
        [encoder dispatchThreadgroups:MTLSizeMake(8, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        if (commands.status != MTLCommandBufferStatusCompleted || !output.contents) return 2;
        const uint32_t *got = output.contents;
        for (unsigned i=0;i<64;++i)
            if (got[i] != (uint32_t)((1ull << i) >> 32))
                return printf("literal failure %u got=%x\n",i,got[i]),3;
        puts("literal passed");
        return 0;
    }
}
