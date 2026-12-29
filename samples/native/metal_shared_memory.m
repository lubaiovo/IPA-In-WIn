// Large MTLStorageModeShared buffers, which the host keeps in memory that the
// guest and the GPU address at the same time: what the CPU writes the GPU
// copies, and the other way round. The regression measures the computer's
// commit charge around this program: nothing of the memory may stay behind.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>

enum { COUNT = 4, WORDS = 16 << 20 }; // 64 MiB each

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLBuffer> buffers[COUNT];
        for (int i = 0; i < COUNT; ++i) {
            buffers[i] = [device newBufferWithLength:WORDS * sizeof(uint32_t) options:MTLResourceStorageModeShared];
            if (!buffers[i]) { printf("no buffer %d\n", i); return 1; }
        }
        uint32_t *first = buffers[0].contents;
        for (uint32_t k = 0; k < WORDS; ++k) first[k] = k * 2654435761u;
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
        for (int i = 1; i < COUNT; ++i)
            [blit copyFromBuffer:buffers[i - 1] sourceOffset:0 toBuffer:buffers[i] destinationOffset:0 size:WORDS * sizeof(uint32_t)];
        [blit endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        if (commands.error) { printf("error %s\n", commands.error.description.UTF8String); return 1; }
        const int wrong = memcmp(first, buffers[COUNT - 1].contents, WORDS * sizeof(uint32_t)) != 0;
        printf("%d buffers of 64 MiB, last %s\n", COUNT, wrong ? "WRONG" : "the same as the first");
        if (wrong) return 1;
        puts("PASS shared memory");
    }
    return 0;
}
