// A vertex function compiled from source reads [[vertex_id]], [[instance_id]]
// and [[base_instance]]. Metal's IDs include the draw's vertex start (or base
// vertex for indexed draws) and base instance. Each instance covers one
// pixel of a 4x1 target and writes (vertex id of its first vertex, instance
// id, base instance) with flat interpolation.
#import <Metal/Metal.h>
#include <stdio.h>

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
            "struct V { float4 pos [[position]]; float4 color [[flat]]; };\n"
            "vertex V vs(uint vid [[vertex_id]], uint iid [[instance_id]], uint bi [[base_instance]]) {\n"
            "  uint corner = vid % 3; float cx = -0.75 + 0.5 * float(iid - 5);\n"
            "  V v; v.pos = float4(corner == 2 ? cx : cx + (corner == 0 ? -0.2 : 0.2), corner == 2 ? 3.0 : -1.0, 0, 1);\n"
            "  v.color = float4(float(vid) / 255.0, float(iid) / 255.0, float(bi) / 255.0, 1); return v; }\n"
            "fragment float4 fs(V in [[stage_in]]) { return in.color; }\n";
        NSError *error = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:source options:nil error:&error];
        if (!lib) { printf("library: %s\n", error.localizedDescription.UTF8String); return 1; }
        MTLRenderPipelineDescriptor *desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [lib newFunctionWithName:@"vs"];
        desc.fragmentFunction = [lib newFunctionWithName:@"fs"];
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pipeline = [dev newRenderPipelineStateWithDescriptor:desc error:&error];
        if (!pipeline) { printf("pipeline: %s\n", error.localizedDescription.UTF8String); return 2; }
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
            width:4 height:1 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget;
        td.storageMode = MTLStorageModeShared;
        id<MTLTexture> output = [dev newTextureWithDescriptor:td];
        id<MTLCommandBuffer> cmd = [[dev newCommandQueue] commandBuffer];
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = output;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
        id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:pass];
        [enc setRenderPipelineState:pipeline];
        [enc setViewport:(MTLViewport){0, 0, 4, 1, 0, 1}];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:6 vertexCount:3 instanceCount:2 baseInstance:5];
        const uint16_t indices[] = {0, 1, 2};
        id<MTLBuffer> ib = [dev newBufferWithBytes:indices length:sizeof(indices) options:MTLResourceStorageModeShared];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:3 indexType:MTLIndexTypeUInt16 indexBuffer:ib
                 indexBufferOffset:0 instanceCount:2 baseVertex:9 baseInstance:7];
        [enc endEncoding];
        [cmd commit];
        [cmd waitUntilCompleted];
        if (cmd.status != MTLCommandBufferStatusCompleted) { printf("command buffer status %ld\n", (long)cmd.status); return 3; }
        uint8_t pixels[16] = {0};
        [output getBytes:pixels bytesPerRow:16 fromRegion:MTLRegionMake2D(0, 0, 4, 1) mipmapLevel:0];
        // Flat interpolation takes the first vertex of each triangle.
        const uint8_t expected[16] = {6,5,5,255, 6,6,5,255, 9,7,7,255, 9,8,7,255};
        for (int i = 0; i < 4; ++i)
            printf("pixel %d: vertex %u instance %u base instance %u\n", i, pixels[i*4], pixels[i*4+1], pixels[i*4+2]);
        for (int i = 0; i < 16; ++i)
            if (pixels[i] != expected[i]) { printf("mismatch at byte %d: %u != %u\n", i, pixels[i], expected[i]); return 4; }
        printf("vertex and instance ids with draw bases verified\n");
    }
    return 0;
}
