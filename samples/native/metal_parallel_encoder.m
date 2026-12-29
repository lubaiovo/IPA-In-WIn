// MTLParallelRenderCommandEncoder: three encoders of one multisample pass,
// filled by different threads and ended in the opposite order. Their draws
// overlap, so the picture tells the order they ran in, which must be the order
// the encoders were made in. The store action is set on the parallel encoder.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>

static NSString *const kSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct Box { float4 place; float4 color; };\n"
     "struct Out { float4 position [[position]]; float4 color; };\n"
     "vertex Out corner(uint i [[vertex_id]], constant Box &box [[buffer(0)]]) {\n"
     "    return {float4(i & 1 ? box.place.z : box.place.x, i & 2 ? box.place.w : box.place.y, 0, 1), box.color};\n"
     "}\n"
     "fragment float4 fill(Out in [[stage_in]], constant float &scale [[buffer(0)]]) { return in.color * scale; }\n";

typedef struct { float place[4], color[4]; } Box;
enum { S = 32 };

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:kSource options:nil error:&error];
        if (!library) { printf("FAIL library %s\n", error.localizedDescription.UTF8String); return 1; }
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [library newFunctionWithName:@"corner"];
        d.fragmentFunction = [library newFunctionWithName:@"fill"];
        d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        d.rasterSampleCount = 4;
        id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:d error:&error];
        if (!pipeline) { printf("FAIL pipeline %s\n", error.localizedDescription.UTF8String); return 1; }
        MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:S height:S mipmapped:NO];
        t.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> shown = [device newTextureWithDescriptor:t];
        t.textureType = MTLTextureType2DMultisample;
        t.sampleCount = 4;
        t.storageMode = MTLStorageModePrivate;
        id<MTLTexture> drawn = [device newTextureWithDescriptor:t];

        id<MTLCommandBuffer> commands = [[device newCommandQueue] commandBuffer];
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = drawn;
        pass.colorAttachments[0].resolveTexture = shown;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        pass.colorAttachments[0].storeAction = MTLStoreActionUnknown;
        id<MTLParallelRenderCommandEncoder> parallel = [commands parallelRenderCommandEncoderWithDescriptor:pass];
        [parallel pushDebugGroup:@"parallel"];
        id<MTLRenderCommandEncoder> encoders[3];
        for (int k = 0; k < 3; ++k) encoders[k] = [parallel renderCommandEncoder];
        // Red over the whole picture, green over its right half, blue over the
        // upper half of that; 40 draws each, so that a list has several blocks.
        static const Box boxes[3] = {{{-1, -1, 1, 1}, {1, 0, 0, 1}}, {{0, -1, 1, 1}, {0, 1, 0, 1}}, {{0, 0, 1, 1}, {0, 0, 1, 1}}};
        dispatch_group_t group = dispatch_group_create();
        dispatch_semaphore_t last = dispatch_semaphore_create(0);
        for (int k = 0; k < 3; ++k) {
            id<MTLRenderCommandEncoder> encoder = encoders[k];
            dispatch_group_async(group, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                [encoder setRenderPipelineState:pipeline];
                const float scale = 1;
                [encoder setFragmentBytes:&scale length:sizeof scale atIndex:0];
                for (int n = 0; n < 40; ++n) {
                    [encoder setVertexBytes:&boxes[k] length:sizeof boxes[k] atIndex:0];
                    [encoder drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
                }
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunguarded-availability-new" // iOS 16
                [encoder memoryBarrierWithScope:MTLBarrierScopeBuffers afterStages:MTLRenderStageVertex beforeStages:MTLRenderStageFragment];
#pragma clang diagnostic pop
                // The first encoder ends last.
                if (!k) { dispatch_semaphore_wait(last, DISPATCH_TIME_FOREVER); dispatch_semaphore_wait(last, DISPATCH_TIME_FOREVER); }
                [encoder endEncoding];
                if (k) dispatch_semaphore_signal(last);
            });
        }
        dispatch_group_wait(group, DISPATCH_TIME_FOREVER);
        [parallel setColorStoreAction:MTLStoreActionMultisampleResolve atIndex:0];
        [parallel endEncoding];
        // The command buffer goes on with its own blocks afterwards.
        MTLRenderPassDescriptor *next = [MTLRenderPassDescriptor renderPassDescriptor];
        t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:S height:S mipmapped:NO];
        t.usage = MTLTextureUsageRenderTarget;
        next.colorAttachments[0].texture = [device newTextureWithDescriptor:t];
        d.rasterSampleCount = 1;
        pipeline = [device newRenderPipelineStateWithDescriptor:d error:&error];
        id<MTLRenderCommandEncoder> after = [commands renderCommandEncoderWithDescriptor:next];
        const float half = .5f;
        [after setRenderPipelineState:pipeline];
        [after setVertexBytes:&boxes[0] length:sizeof boxes[0] atIndex:0];
        [after setFragmentBytes:&half length:sizeof half atIndex:0];
        [after drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [after endEncoding];
        [commands commit];
        [commands waitUntilCompleted];

        static const struct { int x, y; unsigned char color[4]; } spots[] = {{4, 4, {255, 0, 0, 255}}, {4, 28, {255, 0, 0, 255}},
            {28, 28, {0, 255, 0, 255}}, {28, 4, {0, 0, 255, 255}}};
        unsigned char got[4];
        for (int k = 0; k < 4; ++k) {
            [shown getBytes:got bytesPerRow:4 fromRegion:MTLRegionMake2D(spots[k].x, spots[k].y, 1, 1) mipmapLevel:0];
            if (memcmp(got, spots[k].color, 4)) {
                printf("FAIL at %d,%d: %d %d %d %d\n", spots[k].x, spots[k].y, got[0], got[1], got[2], got[3]);
                return 1;
            }
        }
        [next.colorAttachments[0].texture getBytes:got bytesPerRow:4 fromRegion:MTLRegionMake2D(9, 9, 1, 1) mipmapLevel:0];
        if (got[0] < 127 || got[0] > 128 || got[1] || got[2]) { printf("FAIL the pass after it: %d %d %d\n", got[0], got[1], got[2]); return 1; }
        puts("PASS a parallel render encoder");
    }
    return 0;
}
