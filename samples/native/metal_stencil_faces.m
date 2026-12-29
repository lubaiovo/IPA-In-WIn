// Stencil references and masks of their own for front and for back faces, as shadow volumes and outlines use them.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>

static NSString *const kSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     // Six vertices: a front face over the left half, a back face over the right half (clockwise is the front).
     "vertex float4 halves(uint i [[vertex_id]]) {\n"
     "    const float2 at[] = {{-1, -1}, {-1, 7}, {0, -1}, {0, -1}, {1, -1}, {0, 7}};\n"
     "    return float4(at[i], 0.5, 1);\n"
     "}\n";

int main(void) {
    @autoreleasepool {
        enum { kSize = 16 };
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:kSource options:nil error:&error];
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [library newFunctionWithName:@"halves"];
        d.stencilAttachmentPixelFormat = MTLPixelFormatStencil8;
        id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:d error:&error];
        if (!pipeline) { printf("FAIL pipeline %s\n", error.localizedDescription.UTF8String); return 1; }
        MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatStencil8
                                                                                     width:kSize height:kSize mipmapped:NO];
        t.usage = MTLTextureUsageRenderTarget;
        t.storageMode = MTLStorageModePrivate;
        id<MTLTexture> target = [device newTextureWithDescriptor:t];
        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLBuffer> bytes = [device newBufferWithLength:kSize * kSize options:MTLResourceStorageModeShared];
        // The target starts as 0x33. References 0x5a and 0xa6.
        static const struct { uint8_t frontRead, backRead, frontWrite, backWrite; MTLCompareFunction compare; uint8_t front, back; } cases[] = {
            {0xff, 0xff, 0xff, 0xff, MTLCompareFunctionAlways, 0x5a, 0xa6},
            {0xff, 0xff, 0x0f, 0xf0, MTLCompareFunctionAlways, 0x3a, 0xa3},
            {0x00, 0xff, 0xff, 0xff, MTLCompareFunctionEqual, 0x5a, 0x33}, // equal only under the empty mask
            {0xff, 0x00, 0xff, 0x0f, MTLCompareFunctionEqual, 0x33, 0x36},
        };
        for (unsigned i = 0; i < sizeof cases / sizeof *cases; ++i) for (int twice = 0; twice < 2; ++twice) {
            MTLDepthStencilDescriptor *s = [MTLDepthStencilDescriptor new];
            MTLStencilDescriptor *front = [MTLStencilDescriptor new], *back = [MTLStencilDescriptor new];
            front.stencilCompareFunction = back.stencilCompareFunction = cases[i].compare;
            front.depthStencilPassOperation = back.depthStencilPassOperation = MTLStencilOperationReplace;
            front.readMask = cases[i].frontRead; front.writeMask = cases[i].frontWrite;
            back.readMask = cases[i].backRead; back.writeMask = cases[i].backWrite;
            s.frontFaceStencil = front; s.backFaceStencil = back;
            id<MTLCommandBuffer> commands = [queue commandBuffer];
            MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.stencilAttachment.texture = target;
            pass.stencilAttachment.loadAction = MTLLoadActionClear;
            pass.stencilAttachment.storeAction = MTLStoreActionStore;
            pass.stencilAttachment.clearStencil = 0x33;
            id<MTLRenderCommandEncoder> render = [commands renderCommandEncoderWithDescriptor:pass];
            [render setRenderPipelineState:pipeline];
            [render setDepthStencilState:[device newDepthStencilStateWithDescriptor:s]];
            [render setStencilFrontReferenceValue:0x5a backReferenceValue:0xa6];
            [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6];
            [render endEncoding];
            id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
            [blit copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                       sourceSize:MTLSizeMake(kSize, kSize, 1) toBuffer:bytes destinationOffset:0
           destinationBytesPerRow:kSize destinationBytesPerImage:kSize * kSize];
            [blit endEncoding];
            [commands commit];
            [commands waitUntilCompleted];
            // Low in the target, where both triangles are nearly as wide as their half.
            const uint8_t *row = (const uint8_t *)bytes.contents + (kSize - 1) * kSize;
            if (row[2] != cases[i].front || row[kSize / 2 + 2] != cases[i].back) {
                printf("FAIL case %u front %#x back %#x\n", i, row[2], row[kSize / 2 + 2]);
                return 1;
            }
        }
        printf("PASS stencil references and masks for each face\n");
    }
    return 0;
}
