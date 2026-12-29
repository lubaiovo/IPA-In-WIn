// Select opposite layers and viewports, then change both arrays before commit.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>

static NSString *const source =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
     "struct V { float4 p [[position]]; uint view [[viewport_array_index]];"
     "           uint layer [[render_target_array_index]]; float4 color; };"
     "vertex V cover(uint i [[vertex_id]], uint j [[instance_id]]) {"
     "  return {float4(i==1?3:-1,i==2?3:-1,0.5,1),j,j>1?j:1u-j,float4(1,1,0,1)}; }"
     "fragment float4 paint(V in [[stage_in]]) {"
     "  if(in.view==17 && in.layer==17) return 1;"
     "  return in.color*float4(in.layer,in.view,1,1); }";

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        NSError *error = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:source options:nil error:&error];
        if (!lib) { printf("FAIL library %s\n", error.localizedDescription.UTF8String); return 1; }
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [lib newFunctionWithName:@"cover"];
        d.fragmentFunction = [lib newFunctionWithName:@"paint"];
        d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        id<MTLRenderPipelineState> pipeline = [dev newRenderPipelineStateWithDescriptor:d error:&error];
        if (!pipeline) { printf("FAIL pipeline %s\n", error.localizedDescription.UTF8String); return 1; }
        MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                    width:16 height:12 mipmapped:YES];
        t.textureType = MTLTextureType2DArray;
        t.arrayLength = 4;
        t.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> target = [dev newTextureWithDescriptor:t];
        t.pixelFormat = MTLPixelFormatDepth32Float;
        t.storageMode = MTLStorageModePrivate;
        id<MTLTexture> depth = [dev newTextureWithDescriptor:t];
        MTLDepthStencilDescriptor *z = [MTLDepthStencilDescriptor new];
        z.depthWriteEnabled = YES;
        z.depthCompareFunction = MTLCompareFunctionLess;
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].level = 1;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0,0,1,1);
        pass.renderTargetArrayLength = 4;
        [[cb renderCommandEncoderWithDescriptor:pass] endEncoding];
        pass.colorAttachments[0].slice = 1;
        pass.renderTargetArrayLength = 2;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0,0,0,1);
        pass.depthAttachment.texture = depth;
        pass.depthAttachment.level = 1;
        pass.depthAttachment.slice = 1;
        pass.depthAttachment.loadAction = MTLLoadActionClear;
        pass.depthAttachment.clearDepth = 1;
        id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
        [enc setRenderPipelineState:pipeline];
        [enc setDepthStencilState:[dev newDepthStencilStateWithDescriptor:z]];
        MTLViewport v[] = {{0,0,4,6,0,1},{4,0,4,6,0,1}};
        MTLScissorRect r[] = {{1,1,7,3},{0,2,7,4}};
        [enc setViewports:v count:2];
        [enc setScissorRects:r count:2];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:2];
        [enc setViewport:(MTLViewport){0,0,8,6,0,1}];
        [enc setScissorRect:(MTLScissorRect){6,0,2,1}];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        // MSL 5.10 permits clamping to the last viewport. Layer 17 maps to
        // zero. The previous draw wrote the same depth on a different layer.
        MTLViewport many[16];
        for (int i = 0; i < 16; ++i) many[i] = (MTLViewport){i == 15 ? 6 : 0,0,2,1,0,1};
        [enc setViewports:many count:16];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3 instanceCount:1 baseInstance:17];
        [enc endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        for (int layer = 0; layer < 4; ++layer) {
            uint32_t pixels[6][8] = {0};
            [target getBytes:pixels bytesPerRow:32 bytesPerImage:sizeof pixels fromRegion:MTLRegionMake2D(0,0,8,6)
                  mipmapLevel:1 slice:layer];
            for (int y = 0; y < 6; ++y) for (int x = 0; x < 8; ++x) {
                uint32_t expected = 0xff000000;
                if (layer == 0 || layer == 3) expected |= 0xff0000;
                if (layer == 1 && x >= 4 && x < 7 && y >= 2) expected |= 0xff00;
                if (layer == 1 && x >= 6 && y == 0) expected = 0xffffffff;
                if (layer == 2 && ((x >= 1 && x < 4 && y >= 1 && y < 4) || (x >= 6 && y == 0))) expected |= 0xff;
                if (pixels[y][x] != expected) {
                    printf("FAIL layer %d (%d,%d) %08x expected %08x\n", layer,x,y,pixels[y][x],expected);
                    return 1;
                }
            }
        }
        printf("PASS viewports, scissors and layers: 192 RGBA pixels\n");
    }
    return 0;
}
