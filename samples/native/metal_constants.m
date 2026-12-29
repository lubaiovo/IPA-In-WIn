#import <Metal/Metal.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>

// Exercise precompiled AIR, including specialization cache keys, via the
// guest's public Metal API. A second bound buffer catches stale slot reuse.
int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLLibrary> library = [device newDefaultLibrary];
        id<MTLCommandQueue> queue = [device newCommandQueue];
        if (!library || !queue) return 1;
        const int32_t cases[] = {-1, 0, 1, -128, 255, 256, 42, -1};
        for (unsigned n = 0; n < sizeof(cases)/sizeof(*cases); ++n) {
            int32_t x = cases[n], index = (n & 1) ? 6 : 2;
            MTLFunctionConstantValues *values = [MTLFunctionConstantValues new];
            [values setConstantValue:&x type:MTLDataTypeInt atIndex:0];
            [values setConstantValue:&index type:MTLDataTypeInt atIndex:1];
            NSError *error = nil;
            id<MTLFunction> function = [library newFunctionWithName:@"choose" constantValues:values error:&error];
            if (!function) { printf("function %s\n",error.localizedDescription.UTF8String); return 2; }
            id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithFunction:function error:&error];
            if (!pipeline) { printf("pipeline %s\n",error.localizedDescription.UTF8String); return 3; }
            id<MTLBuffer> output = [device newBufferWithLength:16 options:MTLResourceStorageModeShared];
            id<MTLBuffer> guard = [device newBufferWithLength:16 options:MTLResourceStorageModeShared];
            memset(output.contents,0xa5,16);
            memset(guard.contents,0x5a,16);
            id<MTLCommandBuffer> command = [queue commandBuffer];
            id<MTLComputeCommandEncoder> encoder = [command computeCommandEncoder];
            [encoder setComputePipelineState:pipeline];
            [encoder setBuffer:output offset:0 atIndex:index+1];
            [encoder setBuffer:guard offset:0 atIndex:index == 6 ? 3 : 7];
            [encoder dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
            [encoder endEncoding];
            [command commit];
            [command waitUntilCompleted];
            if (command.status != MTLCommandBufferStatusCompleted) return 4;
            int8_t low = (int8_t)x;
            uint32_t expected[4] = {low == -1 ? 31 : low == 0 ? 47 : low == -128 ? 59 : 17,
                                    x == -1 ? 83 : x == 1 ? 97 : x == 0 ? 103 : 71};
            float f[2] = {low < 0 ? 1.0f : 0.0f, (float)low};
            memcpy(expected + 2, f, sizeof(f));
            const uint32_t *actual = output.contents, *sentinel = guard.contents;
            for (unsigned k = 0; k < 4; ++k) {
                if (sentinel[k] != 0x5a5a5a5a || actual[k] != expected[k]) {
                    printf("x %d slot %d word %u = %08x expected %08x guard %08x\n",
                           x,index+1,k,actual[k],expected[k],sentinel[k]);
                    return 5;
                }
            }
        }
        puts("AIR switch i8/i64, PHIs, conversions, 32 output and 32 guard words verified");
        return 0;
    }
}
