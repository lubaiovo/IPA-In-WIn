// Device-memory writes from render stages: a vertex function and a fragment
// function store into device buffers and a write-access texture, and a later
// pass of the same command buffer reads the buffer the GPU wrote.
#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
            "struct V { float4 pos [[position]]; }; struct Input { float3 xyi [[attribute(0)]]; };\n"
            "vertex V vs(Input stageIn [[stage_in]], device uint *seen [[buffer(3)]]) {"
            " uint vid = uint(stageIn.xyi.z); seen[vid] = vid + 50; V v; v.pos = float4(stageIn.xyi.xy, 0, 1); return v; }\n"
            "fragment float4 fs(V in [[stage_in]], device uint *cells [[buffer(2)]],"
            " texture2d<float, access::write> mark [[texture(1)]]) {"
            " uint2 c = uint2(in.pos.xy); cells[c.y * 8 + c.x] = c.x + c.y * 100 + 1;"
            " mark.write(float4(1, 0, 0, 1), c); return float4(0, 1, 0, 1); }\n"
            "fragment float4 readback(V in [[stage_in]], const device uint *cells [[buffer(0)]]) {"
            " uint2 c = uint2(in.pos.xy); return float4(float(cells[c.y * 8 + c.x] % 256) / 255.0, 0, 0, 1); }\n";
        NSError *error = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:source options:nil error:&error];
        if (!lib) { printf("library: %s\n", error.localizedDescription.UTF8String); return 1; }
        MTLRenderPipelineDescriptor *desc = [MTLRenderPipelineDescriptor new];
        desc.vertexFunction = [lib newFunctionWithName:@"vs"];
        desc.fragmentFunction = [lib newFunctionWithName:@"fs"];
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format = MTLVertexFormatFloat3;
        vd.attributes[0].bufferIndex = 1;
        vd.layouts[1].stride = 12;
        desc.vertexDescriptor = vd;
        desc.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> writer = [dev newRenderPipelineStateWithDescriptor:desc error:&error];
        desc.fragmentFunction = [lib newFunctionWithName:@"readback"];
        id<MTLRenderPipelineState> reader = [dev newRenderPipelineStateWithDescriptor:desc error:&error];
        if (!writer || !reader) { printf("pipeline: %s\n", error.localizedDescription.UTF8String); return 2; }

        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
            width:8 height:8 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> first = [dev newTextureWithDescriptor:td], second = [dev newTextureWithDescriptor:td];
        td.usage = MTLTextureUsageShaderWrite;
        id<MTLTexture> mark = [dev newTextureWithDescriptor:td];
        uint32_t cleared[64];
        memset(cleared, 0, sizeof cleared);
        [mark replaceRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 withBytes:cleared bytesPerRow:32];
        uint32_t initial[64], seen_initial[4] = {7, 7, 7, 7};
        for (unsigned i = 0; i < 64; ++i) initial[i] = 0xffffffffu;
        id<MTLBuffer> cells = [dev newBufferWithBytes:initial length:sizeof initial options:MTLResourceStorageModeShared];
        id<MTLBuffer> seen = [dev newBufferWithBytes:seen_initial length:sizeof seen_initial options:MTLResourceStorageModeShared];
        const float corners[] = {-1, -1, 0, 3, -1, 1, -1, 3, 2};
        id<MTLBuffer> vb = [dev newBufferWithBytes:corners length:sizeof corners options:MTLResourceStorageModeShared];

        id<MTLCommandBuffer> cmd = [[dev newCommandQueue] commandBuffer];
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = first;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 1);
        id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:pass];
        [enc setRenderPipelineState:writer];
        [enc setViewport:(MTLViewport){0, 0, 8, 8, 0, 1}];
        [enc setVertexBuffer:seen offset:0 atIndex:3];
        [enc setVertexBuffer:vb offset:0 atIndex:1];
        [enc setFragmentBuffer:cells offset:0 atIndex:2];
        [enc setFragmentTexture:mark atIndex:1];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        pass.colorAttachments[0].texture = second;
        enc = [cmd renderCommandEncoderWithDescriptor:pass];
        [enc setRenderPipelineState:reader];
        [enc setViewport:(MTLViewport){0, 0, 8, 8, 0, 1}];
        [enc setVertexBuffer:seen offset:0 atIndex:3];
        [enc setVertexBuffer:vb offset:0 atIndex:1];
        [enc setFragmentBuffer:cells offset:0 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [enc endEncoding];
        [cmd commit];
        [cmd waitUntilCompleted];
        if (cmd.status != MTLCommandBufferStatusCompleted) { printf("status %lu\n", (unsigned long)cmd.status); return 3; }

        const uint32_t *words = cells.contents, *vertices = seen.contents;
        for (unsigned y = 0; y < 8; ++y) for (unsigned x = 0; x < 8; ++x)
            if (words[y * 8 + x] != x + y * 100 + 1) { printf("cell %u,%u = %u\n", x, y, words[y * 8 + x]); return 4; }
        if (vertices[0] != 50 || vertices[1] != 51 || vertices[2] != 52 || vertices[3] != 7) {
            printf("vertices %u %u %u %u\n", vertices[0], vertices[1], vertices[2], vertices[3]);
            return 5;
        }
        uint8_t pixels[8][8][4], marks[8][8][4];
        [first getBytes:pixels bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
        [mark getBytes:marks bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
        for (unsigned y = 0; y < 8; ++y) for (unsigned x = 0; x < 8; ++x) {
            const uint8_t green[] = {0, 255, 0, 255}, red[] = {255, 0, 0, 255};
            if (memcmp(pixels[y][x], green, 4) || memcmp(marks[y][x], red, 4)) {
                printf("pixel %u,%u: %u %u %u %u mark %u %u %u %u\n", x, y, pixels[y][x][0], pixels[y][x][1], pixels[y][x][2],
                       pixels[y][x][3], marks[y][x][0], marks[y][x][1], marks[y][x][2], marks[y][x][3]);
                return 6;
            }
        }
        [second getBytes:pixels bytesPerRow:32 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0];
        for (unsigned y = 0; y < 8; ++y) for (unsigned x = 0; x < 8; ++x) {
            const int expected = (int)((x + y * 100 + 1) % 256), got = pixels[y][x][0];
            if (got < expected - 1 || got > expected + 1) { printf("readback %u,%u: %d, expected %d\n", x, y, got, expected); return 7; }
        }
        puts("Metal render writes: 64 fragment cells, 3 vertex words, 64 texture marks and a GPU readback pass verified");
    }
    return 0;
}
