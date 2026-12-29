// Shaders that declare buffers nobody binds, or that are bound behind their end. The GPU driver of 21D61 takes both
// (AGXMetalG16P_B0 0x221ad718c: address 0 and length 0), and the command buffer goes on.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <stdio.h>

static NSString *const kSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct In { float2 at [[attribute(0)]]; float4 color [[attribute(1)]]; };\n"
     "struct V { float4 position [[position]]; float4 color; };\n"
     "vertex V vertices(In in [[stage_in]]) { return {float4(in.at, 0, 1), in.color}; }\n"
     "fragment float4 pixels(V in [[stage_in]], constant float4 &add [[buffer(0)]], device uint *seen [[buffer(1)]],"
     " constant uint &store [[buffer(2)]]) { if (store) seen[0] = 1; return in.color + add + float4(0, 1, 0, 1); }\n"
     "kernel void sums(device uint *out [[buffer(0)]], device const uint *in [[buffer(1)]], device uint *more [[buffer(2)]],"
     " uint i [[thread_position_in_grid]]) { more[i] = 7; out[i] = in[i] + 5; }\n"
     "struct Wide { float4 a[4]; };\n"
     "kernel void wide(device float4 *out [[buffer(0)]], constant Wide &in [[buffer(1)]], device Wide &also [[buffer(2)]]) {"
     " out[0] = in.a[0] + also.a[0]; }\n";

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:kSource options:nil error:&error];
        if (!library) { printf("FAIL library %s\n", error.localizedDescription.UTF8String); return 1; }
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [library newFunctionWithName:@"vertices"];
        d.fragmentFunction = [library newFunctionWithName:@"pixels"];
        d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        MTLVertexDescriptor *layout = [MTLVertexDescriptor vertexDescriptor];
        layout.attributes[0].format = MTLVertexFormatFloat2; layout.attributes[0].bufferIndex = 10;
        layout.attributes[1].format = MTLVertexFormatFloat4; layout.attributes[1].bufferIndex = 11;
        layout.layouts[10].stride = 8; layout.layouts[11].stride = 16;
        d.vertexDescriptor = layout;
        id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:d error:&error];
        id<MTLComputePipelineState> sums = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"sums"] error:&error];
        if (!pipeline || !sums) { printf("FAIL pipeline %s\n", error.localizedDescription.UTF8String); return 1; }
        MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:4 height:4 mipmapped:NO];
        t.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> target = [device newTextureWithDescriptor:t];
        id<MTLCommandQueue> queue = [device newCommandQueue];
        const float corners[] = {-1, -1, 3, -1, -1, 3};
        id<MTLBuffer> vertices = [device newBufferWithBytes:corners length:sizeof corners options:MTLResourceStorageModeShared];
        id<MTLBuffer> small = [device newBufferWithLength:16 options:MTLResourceStorageModeShared];
        // One buffer for everything: 16 bytes to add, a word the pixels write, the word that says so, corners and colours.
        struct { float add[4]; uint32_t seen, store, rest[2]; float corners[6], pad[2], colors[3][4]; } all = {
            {0, 0, 0, 0}, 0, 1, {0, 0}, {-1, -1, 3, -1, -1, 3}, {0, 0}, {{0, 0, 0, 0}, {0, 0, 0, 0}, {0, 0, 0, 0}}};
        id<MTLBuffer> one = [device newBufferWithBytes:&all length:sizeof all options:MTLResourceStorageModeShared];
        for (int kind = 0; kind < 4; ++kind) { // nothing bound; bound behind the end; a viewport without numbers; one buffer
            id<MTLCommandBuffer> commands = [queue commandBuffer];
            MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = target;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 1, 1);
            id<MTLRenderCommandEncoder> render = [commands renderCommandEncoderWithDescriptor:pass];
            [render setRenderPipelineState:pipeline];
            [render setVertexBuffer:vertices offset:0 atIndex:10];
            if (kind == 1) {
                [render setVertexBuffer:small offset:1 << 20 atIndex:11];
                for (int i = 0; i < 3; ++i) [render setFragmentBuffer:small offset:1 << 20 atIndex:i];
            }
            if (kind == 3) {
                [render setVertexBuffer:one offset:32 atIndex:10];
                [render setVertexBuffer:one offset:64 atIndex:11];
                [render setFragmentBuffer:one offset:0 atIndex:0];
                [render setFragmentBuffer:one offset:16 atIndex:1];
                [render setFragmentBuffer:one offset:20 atIndex:2];
            }
            if (kind == 2) [render setViewport:(MTLViewport){0, 0, NAN, NAN, 0, 1}];
            [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [render endEncoding];
            [commands commit];
            [commands waitUntilCompleted];
            uint8_t pixels[4][4][4];
            [target getBytes:pixels bytesPerRow:16 fromRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0];
            const uint8_t *p = pixels[2][1], green = kind == 2 ? 0 : 255;
            if (p[0] || p[1] != green || p[2] != 255 - green) { printf("FAIL kind %d draws %d %d %d\n", kind, p[0], p[1], p[2]); return 1; }
        }
        if (((uint32_t *)one.contents)[4] != 1) { printf("FAIL one buffer: %u\n", ((uint32_t *)one.contents)[4]); return 1; }
        for (int kind = 0; kind < 2; ++kind) {
            id<MTLBuffer> out = [device newBufferWithLength:16 options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> commands = [queue commandBuffer];
            id<MTLComputeCommandEncoder> compute = [commands computeCommandEncoder];
            [compute setComputePipelineState:sums];
            [compute setBuffer:out offset:0 atIndex:0];
            if (kind) { [compute setBuffer:small offset:1 << 20 atIndex:1]; [compute setBuffer:small offset:1 << 21 atIndex:2]; }
            [compute dispatchThreads:MTLSizeMake(4, 1, 1) threadsPerThreadgroup:MTLSizeMake(4, 1, 1)];
            [compute endEncoding];
            [commands commit];
            [commands waitUntilCompleted];
            const uint32_t *values = out.contents;
            for (int i = 0; i < 4; ++i) if (values[i] != 5) { printf("FAIL kind %d sum %d is %u\n", kind, i, values[i]); return 1; }
        }
        // A structure that reaches past the end of its buffer has the members that are there.
        id<MTLComputePipelineState> wide = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"wide"] error:&error];
        if (!wide) { printf("FAIL pipeline %s\n", error.localizedDescription.UTF8String); return 1; }
        const float four[] = {1, 2, 3, 4};
        id<MTLBuffer> out = [device newBufferWithLength:16 options:MTLResourceStorageModeShared];
        id<MTLBuffer> also = [device newBufferWithBytes:four length:16 options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        id<MTLComputeCommandEncoder> compute = [commands computeCommandEncoder];
        [compute setComputePipelineState:wide];
        [compute setBuffer:out offset:0 atIndex:0];
        [compute setBytes:four length:16 atIndex:1];
        [compute setBuffer:also offset:0 atIndex:2];
        [compute dispatchThreads:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
        [compute endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        const float *sum = out.contents;
        for (int i = 0; i < 4; ++i) if (sum[i] != 2 * four[i]) { printf("FAIL short structure %d is %g\n", i, sum[i]); return 1; }
        printf("PASS draws and dispatches without their buffers\n");
    }
    return 0;
}
