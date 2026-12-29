#import <Metal/Metal.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        NSError *error = nil;
        NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
            "kernel void copyColor(texture2d<float,access::sample> image [[texture(0)]],"
            "texture2d<float,access::write> output [[texture(1)]], sampler s [[sampler(0)]],"
            "uint3 p [[thread_position_in_grid]]) { output.write(image.sample(s,float2(0.75,0.75),level(0)),p.xy); }\n"
            "vertex float4 half_(uint i [[vertex_id]]) { return float4(i == 1 ? 4 : 0, i == 2 ? 3 : -1, 0, 1); }\n"
            "fragment float4 red() { return float4(1,0,0,1); }\n"
            "kernel void fill(texture2d<float,access::read> image [[texture(0)]], device float4 *out [[buffer(0)]],"
            "uint2 p [[thread_position_in_grid]]) { out[p.y*3+p.x] = image.read(p); }";
        id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
        id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"copyColor"]
                                                                                     error:&error];
        if (!pipeline) { printf("packed sampling pipeline: %s\n",error.localizedDescription.UTF8String); return 1; }
        MTLPixelFormat formats[] = {MTLPixelFormatB5G6R5Unorm, MTLPixelFormatA1BGR5Unorm,
                                    MTLPixelFormatABGR4Unorm, MTLPixelFormatBGR5A1Unorm};
        uint16_t words[] = {0xfc01,0x127a,0x197a,0xed43};
        const uint8_t rgba[][4] = {{255,130,8,255},{16,74,239,0},{17,153,119,170},{222,82,25,255}};
        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLSamplerState> sampler = [device newSamplerStateWithDescriptor:[MTLSamplerDescriptor new]];
        MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
            width:1 height:1 mipmapped:NO];
        desc.usage = MTLTextureUsageShaderWrite;
        id<MTLTexture> output = [device newTextureWithDescriptor:desc];
        for (unsigned i = 0; i < 4; ++i) {
            desc.width = desc.height = 2;
            // As OpenGL ES asks for every texture: not every adapter draws to these formats, sampling must work anyway.
            desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
            desc.pixelFormat = formats[i];
            id<MTLTexture> texture = [device newTextureWithDescriptor:desc];
            uint16_t pixels[] = {1,2,0xbeef,3,words[i],0xfeed};
            uint16_t actual[] = {0,0,0xbeef,0,0,0xfeed};
            [texture replaceRegion:MTLRegionMake2D(0,0,2,2) mipmapLevel:0 withBytes:pixels bytesPerRow:6];
            [texture getBytes:actual bytesPerRow:6 fromRegion:MTLRegionMake2D(0,0,2,2) mipmapLevel:0];
            if (memcmp(pixels,actual,sizeof(actual))) return 2;
            id<MTLCommandBuffer> cmd = [queue commandBuffer];
            id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
            [enc setComputePipelineState:pipeline];
            [enc setTexture:texture atIndex:0];
            [enc setTexture:output atIndex:1];
            [enc setSamplerState:sampler atIndex:0];
            [enc dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
            [enc endEncoding]; [cmd commit]; [cmd waitUntilCompleted];
            uint8_t sampled[4];
            [output getBytes:sampled bytesPerRow:4 fromRegion:MTLRegionMake2D(0,0,1,1) mipmapLevel:0];
            printf("format %lu RGBA %u/%u/%u/%u\n",(unsigned long)formats[i],sampled[0],sampled[1],sampled[2],sampled[3]);
            for (unsigned c = 0; c < 4; ++c) if (abs((int)sampled[c]-rgba[i][c]) > 1) return 3;
        }
        // Colour attachments: a clear, then red added to all but the first of three pixels, read back by the CPU, by a blit
        // and by a shader. Then the same words as rows of a shared and of a private buffer, which are textures themselves,
        // and a clear of the last one.
        const uint16_t cleared[] = {0x07e0,0x07c1,0x0f0f,0x83e0}, added[] = {0xffe0,0xffc1,0xff0f,0xffe0};
        const float color[4] = {0,1,0,1};
        id<MTLComputePipelineState> fill = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"fill"] error:&error];
        if (!fill) { printf("packed read pipeline: %s\n",error.localizedDescription.UTF8String); return 4; }
        id<MTLBuffer> values = [device newBufferWithLength:6*16 options:MTLResourceStorageModeShared];
        for (unsigned i = 0; i < 4; ++i) {
            MTLRenderPipelineDescriptor *draw = [MTLRenderPipelineDescriptor new];
            draw.vertexFunction = [library newFunctionWithName:@"half_"];
            draw.fragmentFunction = [library newFunctionWithName:@"red"];
            draw.colorAttachments[0].pixelFormat = formats[i];
            draw.colorAttachments[0].blendingEnabled = YES;
            draw.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
            draw.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOne;
            id<MTLRenderPipelineState> state = [device newRenderPipelineStateWithDescriptor:draw error:&error];
            if (!state) { printf("packed draw pipeline: %s\n",error.localizedDescription.UTF8String); return 5; }
            desc.width = 3; desc.height = 2;
            desc.pixelFormat = formats[i];
            desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
            desc.storageMode = MTLStorageModeShared;
            id<MTLTexture> target = [device newTextureWithDescriptor:desc];
            id<MTLBuffer> rows = [device newBufferWithLength:128 options:MTLResourceStorageModeShared];
            memset(rows.contents,0xa5,128);
            id<MTLCommandBuffer> cmd = [queue commandBuffer];
            for (unsigned pass = 0; pass < 2; ++pass) {
                MTLRenderPassDescriptor *to = [MTLRenderPassDescriptor renderPassDescriptor];
                to.colorAttachments[0].texture = target;
                to.colorAttachments[0].loadAction = pass ? MTLLoadActionLoad : MTLLoadActionClear;
                to.colorAttachments[0].storeAction = MTLStoreActionStore;
                to.colorAttachments[0].clearColor = MTLClearColorMake(color[0],color[1],color[2],color[3]);
                id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:to];
                if (pass) { [enc setRenderPipelineState:state]; [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; }
                [enc endEncoding];
            }
            id<MTLBlitCommandEncoder> blit = [cmd blitCommandEncoder];
            [blit copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(3,2,1)
                         toBuffer:rows destinationOffset:0 destinationBytesPerRow:64 destinationBytesPerImage:128];
            [blit endEncoding];
            [cmd commit]; [cmd waitUntilCompleted];
            if (cmd.error) { printf("packed draw: %s\n",cmd.error.localizedDescription.UTF8String); return 6; }
            uint16_t words2[2][4] = {{0,0,0,0xbeef},{0,0,0,0xbeef}};
            [target getBytes:words2 bytesPerRow:8 fromRegion:MTLRegionMake2D(0,0,3,2) mipmapLevel:0];
            printf("format %lu drawn %04x %04x %04x\n",(unsigned long)formats[i],words2[0][0],words2[0][1],words2[0][2]);
            for (unsigned y = 0; y < 2; ++y) {
                const uint16_t want[] = {cleared[i],added[i],added[i],0xbeef};
                const uint16_t *copied = (const uint16_t *)((const char *)rows.contents + 64*y);
                if (memcmp(words2[y],want,8) || memcmp(copied,want,6) || copied[3] != 0xa5a5) return 7;
            }
            desc.usage = MTLTextureUsageShaderRead;
            // (A1BGR5 over memory that the CPU sees stops the App: its alpha is not moved there.)
            id<MTLTexture> shared = formats[i] == MTLPixelFormatA1BGR5Unorm ? nil : [rows newTextureWithDescriptor:desc offset:0 bytesPerRow:64];
            id<MTLBuffer> hidden = [device newBufferWithLength:128 options:MTLResourceStorageModePrivate];
            desc.storageMode = MTLStorageModePrivate;
            desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
            id<MTLTexture> linear = [hidden newTextureWithDescriptor:desc offset:0 bytesPerRow:64];
            if (!linear || (!shared && formats[i] != MTLPixelFormatA1BGR5Unorm)) return 8;
            cmd = [queue commandBuffer];
            blit = [cmd blitCommandEncoder];
            [blit copyFromBuffer:rows sourceOffset:0 toBuffer:hidden destinationOffset:0 size:128];
            [blit endEncoding]; [cmd commit];
            for (unsigned from = 0; from < 3; ++from) {
                id<MTLTexture> image = from == 0 ? target : from == 1 ? shared : linear;
                if (!image) continue;
                memset(values.contents,0,96);
                cmd = [queue commandBuffer];
                id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
                [enc setComputePipelineState:fill];
                [enc setTexture:image atIndex:0];
                [enc setBuffer:values offset:0 atIndex:0];
                [enc dispatchThreads:MTLSizeMake(3,2,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
                [enc endEncoding]; [cmd commit]; [cmd waitUntilCompleted];
                const float *seen = values.contents;
                for (unsigned p = 0; p < 6; ++p)
                    for (unsigned c = 0; c < 4; ++c) {
                        const float want = c == 0 ? (p % 3 ? 1 : 0) : color[c];
                        if (fabsf(seen[4*p+c]-want) > 1e-3f) {
                            printf("format %lu %s pixel %u: %g %g %g %g\n",(unsigned long)formats[i],from ? from == 1 ? "shared" : "private" : "target",p,
                                   seen[4*p],seen[4*p+1],seen[4*p+2],seen[4*p+3]);
                            return 9;
                        }
                    }
            }
            cmd = [queue commandBuffer];
            MTLRenderPassDescriptor *clear = [MTLRenderPassDescriptor renderPassDescriptor];
            clear.colorAttachments[0].texture = linear;
            clear.colorAttachments[0].loadAction = MTLLoadActionClear;
            clear.colorAttachments[0].storeAction = MTLStoreActionStore;
            clear.colorAttachments[0].clearColor = MTLClearColorMake(color[0],color[1],color[2],color[3]);
            [[cmd renderCommandEncoderWithDescriptor:clear] endEncoding];
            blit = [cmd blitCommandEncoder];
            id<MTLBuffer> after = [device newBufferWithLength:128 options:MTLResourceStorageModeShared];
            [blit copyFromBuffer:hidden sourceOffset:0 toBuffer:after destinationOffset:0 size:128];
            [blit endEncoding]; [cmd commit]; [cmd waitUntilCompleted];
            for (unsigned y = 0; y < 2; ++y) {
                const uint16_t want[] = {cleared[i],cleared[i],cleared[i],0xa5a5}, *row = (const uint16_t *)((const char *)after.contents + 64*y);
                if (memcmp(row,want,8)) {
                    printf("format %lu cleared rows %04x %04x %04x %04x\n",(unsigned long)formats[i],row[0],row[1],row[2],row[3]);
                    return 10;
                }
            }
        }
        puts("four packed 16-bit formats verified by GPU samples and padded readback");
    }
    return 0;
}
