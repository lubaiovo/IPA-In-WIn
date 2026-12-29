// A client may keep far more MTLCommandQueues than the host's driver makes: a
// feed of videos leaves one for each player it opened. All of them must work,
// in any order, and wait for each other's events, also for work committed later.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>

enum { kQueues = 100, kBytes = 4096 };

static int fail(const char *what, int at) {
    printf("metal many queues FAILED: %s at %d\n", what, at);
    fflush(stdout);
    return 1;
}

static int round_of(id<MTLDevice> device, int round) {
    NSMutableArray<id<MTLCommandQueue>> *queues = [NSMutableArray new];
    NSMutableArray<id<MTLBuffer>> *buffers = [NSMutableArray new];
    for (int i = 0; i < kQueues; ++i) {
        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLBuffer> buffer = [device newBufferWithLength:kBytes options:MTLResourceStorageModeShared];
        if (!queue || !buffer) return fail("creation", i);
        [queues addObject:queue];
        [buffers addObject:buffer];
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
        [blit fillBuffer:buffer range:NSMakeRange(0, kBytes) value:(uint8_t)(i + round)];
        [blit endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        if (commands.status != MTLCommandBufferStatusCompleted) return fail("first command buffer", i);
    }
    for (int i = 0; i < kQueues; ++i) {
        const uint8_t *bytes = buffers[i].contents;
        if (bytes[0] != (uint8_t)(i + round) || bytes[kBytes - 1] != (uint8_t)(i + round)) return fail("first contents", i);
    }
    // Queue i copies what queue i + 1 copied, and is committed before it: every
    // wait is for later work, most likely of a queue that shares a host queue.
    id<MTLSharedEvent> event = [device newSharedEvent];
    id<MTLCommandBuffer> first = nil;
    for (int i = 0; i < kQueues; ++i) {
        id<MTLCommandBuffer> commands = [queues[i] commandBuffer];
        if (i + 1 < kQueues) [commands encodeWaitForEvent:event value:(uint64_t)(kQueues - i - 1)];
        id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
        if (i + 1 < kQueues) [blit copyFromBuffer:buffers[i + 1] sourceOffset:0 toBuffer:buffers[i] destinationOffset:0 size:kBytes];
        else [blit fillBuffer:buffers[i] range:NSMakeRange(0, kBytes) value:0xa5];
        [blit endEncoding];
        [commands encodeSignalEvent:event value:(uint64_t)(kQueues - i)];
        [commands commit];
        if (!i) first = commands;
    }
    [first waitUntilCompleted];
    for (int i = 0; i < kQueues; ++i) {
        const uint8_t *bytes = buffers[i].contents;
        if (bytes[0] != 0xa5 || bytes[kBytes - 1] != 0xa5) return fail("chained contents", i);
    }
    return 0;
}

// A feed makes a queue for each player and lets go of it: the work of a queue that is gone still completes.
static int short_lived(id<MTLDevice> device) {
    id<MTLBuffer> buffer = [device newBufferWithLength:300 * 256 options:MTLResourceStorageModeShared];
    const CFAbsoluteTime start = CFAbsoluteTimeGetCurrent();
    id<MTLCommandBuffer> last = nil;
    for (int i = 0; i < 300; ++i) @autoreleasepool {
        id<MTLCommandBuffer> commands = [[device newCommandQueue] commandBuffer];
        id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
        [blit fillBuffer:buffer range:NSMakeRange(i * 256, 256) value:(uint8_t)(i % 251 + 1)];
        [blit endEncoding];
        [commands commit];
        [last waitUntilCompleted];
        last = commands;
    }
    [last waitUntilCompleted];
    const uint8_t *bytes = buffer.contents;
    for (int i = 0; i < 300 * 256; ++i) if (bytes[i] != i / 256 % 251 + 1) return fail("short-lived queue", i / 256);
    printf("300 short-lived queues: %.0f ms\n", (CFAbsoluteTimeGetCurrent() - start) * 1000);
    return 0;
}

// Queues that write different parts of one buffer at the same time, without waiting for each other: every part stays.
static int side_by_side(id<MTLDevice> device) {
    enum { kWriters = 4, kCount = 1 << 18, kRounds = 20 };
    NSError *error = nil;
    id<MTLLibrary> library = [device newLibraryWithSource:
        @"#include <metal_stdlib>\nusing namespace metal;\n"
         "kernel void part(device uint *out [[buffer(0)]], constant uint &value [[buffer(1)]], uint at [[thread_position_in_grid]]) {\n"
         "  out[at * 4 + (value & 3)] = value; }\n" options:nil error:&error];
    id<MTLComputePipelineState> kernel = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"part"] error:&error];
    if (!kernel) return fail("kernel", 0);
    id<MTLBuffer> buffer = [device newBufferWithLength:kCount * 4 options:MTLResourceStorageModeShared];
    id<MTLCommandQueue> queues[kWriters];
    for (int i = 0; i < kWriters; ++i) queues[i] = [device newCommandQueue];
    for (int round = 1; round <= kRounds; ++round) @autoreleasepool {
        id<MTLCommandBuffer> commands[kWriters];
        for (int i = 0; i < kWriters; ++i) {
            const uint32_t value = (uint32_t)(round * 4 + i);
            commands[i] = [queues[i] commandBuffer];
            id<MTLComputeCommandEncoder> encoder = [commands[i] computeCommandEncoder];
            [encoder setComputePipelineState:kernel];
            [encoder setBuffer:buffer offset:0 atIndex:0];
            [encoder setBytes:&value length:sizeof value atIndex:1];
            [encoder dispatchThreads:MTLSizeMake(kCount / 4, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
            [encoder endEncoding];
        }
        for (int i = 0; i < kWriters; ++i) [commands[i] commit];
        for (int i = 0; i < kWriters; ++i) [commands[i] waitUntilCompleted];
        const uint32_t *words = buffer.contents;
        for (int i = 0; i < kCount; ++i) if (words[i] != (uint32_t)(round * 4 + i % 4)) {
            printf("round %d word %d is %u\n", round, i, words[i]);
            return fail("side by side", i % 4);
        }
    }
    return 0;
}

// One texture on several queues, as a video surface is: one queue puts the next picture in while two others still sample
// the last one, and nothing orders them. Every reader gets whole pictures, and the host may not use the texture on two of
// its queues at once (scripts/dev/d3d12_messages.py shows OBJECT_ACCESSED_WHILE_STILL_IN_USE if it does).
static int shared_texture(id<MTLDevice> device) {
    enum { kSide = 1024, kRounds = 60, kReaders = 2 };
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:kSide height:kSide mipmapped:NO];
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    d.storageMode = MTLStorageModePrivate;
    id<MTLTexture> texture = [device newTextureWithDescriptor:d];
    id<MTLCommandQueue> writer = [device newCommandQueue], readers[kReaders];
    id<MTLBuffer> copies[kReaders];
    for (int i = 0; i < kReaders; ++i) {
        readers[i] = [device newCommandQueue];
        copies[i] = [device newBufferWithLength:kSide * kSide * 4 options:MTLResourceStorageModeShared];
    }
    // Keeps the writer's command buffer busy after its pass, so that the readers' come while it runs.
    NSError *error = nil;
    id<MTLLibrary> library = [device newLibraryWithSource:
        @"#include <metal_stdlib>\nusing namespace metal;\n"
         "kernel void busy(device uint *out [[buffer(0)]], uint at [[thread_position_in_grid]]) {\n"
         "  uint x = at + out[at]; for (uint i = 0; i < 400; ++i) x = x * 1664525 + 1013904223; out[at] = x; }\n" options:nil error:&error];
    id<MTLComputePipelineState> busy = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"busy"] error:&error];
    id<MTLBuffer> numbers = [device newBufferWithLength:(4 << 18) options:MTLResourceStorageModePrivate];
    if (!busy) return fail("busy kernel", 0);
    int before = 0; // the last color that was surely there
    // Round 0 writes that color and is waited for: a reader may well come before the first writer, and nothing says what
    // is in a texture that was never written. (WARP can hand out memory that this process used before.)
    for (int round = 0; round <= kRounds; ++round) @autoreleasepool {
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(round / 255.0, 0, 0, 1);
        id<MTLCommandBuffer> write = [writer commandBuffer], read[kReaders];
        [[write renderCommandEncoderWithDescriptor:pass] endEncoding];
        id<MTLComputeCommandEncoder> encoder = [write computeCommandEncoder];
        [encoder setComputePipelineState:busy];
        [encoder setBuffer:numbers offset:0 atIndex:0];
        [encoder dispatchThreads:MTLSizeMake(1 << 18, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [encoder endEncoding];
        [write commit];
        if (!round) {
            [write waitUntilCompleted];
            continue;
        }
        for (int i = 0; i < kReaders; ++i) {
            read[i] = [readers[i] commandBuffer];
            id<MTLBlitCommandEncoder> blit = [read[i] blitCommandEncoder];
            [blit copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                       sourceSize:MTLSizeMake(kSide, kSide, 1) toBuffer:copies[i] destinationOffset:0
           destinationBytesPerRow:kSide * 4 destinationBytesPerImage:kSide * kSide * 4];
            [blit endEncoding];
            [read[i] commit];
        }
        for (int i = 0; i < kReaders; ++i) {
            [read[i] waitUntilCompleted];
            const uint8_t *bytes = copies[i].contents;
            const int value = bytes[0], last = bytes[(kSide * kSide - 1) * 4];
            if ((value != before && value != round) || last != value) {
                printf("round %d reader %d has %d and %d\n", round, i, value, last);
                return fail("shared texture", round);
            }
        }
        [write waitUntilCompleted];
        before = round;
    }
    return 0;
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) return fail("device", 0);
        // The second round takes the place of the queues that the first released.
        for (int round = 0; round < 2; ++round) @autoreleasepool {
            if (round_of(device, round)) return 1;
        }
        if (short_lived(device) || side_by_side(device) || shared_texture(device)) return 1;
        printf("metal many queues passed\n");
    }
    return 0;
}
