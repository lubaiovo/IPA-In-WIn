// Arrays of textures and samplers in an argument buffer, indexed at run time
// (MSL 2.13; what engines call bindless): a kernel that picks both by a number
// from a buffer, and a fragment function that picks the texture by a value of
// its vertex. Elements no thread reads hold nothing, or bytes that are no
// resource. Also -newArgumentEncoderWithBufferIndex:reflection:.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#pragma clang diagnostic ignored "-Wdeprecated-declarations"

#define CHECK(ok, ...) do { if (!(ok)) { printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); puts(""); return 1; } } while (0)

static NSString *const source = @"#include <metal_stdlib>\nusing namespace metal;\n"
    "struct Table { float scale [[id(0)]]; array<texture2d<float>, 12> images [[id(1)]]; array<sampler, 3> ways [[id(13)]];\n"
    "               texture2d<float> single [[id(16)]]; };\n"
    "kernel void pick(constant Table &t [[buffer(2)]], device const uint *which [[buffer(0)]], device float4 *out [[buffer(1)]],\n"
    "                 texture2d<float> direct [[texture(3)]], uint i [[thread_position_in_grid]]) {\n"
    "    out[i] = float4(t.images[which[i]].sample(t.ways[which[i] % 3], float2(0.5)).x * t.scale, t.images[2].read(uint2(0)).x,\n"
    "                    t.single.read(uint2(0)).x, direct.read(uint2(0)).x); }\n"
    "struct Out { float4 at [[position]]; uint which [[flat]]; };\n"
    "vertex Out corner(uint i [[vertex_id]], uint n [[instance_id]]) {\n"
    "    const float2 p = float2(i & 1, i >> 1); return {float4((n + p.x) / 2 - 1, p.y * 2 - 1, 0, 1), n * 3 + 1}; }\n"
    "fragment float4 color(Out in [[stage_in]], constant Table &t [[buffer(0)]]) { return t.images[in.which].sample(t.ways[0], float2(0.5)); }\n";

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
        CHECK(library, "library %s", error.description.UTF8String);
        id<MTLFunction> pick = [library newFunctionWithName:@"pick"];
        MTLArgument *reflection = nil;
        id<MTLArgumentEncoder> encoder = [pick newArgumentEncoderWithBufferIndex:2 reflection:&reflection];
        CHECK(reflection && reflection.index == 2 && [reflection.name isEqualToString:@"t"] && reflection.bufferStructType.members.count == 4 &&
              [reflection.bufferStructType memberByName:@"images"].argumentIndex == 1, "reflection of the argument buffer");
        id<MTLTexture> images[12];
        for (unsigned k = 0; k < 12; ++k) {
            MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float width:1 height:1 mipmapped:NO];
            const float value = 10 + k;
            images[k] = [device newTextureWithDescriptor:d];
            [images[k] replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:&value bytesPerRow:4];
        }
        MTLSamplerDescriptor *s = [MTLSamplerDescriptor new];
        s.supportArgumentBuffers = YES;
        id<MTLSamplerState> way = [device newSamplerStateWithDescriptor:s];
        id<MTLBuffer> table = [device newBufferWithLength:encoder.encodedLength options:MTLResourceStorageModeShared];
        memset(table.contents, 0xee, table.length); // what is never set is no resource
        [encoder setArgumentBuffer:table offset:0];
        *(float *)[encoder constantDataAtIndex:0] = 2;
        for (unsigned k = 0; k < 12; ++k) if (k != 5 && k != 9) [encoder setTexture:k == 6 ? nil : images[k] atIndex:1 + k];
        for (unsigned k = 0; k < 3; ++k) [encoder setSamplerState:way atIndex:13 + k];
        [encoder setTexture:images[11] atIndex:16];

        const uint32_t which[] = {0, 1, 2, 3, 4, 7, 8, 10, 11, 0, 11, 3};
        enum { count = sizeof which / sizeof *which };
        id<MTLBuffer> numbers = [device newBufferWithBytes:which length:sizeof which options:0], out = [device newBufferWithLength:16 * count options:0];
        id<MTLComputePipelineState> kernel = [device newComputePipelineStateWithFunction:pick error:&error];
        CHECK(kernel, "kernel %s", error.description.UTF8String);
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        id<MTLComputeCommandEncoder> compute = [commands computeCommandEncoder];
        [compute setComputePipelineState:kernel];
        [compute setBuffer:numbers offset:0 atIndex:0];
        [compute setBuffer:out offset:0 atIndex:1];
        [compute setBuffer:table offset:0 atIndex:2];
        [compute setTexture:images[7] atIndex:3];
        for (unsigned k = 0; k < 12; ++k) [compute useResource:images[k] usage:MTLResourceUsageRead];
        [compute dispatchThreads:MTLSizeMake(count, 1, 1) threadsPerThreadgroup:MTLSizeMake(count, 1, 1)];
        [compute endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        CHECK(commands.status == MTLCommandBufferStatusCompleted, "kernel %s", commands.error.description.UTF8String);
        const float *got = out.contents;
        for (unsigned i = 0; i < count; ++i)
            CHECK(got[4 * i] == 2 * (10 + which[i]) && got[4 * i + 1] == 12 && got[4 * i + 2] == 21 && got[4 * i + 3] == 17,
                  "thread %u element %u: %g %g %g %g", i, which[i], got[4 * i], got[4 * i + 1], got[4 * i + 2], got[4 * i + 3]);

        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [library newFunctionWithName:@"corner"];
        d.fragmentFunction = [library newFunctionWithName:@"color"];
        d.colorAttachments[0].pixelFormat = MTLPixelFormatR32Float;
        id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:d error:&error];
        CHECK(pipeline, "pipeline %s", error.description.UTF8String);
        MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatR32Float width:4 height:1 mipmapped:NO];
        t.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> target = [device newTextureWithDescriptor:t];
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor new];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        commands = [queue commandBuffer];
        id<MTLRenderCommandEncoder> render = [commands renderCommandEncoderWithDescriptor:pass];
        [render setRenderPipelineState:pipeline];
        [render setFragmentBuffer:table offset:0 atIndex:0];
        [render drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:4];
        [render endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        CHECK(commands.status == MTLCommandBufferStatusCompleted, "draw %s", commands.error.description.UTF8String);
        float row[4];
        [target getBytes:row bytesPerRow:16 fromRegion:MTLRegionMake2D(0, 0, 4, 1) mipmapLevel:0];
        for (unsigned i = 0; i < 4; ++i) CHECK(row[i] == 11 + 3 * i, "pixel %u is %g", i, row[i]);
        puts("metal argument arrays passed");
        return 0;
    }
}
