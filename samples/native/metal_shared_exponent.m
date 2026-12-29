// A partial, write-only dispatch to the second mip of a cube. Check
// every word on all six faces, including unmodified non-canonical zeroes.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>

static NSString *const source = @"#include <metal_stdlib>\n"
"using namespace metal;\n"
"kernel void store_rgb(texturecube<float, access::write> out [[texture(0)]], uint3 p [[thread_position_in_grid]]) {\n"
"    float3 v = float3(1, 0.5, 0.25);\n"
"    if (p.z == 1) v = float3(-1, 70000, 0);\n"
"    if (p.z == 2) v = float3(0x1p-24f, 0x1p-23f, 0);\n"
"    if (p.z == 3) v = float3(511.75 / 512, 0, 0);\n"
"    if (p.z == 4) v = float3(64, 32, 16);\n"
"    if (p.z == 5) v = float3(0, 0, 0.5);\n"
"    out.write(float4(v, 0), p.xy, p.z, 1);\n"
"}\n";

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
        if (!library) { puts(error.description.UTF8String); return 1; }
        id<MTLComputePipelineState> state = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"store_rgb"] error:&error];
        if (!state) { puts(error.description.UTF8String); return 2; }
        MTLTextureDescriptor *desc = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:MTLPixelFormatRGB9E5Float
                                                                                            size:8 mipmapped:YES];
        desc.usage = MTLTextureUsageShaderWrite | MTLTextureUsageShaderRead;
        desc.storageMode = MTLStorageModeShared;
        id<MTLTexture> texture = [device newTextureWithDescriptor:desc];
        if (!texture) return 3;
        const uint32_t before = 7u << 27;
        for (unsigned face = 0; face < 6; ++face) {
            uint32_t pixels[16];
            for (unsigned i = 0; i < 16; ++i) pixels[i] = before;
            [texture replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:1 slice:face withBytes:pixels bytesPerRow:16 bytesPerImage:0];
        }
        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
        [encoder setComputePipelineState:state];
        [encoder setTexture:texture atIndex:0];
        [encoder dispatchThreadgroups:MTLSizeMake(1, 1, 6) threadsPerThreadgroup:MTLSizeMake(3, 2, 1)];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        if (commands.error) { puts(commands.error.description.UTF8String); return 4; }
        const uint32_t expected[] = {(16u << 27) | (64u << 18) | (128u << 9) | 256u, (31u << 27) | (511u << 9),
                                     (2u << 9) | 1u, (16u << 27) | 256u, (22u << 27) | (64u << 18) | (128u << 9) | 256u,
                                     (15u << 27) | (256u << 18)};
        for (unsigned face = 0; face < 6; ++face) {
            uint32_t pixels[16] = {};
            [texture getBytes:pixels bytesPerRow:16 bytesPerImage:0 fromRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:1 slice:face];
            for (unsigned i = 0; i < 16; ++i) {
                uint32_t want = i / 4 < 2 && i % 4 < 3 ? expected[face] : before;
                if (pixels[i] != want) {
                    printf("face=%u index=%u got=%08x expected=%08x\n", face, i, pixels[i], want);
                    return 5;
                }
            }
        }
        puts("RGB9E5 partial cube writes verified");
        return 0;
    }
}
