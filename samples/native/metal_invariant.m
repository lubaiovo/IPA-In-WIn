// MTLCompileOptions.preserveInvariance with [[position, invariant]], which Unity 2022 asks for. A depth pass and the pass
// that shades it work the same position out in two vertex functions, and the second one draws only where the depth is
// exactly equal: one that comes out a bit apart leaves a hole.
#import <Metal/Metal.h>
#include <math.h>
#include <stdio.h>

enum { Side = 256, Triangles = 400 };

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        MTLCompileOptions *options = [MTLCompileOptions new];
        options.preserveInvariance = YES;
        options.fastMathEnabled = YES;
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\n"
            "struct M { float4x4 world, view, projection; };"
            "struct D { float4 p [[position, invariant]]; };"
            "struct V { float4 p [[position, invariant]]; float4 c; float3 n; };"
            "static float4 place(float3 a, constant M &m) {"
            "  float4 w = m.world * float4(a, 1); float4 v = m.view * w; return m.projection * v; }"
            "vertex D depth(uint i [[vertex_id]], constant packed_float3 *a [[buffer(0)]], constant M &m [[buffer(1)]]) {"
            "  return {place(float3(a[i]), m)}; }"
            "vertex V shade(uint i [[vertex_id]], constant packed_float3 *a [[buffer(0)]], constant M &m [[buffer(1)]]) {"
            "  float3 at = float3(a[i]); float4 w = m.world * float4(at, 1); V o; o.p = place(at, m);"
            // work that shares terms with the position, which a compiler free to regroup would fold together
            "  o.n = normalize((m.world * float4(at, 0)).xyz) + (m.view * w).xyz * m.projection[0][0];"
            "  o.c = float4(0, 1, 0, 1) + 0 * (m.projection * (m.view * (w + float4(o.n, 0)))); return o; }"
            "fragment float4 lit(V v [[stage_in]]) { return v.c; }" options:options error:&error];
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        d.vertexFunction = [library newFunctionWithName:@"depth"];
        id<MTLRenderPipelineState> first = library ? [device newRenderPipelineStateWithDescriptor:d error:&error] : nil;
        d.vertexFunction = [library newFunctionWithName:@"shade"];
        d.fragmentFunction = [library newFunctionWithName:@"lit"];
        id<MTLRenderPipelineState> second = library ? [device newRenderPipelineStateWithDescriptor:d error:&error] : nil;
        if (!first || !second) { printf("pipelines: %s\n", error.localizedDescription.UTF8String); return 1; }

        static float at[Triangles * 3][3];
        uint32_t seed = 7;
        for (int i = 0; i < Triangles * 3; ++i)
            for (int k = 0; k < 3; ++k) {
                seed = seed * 1103515245u + 12345u;
                at[i][k] = (float)(seed >> 16 & 0x7fff) / 32768 * 6 - 3;
            }
        const float a = 0.7f, b = 0.3f;
        const float m[3][16] = {
            {cosf(a), 0, -sinf(a), 0, 0, 1.1f, 0, 0, sinf(a), 0, cosf(a), 0, 0.013f, -0.027f, 0.31f, 1},
            {1, 0, 0, 0, 0, cosf(b), sinf(b), 0, 0, -sinf(b), cosf(b), 0, 0.11f, 0.07f, -9.3f, 1},
            {1.73f, 0, 0, 0, 0, 1.73f, 0, 0, 0, 0, -1.0101f, -1, 0, 0, -0.10101f, 0},
        };
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:Side height:Side mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> color = [device newTextureWithDescriptor:td];
        td.pixelFormat = MTLPixelFormatDepth32Float;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> depth = [device newTextureWithDescriptor:td];
        MTLDepthStencilDescriptor *s = [MTLDepthStencilDescriptor new];
        s.depthCompareFunction = MTLCompareFunctionLess;
        s.depthWriteEnabled = YES;
        id<MTLDepthStencilState> write = [device newDepthStencilStateWithDescriptor:s];
        s.depthCompareFunction = MTLCompareFunctionEqual;
        s.depthWriteEnabled = NO;
        id<MTLDepthStencilState> equal = [device newDepthStencilStateWithDescriptor:s];
        s.depthCompareFunction = MTLCompareFunctionLessEqual;
        id<MTLDepthStencilState> covered = [device newDepthStencilStateWithDescriptor:s];
        long count[2];
        for (int turn = 0; turn < 2; ++turn) { // the equal pass, then how many pixels there are to cover
            MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = color;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            pass.depthAttachment.texture = depth;
            pass.depthAttachment.loadAction = MTLLoadActionClear;
            pass.depthAttachment.clearDepth = 1;
            id<MTLCommandBuffer> buffer = [queue commandBuffer];
            id<MTLRenderCommandEncoder> e = [buffer renderCommandEncoderWithDescriptor:pass];
            [e setVertexBytes:m length:sizeof m atIndex:1];
            id<MTLBuffer> points = [device newBufferWithBytes:at length:sizeof at options:0];
            [e setVertexBuffer:points offset:0 atIndex:0];
            if (!turn) {
                [e setRenderPipelineState:first];
                [e setDepthStencilState:write];
                [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:Triangles * 3];
            }
            [e setRenderPipelineState:second];
            [e setDepthStencilState:turn ? covered : equal];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:Triangles * 3];
            [e endEncoding];
            [buffer commit];
            [buffer waitUntilCompleted];
            static uint8_t pixels[Side][Side][4];
            [color getBytes:pixels bytesPerRow:Side * 4 fromRegion:MTLRegionMake2D(0, 0, Side, Side) mipmapLevel:0];
            count[turn] = 0;
            for (int y = 0; y < Side; ++y) for (int x = 0; x < Side; ++x) count[turn] += pixels[y][x][1] == 255;
        }
        printf("equal depth %ld of %ld pixels\n", count[0], count[1]);
        if (count[1] < Side * Side / 4 || count[0] != count[1]) return 2;
        puts("an invariant position is the same in two vertex functions verified");
    }
    return 0;
}
