// Scissor rectangles that reach past the render target, or lie outside it: the GPU driver of 21D61 takes them as they
// are (AGXMetalG16P_B0 0x2219e2e80) and the part inside the target is drawn. It checks as little of an index count past
// the end of the buffer (0x221adb868) and of bytes without a length (0x221ae55d4).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>

static NSString *const kSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "vertex float4 cover(uint i [[vertex_id]]) { return float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0, 1); }\n"
     "fragment float4 white() { return 1; }\n";

int main(void) {
    @autoreleasepool {
        enum { kSize = 8 };
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:kSource options:nil error:&error];
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [library newFunctionWithName:@"cover"];
        d.fragmentFunction = [library newFunctionWithName:@"white"];
        d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:d error:&error];
        if (!pipeline) { printf("FAIL pipeline %s\n", error.localizedDescription.UTF8String); return 1; }
        MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                     width:kSize height:kSize mipmapped:NO];
        t.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> target = [device newTextureWithDescriptor:t];
        id<MTLCommandQueue> queue = [device newCommandQueue];
        // The draws ask for more indices than the buffer has: the rest are 0, triangles without an area.
        id<MTLBuffer> indices = [device newBufferWithBytes:(uint16_t[4]){9, 0, 1, 2} length:8 options:MTLResourceStorageModeShared];
        static const struct { MTLScissorRect rect; int left, top, right, bottom; } cases[] = {
            {{0, 0, 8, 8}, 0, 0, 8, 8}, {{0, 0, 4000, 3000}, 0, 0, 8, 8}, {{3, 2, 100, 4}, 3, 2, 8, 6}, {{1, 5, 2, 4}, 1, 5, 3, 8},
            {{8, 0, 4, 8}, 0, 0, 0, 0}, {{20, 30, 5, 5}, 0, 0, 0, 0}, {{2, 2, 0, 4}, 0, 0, 0, 0}, {{2, 2, 4, 4}, 2, 2, 6, 6},
        };
        for (unsigned i = 0; i < sizeof cases / sizeof *cases; ++i) {
            id<MTLCommandBuffer> commands = [queue commandBuffer];
            MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = target;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
            id<MTLRenderCommandEncoder> render = [commands renderCommandEncoderWithDescriptor:pass];
            [render setRenderPipelineState:pipeline];
            [render setScissorRect:cases[i].rect];
            [render setVertexBytes:"" length:0 atIndex:3];
            if (i & 1) [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            else [render drawIndexedPrimitives:MTLPrimitiveTypeTriangle indexCount:9 indexType:MTLIndexTypeUInt16 indexBuffer:indices indexBufferOffset:2];
            [render endEncoding];
            [commands commit];
            [commands waitUntilCompleted];
            uint8_t pixels[kSize][kSize][4];
            [target getBytes:pixels bytesPerRow:kSize * 4 fromRegion:MTLRegionMake2D(0, 0, kSize, kSize) mipmapLevel:0];
            for (int y = 0; y < kSize; ++y) for (int x = 0; x < kSize; ++x) {
                const int inside = x >= cases[i].left && x < cases[i].right && y >= cases[i].top && y < cases[i].bottom;
                if (pixels[y][x][0] != (inside ? 255 : 0)) { printf("FAIL case %u pixel %d %d is %d\n", i, x, y, pixels[y][x][0]); return 1; }
            }
        }
        printf("PASS scissor rectangles and indices past their ends\n");
    }
    return 0;
}
