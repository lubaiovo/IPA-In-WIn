#import <Metal/Metal.h>
#import <Foundation/Foundation.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLBuffer> input = [device newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLBuffer> output = [device newBufferWithLength:64 options:MTLResourceStorageModeShared];
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                       width:4 height:4 mipmapped:NO];
        desc.storageMode = MTLStorageModeShared;
        id<MTLTexture> texture = [device newTextureWithDescriptor:desc];
        if (!queue || !input || !output || !texture) return 1;
        id<MTLCommandBuffer> commands = [queue commandBufferWithUnretainedReferences];
        [commands pushDebugGroup:@"Frame 100%"];
        id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
        NSMutableString *label = [NSMutableString stringWithString:@"绿色纹理"];
        [blit pushDebugGroup:label];
        [label setString:@"changed after recording"];
        [commands pushDebugGroup:@"nested during blit encoding"];
        [blit fillBuffer:input range:NSMakeRange(0, 64) value:0x4b];
        [blit insertDebugSignpost:@"GPU fill complete"];
        [commands popDebugGroup];
        [blit copyFromBuffer:input sourceOffset:0 sourceBytesPerRow:16 sourceBytesPerImage:64
                  sourceSize:MTLSizeMake(4,4,1) toTexture:texture destinationSlice:0 destinationLevel:0
           destinationOrigin:MTLOriginMake(0,0,0)];
        [blit copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
                   sourceSize:MTLSizeMake(4,4,1) toBuffer:output destinationOffset:0 destinationBytesPerRow:16
      destinationBytesPerImage:64];
        [blit popDebugGroup];
        [blit endEncoding];
        [commands popDebugGroup];
        [commands commit];
        [commands waitUntilCompleted];
        uint8_t expected[64];
        memset(expected, 0x4b, sizeof(expected));
        if (commands.status != MTLCommandBufferStatusCompleted || memcmp(output.contents, expected, 64)) return 2;
        puts("nested command and encoder groups, signpost and 64 GPU bytes across transfer lists verified");
        // A copy between overlapping regions of one mip and slice: rows 0-1
        // onto rows 1-2, read as a whole before the write.
        uint8_t rows[64];
        for (int i = 0; i < 64; ++i) rows[i] = (uint8_t)(i / 16 + 1);
        [texture replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:rows bytesPerRow:16];
        id<MTLCommandBuffer> again = [queue commandBuffer];
        id<MTLBlitCommandEncoder> inside = [again blitCommandEncoder];
        [inside copyFromTexture:texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(4,2,1)
                      toTexture:texture destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,1,0)];
        [inside endEncoding];
        [again commit];
        [again waitUntilCompleted];
        uint8_t moved[64];
        [texture getBytes:moved bytesPerRow:16 fromRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0];
        const uint8_t row_values[4] = {1, 1, 2, 4};
        for (int i = 0; i < 64; ++i) if (moved[i] != row_values[i / 16]) return 3;
        puts("overlapping copy inside one mip and slice verified");
    }
    return 0;
}
