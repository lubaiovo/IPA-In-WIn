// MTLRenderPass.h: renderTargetWidth/Height constrain the pass. An
// attachment-free pass uses defaultRasterSampleCount. Verify actual shader
// writes, including untouched words outside the pass and at the scissor.
// "wide" asks for more than the attachment has, which draws all of it.
#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
            "vertex float4 vs(uint i [[vertex_id]]) {"
            " return float4(i==1 ? 3.0f : -1.0f, i==2 ? 3.0f : -1.0f, 0, 1); }\n"
            "fragment void writeCell(float4 p [[position]], device uint *out [[buffer(0)]]) {"
            " uint i=uint(p.y)*8+uint(p.x); out[i]=100+i; }\n";
        NSError *error = nil;
        id<MTLLibrary> lib = [device newLibraryWithSource:source options:nil error:&error];
        if (!lib) { printf("library %s\n", error.localizedDescription.UTF8String); return 1; }
        MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
        pd.vertexFunction = [lib newFunctionWithName:@"vs"];
        pd.fragmentFunction = [lib newFunctionWithName:@"writeCell"];
        id<MTLBuffer> cells = [device newBufferWithLength:64*4 options:MTLResourceStorageModeShared];
        unsigned args[] = {3,1,0,0};
        id<MTLBuffer> indirect = [device newBufferWithBytes:args length:sizeof args options:MTLResourceStorageModeShared];
        if (!queue || !cells || !indirect) return 2;
        for (int mode=0; mode<4; ++mode) {
            MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.renderTargetWidth = 5;
            pass.renderTargetHeight = 3;
            pass.defaultRasterSampleCount = 1;
            if (mode>=2) {
                pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
                MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:
                    MTLPixelFormatRGBA8Unorm width:8 height:8 mipmapped:NO];
                td.usage = MTLTextureUsageRenderTarget;
                pass.colorAttachments[0].texture = [device newTextureWithDescriptor:td];
                if (!pass.colorAttachments[0].texture) return 3;
            }
            if (argc>1 && !strcmp(argv[1],"empty")) pass.renderTargetHeight = 0;
            if (argc>1 && !strcmp(argv[1],"samples")) pass.defaultRasterSampleCount = 4;
            const int wide = argc>1 && !strcmp(argv[1],"wide") && mode==2;
            if (wide) pass.renderTargetWidth = 9;
            id<MTLRenderPipelineState> state = [device newRenderPipelineStateWithDescriptor:pd error:&error];
            if (!state) { printf("pipeline %s\n", error.localizedDescription.UTF8String); return 4; }
            memset(cells.contents, 0xff, cells.length);
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:pass];
            [enc setRenderPipelineState:state];
            [enc setFragmentBuffer:cells offset:0 atIndex:0];
            if (mode & 1) {
                [enc setViewport:(MTLViewport){0,0,8,8,0,1}];
                [enc setScissorRect:(MTLScissorRect){1,1,3,2}];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle indirectBuffer:indirect indirectBufferOffset:0];
            } else {
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            }
            [enc endEncoding];
            [cb commit];
            [cb waitUntilCompleted];
            if (cb.status != MTLCommandBufferStatusCompleted) return 5;
            const uint32_t *out = cells.contents;
            for (unsigned i=0; i<64; ++i) {
                unsigned x=i%8, y=i/8;
                int inside = mode&1 ? x>=1 && x<4 && y>=1 && y<3 : x<(wide ? 8 : 5) && y<3;
                if (out[i] != (inside ? 100+i : UINT32_MAX)) {
                    printf("mode=%d i=%u value=%u\n",mode,i,out[i]);
                    return 6;
                }
            }
        }
        puts("pass sizes verified: 256 cells, direct and indirect, with and without attachment");
    }
    return 0;
}
