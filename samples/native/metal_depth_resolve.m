// MTLStoreActionMultisampleResolve of depth and stencil attachments (MTLRenderPass.h): each sample of a pixel gets a
// depth and stencil value of its own, then every filter must take the right one, into a level and slice of its own.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <stdio.h>

static NSString *const kSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct One { float depth; uint mask; };\n"
     "struct Out { float depth [[depth(any)]]; uint mask [[sample_mask]]; };\n"
     "vertex float4 cover(uint i [[vertex_id]]) { return float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0, 1); }\n"
     "fragment Out one(constant One &v [[buffer(0)]]) { return {v.depth, v.mask}; }\n"
     "kernel void collect(depth2d_array<float> depths [[texture(0)]], device float *out [[buffer(0)]], uint2 at [[thread_position_in_grid]]) {\n"
     "    out[at.y * 16 + at.x] = depths.read(at, 2, 1);\n"
     "}\n";

enum { kSize = 16 };
static const float kDepth[4] = {.5f, .25f, .75f, .625f}; // of samples 0 to 3: the least is 1, the greatest is 2
static const uint8_t kStencil[4] = {0x5a, 0x81, 0x3c, 0xff};

static id<MTLTexture> texture(id<MTLDevice> device, MTLPixelFormat format, BOOL multisample) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor new];
    d.pixelFormat = format;
    d.storageMode = MTLStorageModePrivate;
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    d.textureType = multisample ? MTLTextureType2DMultisample : MTLTextureType2DArray;
    d.sampleCount = multisample ? 4 : 1;
    d.width = d.height = multisample ? kSize : kSize * 2;
    if (!multisample) { d.mipmapLevelCount = 2; d.arrayLength = 3; }
    return [device newTextureWithDescriptor:d];
}

static id<MTLBuffer> stored(id<MTLCommandBuffer> commands, id<MTLTexture> from, NSUInteger texel, MTLBlitOption option) {
    id<MTLBuffer> bytes = [commands.device newBufferWithLength:kSize * kSize * texel options:MTLResourceStorageModeShared];
    id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
    [blit copyFromTexture:from sourceSlice:2 sourceLevel:1 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(kSize, kSize, 1)
                 toBuffer:bytes destinationOffset:0 destinationBytesPerRow:kSize * texel destinationBytesPerImage:kSize * kSize * texel options:option];
    [blit endEncoding];
    return bytes;
}

static int check(id<MTLDevice> device, id<MTLLibrary> library, MTLPixelFormat format, BOOL separate) {
    const BOOL stencil = format == MTLPixelFormatDepth32Float_Stencil8 || separate;
    NSError *error = nil;
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [library newFunctionWithName:@"cover"];
    d.fragmentFunction = [library newFunctionWithName:@"one"];
    d.depthAttachmentPixelFormat = format;
    if (stencil) d.stencilAttachmentPixelFormat = separate ? MTLPixelFormatStencil8 : format;
    d.rasterSampleCount = 4;
    id<MTLComputePipelineState> collect = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"collect"] error:&error];
    id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:d error:&error];
    if (!pipeline || !collect) { printf("FAIL pipeline %s\n", error.localizedDescription.UTF8String); return 1; }
    MTLDepthStencilDescriptor *s = [MTLDepthStencilDescriptor new];
    s.depthWriteEnabled = YES;
    if (stencil) {
        s.frontFaceStencil = [MTLStencilDescriptor new];
        s.frontFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        s.backFaceStencil = s.frontFaceStencil;
    }
    id<MTLDepthStencilState> state = [device newDepthStencilStateWithDescriptor:s];
    id<MTLTexture> drawn = texture(device, format, YES), depths = texture(device, format, NO);
    id<MTLTexture> drawnStencil = separate ? texture(device, MTLPixelFormatStencil8, YES) : drawn;
    id<MTLTexture> stencils = separate ? texture(device, MTLPixelFormatStencil8, NO) : depths;
    id<MTLCommandQueue> queue = [device newCommandQueue];
    static const int taken[3] = {0, 1, 2}; // sample 0, least, greatest
    for (int filter = 0; filter < 3; ++filter) for (int follow = 0; follow < (stencil ? 2 : 1); ++follow) {
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.depthAttachment.texture = drawn;
        pass.depthAttachment.loadAction = MTLLoadActionClear;
        pass.depthAttachment.storeAction = MTLStoreActionMultisampleResolve;
        pass.depthAttachment.resolveTexture = depths;
        pass.depthAttachment.resolveLevel = 1;
        pass.depthAttachment.resolveSlice = 2;
        pass.depthAttachment.depthResolveFilter = (MTLMultisampleDepthResolveFilter)filter;
        if (stencil) {
            pass.stencilAttachment.texture = drawnStencil;
            pass.stencilAttachment.loadAction = MTLLoadActionClear;
            pass.stencilAttachment.storeAction = MTLStoreActionMultisampleResolve;
            pass.stencilAttachment.resolveTexture = stencils;
            pass.stencilAttachment.resolveLevel = 1;
            pass.stencilAttachment.resolveSlice = 2;
            pass.stencilAttachment.stencilResolveFilter = (MTLMultisampleStencilResolveFilter)follow;
        }
        id<MTLRenderCommandEncoder> render = [commands renderCommandEncoderWithDescriptor:pass];
        [render setRenderPipelineState:pipeline];
        [render setDepthStencilState:state];
        for (uint32_t i = 0; i < 4; ++i) {
            const struct { float depth; uint32_t mask; } one = {kDepth[i], 1u << i};
            [render setFragmentBytes:&one length:sizeof one atIndex:0];
            if (stencil) [render setStencilReferenceValue:kStencil[i]];
            [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        }
        [render endEncoding];
        id<MTLBuffer> depth = [device newBufferWithLength:kSize * kSize * 4 options:MTLResourceStorageModeShared];
        id<MTLComputeCommandEncoder> compute = [commands computeCommandEncoder];
        [compute setComputePipelineState:collect];
        [compute setTexture:depths atIndex:0];
        [compute setBuffer:depth offset:0 atIndex:0];
        [compute dispatchThreads:MTLSizeMake(kSize, kSize, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)];
        [compute endEncoding];
        const BOOL half = format == MTLPixelFormatDepth16Unorm, both = format == MTLPixelFormatDepth32Float_Stencil8;
        id<MTLBuffer> copied = stored(commands, depths, half ? 2 : 4, both ? MTLBlitOptionDepthFromDepthStencil : MTLBlitOptionNone);
        id<MTLBuffer> marks = stencil ? stored(commands, stencils, 1, both ? MTLBlitOptionStencilFromDepthStencil : MTLBlitOptionNone) : nil;
        [commands commit];
        [commands waitUntilCompleted];
        if (commands.status != MTLCommandBufferStatusCompleted) { printf("FAIL commands %s\n", commands.error.localizedDescription.UTF8String); return 1; }
        for (int i = 0; i < kSize * kSize; ++i) {
            const float value = ((const float *)depth.contents)[i], wantedDepth = kDepth[taken[filter]];
            const float blitted = half ? ((const uint16_t *)copied.contents)[i] / 65535.f : ((const float *)copied.contents)[i];
            if (fabsf(value - wantedDepth) > 1e-4f || fabsf(blitted - wantedDepth) > 1e-4f) {
                printf("FAIL format %lu filter %d pixel %d depth %f copied %f\n", (unsigned long)format, filter, i, value, blitted);
                return 1;
            }
            const uint8_t mark = marks ? ((const uint8_t *)marks.contents)[i] : 0, wanted = kStencil[follow ? taken[filter] : 0];
            if (marks && mark != wanted) {
                printf("FAIL format %lu filters %d %d pixel %d stencil %#x\n", (unsigned long)format, filter, follow, i, mark);
                return 1;
            }
        }
    }
    return 0;
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:kSource options:nil error:&error];
        if (!library) { printf("FAIL library %s\n", error.localizedDescription.UTF8String); return 1; }
        if (check(device, library, MTLPixelFormatDepth32Float, NO) || check(device, library, MTLPixelFormatDepth16Unorm, NO) ||
            check(device, library, MTLPixelFormatDepth32Float_Stencil8, NO) || check(device, library, MTLPixelFormatDepth32Float, YES)) return 1;
        printf("PASS depth and stencil resolves with every filter\n");
    }
    return 0;
}
