#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>
#include "metal_tessellation.h"

@protocol TessellationCapabilities
- (BOOL)supportsTessellation;
- (NSUInteger)maxTessellationFactor;
@end

typedef uint8_t Image[12][16][4];

static int check(id<MTLDevice> dev, id<MTLCommandQueue> queue, id<MTLFunction> pixel,
                 id<MTLLibrary> binary, int multi, int tri, int mode,
                 uint16_t factor, int indexed, int indirect, int winding, Image pixels) {
    NSError *error = nil;
    NSString *source = [NSString stringWithFormat:@"%s%s", inputs, tri ? triangle : quad];
    id<MTLLibrary> library = binary ?: [dev newLibraryWithSource:source options:nil error:&error];
    if (!library) { printf("post: %s\n", error.localizedDescription.UTF8String); return 1; }
    MTLRenderPipelineDescriptor *desc = [MTLRenderPipelineDescriptor new];
    NSString *name = binary ? (tri ? @"postT" : @"postQ") : @"post";
    if (binary && multi) name = [name stringByAppendingString:@"View"];
    desc.vertexFunction = [library newFunctionWithName:name];
    if (binary) {
        NSArray<MTLAttribute *> *attrs = desc.vertexFunction.stageInputAttributes;
        if (attrs.count != 2 || !attrs[0].active || !attrs[1].active ||
            attrs[0].attributeIndex != 0 || !attrs[0].patchControlPointData || attrs[0].patchData ||
            attrs[1].attributeIndex != 1 || !attrs[1].patchData || attrs[1].patchControlPointData) return 18;
    }
    if (desc.vertexFunction.patchType != (tri ? MTLPatchTypeTriangle : MTLPatchTypeQuad) ||
        desc.vertexFunction.patchControlPointCount != (tri ? 3 : -1)) return 7;
    desc.fragmentFunction = binary ? [binary newFunctionWithName:multi ? @"paintView" : @"paint"] : pixel;
    if (!desc.fragmentFunction) return 19;
    desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    desc.tessellationPartitionMode = (MTLTessellationPartitionMode)mode;
    desc.maxTessellationFactor = mode == MTLTessellationPartitionModeFractionalOdd ? 15 : 16;
    desc.tessellationFactorStepFunction = MTLTessellationFactorStepFunctionPerPatchAndPerInstance;
    desc.tessellationFactorScaleEnabled = !indexed;
    if (indexed) desc.tessellationControlPointIndexType = tri ? MTLTessellationControlPointIndexTypeUInt16 :
                                                  MTLTessellationControlPointIndexTypeUInt32;
    desc.tessellationOutputWindingOrder = winding == 1 ? MTLWindingCounterClockwise : MTLWindingClockwise;
    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
    vd.attributes[0].format = MTLVertexFormatFloat2;
    vd.layouts[0].stride = 8;
    vd.layouts[0].stepFunction = MTLVertexStepFunctionPerPatchControlPoint;
    vd.attributes[1].format = MTLVertexFormatFloat;
    const unsigned tagSlot = indirect ? 17 : 1;
    vd.attributes[1].bufferIndex = tagSlot;
    vd.layouts[tagSlot].stride = 4;
    vd.layouts[tagSlot].stepFunction = MTLVertexStepFunctionPerPatch;
    desc.vertexDescriptor = vd;
    id<MTLRenderPipelineState> pipeline = [dev newRenderPipelineStateWithDescriptor:desc error:&error];
    if (!pipeline) { printf("pipeline: %s\n", error.localizedDescription.UTF8String); return 2; }

    uint16_t data[36] = {0};
    fill_factors(data + (indirect ? (tri ? 8 : 12) : 0), tri, factor);
    const int linear = indexed ? factor == 0x3c00 : factor == 0x4000;
    id<MTLBuffer> factors = [dev newBufferWithBytes:data length:sizeof(data) options:0];
    const NSUInteger at = indirect ? 4 : 0;
    uint8_t indexData[4 + sizeof(quad_indices)] = {};
    memcpy(indexData + at, tri ? (const void *)tri_indices : (const void *)quad_indices,
           tri ? sizeof(tri_indices) : sizeof(quad_indices));
    id<MTLBuffer> indices = [dev newBufferWithBytes:indexData length:sizeof(indexData) options:0];
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
        width:16 height:12 mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> target = [dev newTextureWithDescriptor:td];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> command = [queue commandBuffer];
    // GPU-written draw arguments, followed by patch IDs in reverse order.
    // Both bases are one. Index 0 repeats index 1, so ignoring the
    // start or ignoring the patch table is observable in the left tile.
    uint32_t words[] = {0, 2,2,1,1, 1,1,0};
    id<MTLBuffer> args = nil;
    if (indirect) {
        id<MTLBuffer> src = [dev newBufferWithBytes:words length:sizeof(words) options:0];
        args = [dev newBufferWithLength:sizeof(words) options:MTLResourceStorageModePrivate];
        id<MTLBlitCommandEncoder> copy = [command blitCommandEncoder];
        [copy copyFromBuffer:src sourceOffset:0 toBuffer:args destinationOffset:0 size:sizeof(words)];
        [copy endEncoding];
    }
    id<MTLRenderCommandEncoder> enc = [command renderCommandEncoderWithDescriptor:pass];
    [enc setRenderPipelineState:pipeline];
    if (multi && binary) {
        // Two half-width viewports. The AIR shader remaps each column to
        // full NDC and selects its viewport, reproducing the MSL image.
        MTLViewport views[] = {{0,0,8,12,0,1},{8,0,8,12,0,1}};
        [enc setViewports:views count:2];
    }
    if (winding >= 0) {
        [enc setFrontFacingWinding:MTLWindingClockwise];
        [enc setCullMode:MTLCullModeBack];
    }
    NSUInteger n = tri ? 3 : 4;
    if (indexed) [enc setVertexBytes:vertices length:sizeof(vertices) atIndex:0];
    else {
        float expanded[8][2];
        for (NSUInteger j = 0; j < 2*n; ++j)
            memcpy(expanded[j], vertices[tri ? tri_indices[j] : quad_indices[j]], sizeof(expanded[j]));
        [enc setVertexBytes:expanded length:2*n*sizeof(expanded[0]) atIndex:0];
        [enc setTessellationFactorScale:0.5f];
    }
    if (indirect) {
        // A non-zero bias in the second packed word of the raw-view table.
        float padded[] = {-1, tags[0], tags[1]};
        id<MTLBuffer> tagBuffer = [dev newBufferWithBytes:padded length:sizeof(padded) options:0];
        [enc setVertexBuffer:tagBuffer offset:4 atIndex:tagSlot];
    } else [enc setVertexBytes:tags length:sizeof(tags) atIndex:tagSlot];
    [enc setTessellationFactorBuffer:factors offset:0 instanceStride:tri ? 16 : 24];
    if (indirect && indexed)
        [enc drawIndexedPatches:n patchIndexBuffer:args patchIndexBufferOffset:20 controlPointIndexBuffer:indices
            controlPointIndexBufferOffset:at indirectBuffer:args indirectBufferOffset:4];
    else if (indirect)
        [enc drawPatches:n patchIndexBuffer:args patchIndexBufferOffset:20 indirectBuffer:args indirectBufferOffset:4];
    else if (indexed)
        [enc drawIndexedPatches:n patchStart:0 patchCount:2 patchIndexBuffer:nil patchIndexBufferOffset:0
            controlPointIndexBuffer:indices controlPointIndexBufferOffset:0 instanceCount:2 baseInstance:0];
    else
        [enc drawPatches:n patchStart:0 patchCount:2 patchIndexBuffer:nil patchIndexBufferOffset:0 instanceCount:2 baseInstance:0];
    [enc endEncoding];
    [command commit];
    [command waitUntilCompleted];
    if (command.status != MTLCommandBufferStatusCompleted) return 3;
    memset(pixels, 0xa5, sizeof(Image));
    [target getBytes:pixels bytesPerRow:64 fromRegion:MTLRegionMake2D(0, 0, 16, 12) mipmapLevel:0];
    if (winding >= 0) return 0;
    int curved = 0;
    for (int y = 0; y < 12; ++y) for (int x = 0; x < 16; ++x) {
        uint8_t *p = pixels[y][x];
        // Green encodes instance_id + base_instance. Check the shift
        // before comparing the rest of the image with the direct draw.
        if (indirect && p[0]) {
            if (p[1] != 2 + y / 6) return 14;
            p[1] -= 2;
        }
        if (!pixel_ok(p, x, y, tri, linear)) {
            printf("%s mode %d pixel %d,%d got %u %u %u %u\n", tri ? "tri" : "quad", mode, x, y,
                   p[0], p[1], p[2], p[3]);
            return 4;
        }
        curved |= !pixel_ok(p, x, y, tri, 1);
    }
    return curved == !linear ? 0 : 5;
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        id<TessellationCapabilities> caps = (id)dev;
        if (![caps supportsTessellation] || [caps maxTessellationFactor] != 64) return 22;
        id<MTLLibrary> binary = [dev newDefaultLibrary];
        if (!binary) return 15;
        id<MTLFunction> empty = [binary newFunctionWithName:@"emptyQuad"];
        if (empty.patchType != MTLPatchTypeQuad || empty.patchControlPointCount != -1) return 16;
        MTLRenderPipelineDescriptor *desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = empty;
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        desc.maxTessellationFactor = 16;
        NSError *bad = nil;
        if (![dev newRenderPipelineStateWithDescriptor:desc error:&bad]) {
            printf("empty patch: %s\n", bad.localizedDescription.UTF8String);
            return 17;
        }
        // A missing descriptor must fail before the DS can fetch anything.
        desc.vertexFunction = [binary newFunctionWithName:@"postT"];
        if ([dev newRenderPipelineStateWithDescriptor:desc error:&bad] ||
            ![bad.localizedDescription containsString:@"patch attribute"]) return 21;
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        NSError *error = nil;
        id<MTLLibrary> library = [dev newLibraryWithSource:[NSString stringWithUTF8String:fragment] options:nil error:&error];
        id<MTLFunction> pixel = [library newFunctionWithName:@"paint"];
        if (!pixel) { printf("fragment: %s\n", error.localizedDescription.UTF8String); return 6; }
        for (int tri = 0; tri <= 1; ++tri) {
            Image one, pow2, integer, odd, even, other, cw, ccw, clear = {0};
#define PAIR(dst, mode, factor, idx, ind, wind, multi) do { \
    Image actual; \
    int e = check(dev, queue, pixel, nil, multi, tri, mode, factor, idx, ind, wind, dst); \
    if (e) return e; \
    e = check(dev, queue, pixel, binary, multi, tri, mode, factor, idx, ind, wind, actual); \
    if (e) return e; \
    if (memcmp(dst, actual, sizeof(Image))) { \
        printf("AIR vs MSL mismatch tri=%d mode=%d indexed=%d indirect=%d winding=%d views=%d\n", \
               tri, mode, idx, ind, wind, multi + 1); \
        return 20; \
    } \
} while (0)
#define DRAW(...) PAIR(__VA_ARGS__, 0)
            DRAW(one, 1, 0x3c00, 1, 0, -1);
            DRAW(other, 1, 0x4000, 0, 0, -1); // 2 * 0.5
            if (memcmp(one, other, sizeof(Image))) return 8;
            DRAW(other, 1, 0x4000, 0, 1, -1);
            if (memcmp(one, other, sizeof(Image))) return 9;
            DRAW(pow2, 0, 0x4100, 1, 0, -1); // 2.5 -> 4
            DRAW(other, 1, 0x4400, 1, 0, -1);
            if (memcmp(pow2, other, sizeof(Image))) return 10;
            DRAW(integer, 1, 0x4100, 1, 1, -1); // 2.5 -> 3
            DRAW(other, 1, 0x4200, 1, 0, -1);
            if (memcmp(integer, other, sizeof(Image))) return 11;
            DRAW(odd, 2, 0x4100, 1, 0, -1);
            DRAW(even, 3, 0x4100, 1, 0, -1);
            if (!memcmp(odd, even, sizeof(Image)) || !memcmp(odd, integer, sizeof(Image)) ||
                !memcmp(even, pow2, sizeof(Image))) return 12;
            PAIR(other, 1, 0x4100, 1, 1, -1, 1);
            DRAW(cw, 1, 0x3c00, 1, 0, 0);
            DRAW(ccw, 1, 0x3c00, 1, 0, 1);
            if (memcmp(cw, one, sizeof(Image)) || memcmp(ccw, clear, sizeof(Image))) return 13;
            printf("%s front with output %s\n", tri ? "triangle" : "quad", cw[0][0][0] ? "cw" : "ccw");
#undef DRAW
#undef PAIR
        }
        puts("AIR vs MSL tessellation: 4608 RGBA pixels verified");
    }
    return 0;
}
