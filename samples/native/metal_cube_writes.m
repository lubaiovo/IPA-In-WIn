// Shader writes into cube textures: every face and level, cube arrays, reads of
// a read_write cube, and a mip chain made as ANGLE's generateCubeMipmaps makes
// it, with the texture arguments past the last level left unbound.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <stdlib.h>

static NSString *const source = @"#include <metal_stdlib>\n"
"using namespace metal;\n"
"kernel void fill(texturecube<float, access::write> out [[texture(0)]], constant uint &lod [[buffer(0)]],\n"
"                 uint3 p [[thread_position_in_grid]]) {\n"
"    out.write(float4(p.z * 40 + lod, p.x * 16, p.y * 16, out.get_width(lod)) / 255, p.xy, p.z, lod);\n"
"}\n"
"kernel void second(texturecube<half, access::write> out [[texture(0)]], ushort3 p [[thread_position_in_grid]]) {\n"
"    out.write(half4(p.z, p.x, p.y, 9) / 255, p.xy, p.z, 1);\n"
"}\n"
"kernel void array(texturecube_array<uint, access::write> out [[texture(0)]], uint3 p [[thread_position_in_grid]]) {\n"
"    out.write(uint4(p.z, p.x, p.y, out.get_array_size()), p.xy, p.z % 6, p.z / 6);\n"
"}\n"
"kernel void twice(texturecube<uint, access::read_write> t [[texture(0)]], uint3 p [[thread_position_in_grid]]) {\n"
"    t.write(t.read(p.xy, p.z).x * 2 + 1, p.xy, p.z);\n"
"}\n"
"static float3 direction(uint face, float2 uv) {\n"
"    uv = uv * 2 - 1;\n"
"    switch (face) {\n"
"    case 0: return float3(1, -uv.y, -uv.x); case 1: return float3(-1, -uv.y, uv.x);\n"
"    case 2: return float3(uv.x, 1, uv.y); case 3: return float3(uv.x, -1, -uv.y);\n"
"    case 4: return float3(uv.x, -uv.y, 1); default: return float3(-uv.x, -uv.y, -1);\n"
"    }\n"
"}\n"
"static float4 mean(texturecube<float> src, uint3 p, uint count) {\n"
"    constexpr sampler s(filter::linear);\n"
"    float4 sum = 0;\n"
"    for (uint y = 0; y < count; ++y) for (uint x = 0; x < count; ++x)\n"
"        sum += src.sample(s, direction(p.z, (float2(p.xy + uint2(x, y)) + 0.5) / (src.get_width() / 2)), level(0));\n"
"    return sum / (count * count);\n"
"}\n"
"kernel void reduce(texturecube<float> src [[texture(0)]], texturecube<float, access::write> one [[texture(1)]],\n"
"                   texturecube<float, access::write> two [[texture(2)]], texturecube<float, access::write> three [[texture(3)]],\n"
"                   texturecube<float, access::write> four [[texture(4)]], constant uint &levels [[buffer(0)]],\n"
"                   uint3 p [[thread_position_in_grid]]) {\n"
"    if (levels > 0) one.write(mean(src, p, 1), p.xy, p.z);\n"
"    if (levels > 1 && all(p.xy % 2 == 0)) two.write(mean(src, p, 2), p.xy / 2, p.z);\n"
"    if (levels > 2 && all(p.xy % 4 == 0)) three.write(mean(src, p, 4), p.xy / 4, p.z);\n"
"    if (levels > 3 && all(p.xy % 8 == 0)) four.write(mean(src, p, 8), p.xy / 8, p.z);\n"
"}\n";

static id<MTLDevice> device;
static id<MTLLibrary> library;
static id<MTLCommandQueue> queue;

static BOOL run(NSString *name, NSArray<id<MTLTexture>> *textures, uint32_t value, MTLSize grid) {
    NSError *error = nil;
    id<MTLComputePipelineState> state = [device newComputePipelineStateWithFunction:[library newFunctionWithName:name] error:&error];
    if (!state) { printf("%s: %s\n", name.UTF8String, error.description.UTF8String); return NO; }
    id<MTLCommandBuffer> commands = [queue commandBuffer];
    id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
    [encoder setComputePipelineState:state];
    for (NSUInteger i = 0; i < textures.count; ++i) [encoder setTexture:textures[i] atIndex:i];
    [encoder setBytes:&value length:sizeof value atIndex:0];
    [encoder dispatchThreads:grid threadsPerThreadgroup:MTLSizeMake(4, 4, 1)];
    [encoder endEncoding];
    [commands commit];
    [commands waitUntilCompleted];
    if (commands.error) printf("%s: %s\n", name.UTF8String, commands.error.description.UTF8String);
    return !commands.error;
}

static id<MTLTexture> cube(MTLPixelFormat format, NSUInteger size, BOOL mips, NSUInteger count) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor textureCubeDescriptorWithPixelFormat:format size:size mipmapped:mips];
    if (count) { d.textureType = MTLTextureTypeCubeArray; d.arrayLength = count; }
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsagePixelFormatView;
    d.storageMode = MTLStorageModeShared;
    return [device newTextureWithDescriptor:d];
}

int main(void) {
    @autoreleasepool {
        device = MTLCreateSystemDefaultDevice();
        queue = [device newCommandQueue];
        NSError *error = nil;
        library = [device newLibraryWithSource:source options:nil error:&error];
        if (!library) { printf("library: %s\n", error.description.UTF8String); return 1; }
        unsigned wrong = 0;
        // Each level of each face through the lod argument, given at run time.
        id<MTLTexture> t = cube(MTLPixelFormatRGBA8Unorm, 8, YES, 0);
        for (uint32_t lod = 0; lod < 4; ++lod)
            if (!run(@"fill", @[t], lod, MTLSizeMake(8 >> lod, 8 >> lod, 6))) return 2;
        for (unsigned lod = 0; lod < 4; ++lod) for (unsigned face = 0; face < 6; ++face) {
            const unsigned size = 8 >> lod;
            uint8_t got[8][8][4] = {};
            [t getBytes:got bytesPerRow:32 bytesPerImage:0 fromRegion:MTLRegionMake2D(0, 0, size, size) mipmapLevel:lod slice:face];
            for (unsigned y = 0; y < size; ++y) for (unsigned x = 0; x < size; ++x)
                if (got[y][x][0] != face * 40 + lod || got[y][x][1] != x * 16 || got[y][x][2] != y * 16 || got[y][x][3] != size) {
                    if (!wrong++) printf("level %u face %u at %u,%u: %u %u %u %u\n", lod, face, x, y, got[y][x][0], got[y][x][1], got[y][x][2], got[y][x][3]);
                }
        }
        printf("levels of a cube: %u wrong\n", wrong);
        // A constant level with 16-bit coordinates; the other levels stay.
        if (!run(@"second", @[t], 0, MTLSizeMake(4, 4, 6))) return 3;
        for (unsigned face = 0; face < 6; ++face) {
            uint8_t got[4][4][4], first[8][8][4];
            [t getBytes:got bytesPerRow:16 bytesPerImage:0 fromRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:1 slice:face];
            [t getBytes:first bytesPerRow:32 bytesPerImage:0 fromRegion:MTLRegionMake2D(0, 0, 8, 8) mipmapLevel:0 slice:face];
            for (unsigned y = 0; y < 4; ++y) for (unsigned x = 0; x < 4; ++x)
                wrong += got[y][x][0] != face || got[y][x][1] != x || got[y][x][2] != y || got[y][x][3] != 9 || first[y][x][0] != face * 40;
        }
        printf("a constant level: %u wrong\n", wrong);
        // A cube array: slice = cube * 6 + face.
        id<MTLTexture> a = cube(MTLPixelFormatRGBA32Uint, 4, NO, 3);
        if (!run(@"array", @[a], 0, MTLSizeMake(4, 4, 18))) return 4;
        for (unsigned slice = 0; slice < 18; ++slice) {
            uint32_t got[4][4][4];
            [a getBytes:got bytesPerRow:64 bytesPerImage:0 fromRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 slice:slice];
            for (unsigned y = 0; y < 4; ++y) for (unsigned x = 0; x < 4; ++x)
                wrong += got[y][x][0] != slice || got[y][x][1] != x || got[y][x][2] != y || got[y][x][3] != 3;
        }
        printf("a cube array: %u wrong\n", wrong);
        // A view of the middle cube alone, read and written in one kernel.
        id<MTLTexture> r = cube(MTLPixelFormatR32Uint, 4, NO, 3);
        for (unsigned slice = 0; slice < 18; ++slice) {
            uint32_t in[4][4];
            for (unsigned i = 0; i < 16; ++i) in[i / 4][i % 4] = slice * 100 + i;
            [r replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 slice:slice withBytes:in bytesPerRow:16 bytesPerImage:0];
        }
        id<MTLTexture> middle = [r newTextureViewWithPixelFormat:MTLPixelFormatR32Uint textureType:MTLTextureTypeCube
                                                         levels:NSMakeRange(0, 1) slices:NSMakeRange(6, 6)];
        if (!middle || !run(@"twice", @[middle], 0, MTLSizeMake(4, 4, 6))) return 5;
        for (unsigned slice = 0; slice < 18; ++slice) {
            uint32_t got[4][4];
            [r getBytes:got bytesPerRow:16 bytesPerImage:0 fromRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 slice:slice];
            for (unsigned i = 0; i < 16; ++i) {
                const unsigned before = slice * 100 + i, want = slice / 6 == 1 ? before * 2 + 1 : before;
                wrong += got[i / 4][i % 4] != want;
            }
        }
        printf("a read_write view of one cube: %u wrong\n", wrong);
        // The mip chain: 16 texels have four more levels, 8 texels three, so
        // that the last texture argument has nothing bound.
        for (unsigned size = 16; size >= 8; size /= 2) {
            const uint32_t levels = size == 16 ? 4 : 3;
            id<MTLTexture> m = cube(MTLPixelFormatRGBA8Unorm, size, YES, 0);
            static uint8_t in[6][16][16][4];
            srandom(size);
            for (unsigned face = 0; face < 6; ++face) {
                for (unsigned y = 0; y < size; ++y) for (unsigned x = 0; x < size; ++x) for (unsigned c = 0; c < 4; ++c)
                    in[face][y][x][c] = (uint8_t)(random() >> 8);
                [m replaceRegion:MTLRegionMake2D(0, 0, size, size) mipmapLevel:0 slice:face withBytes:in[face] bytesPerRow:64 bytesPerImage:0];
            }
            NSMutableArray *views = [NSMutableArray array];
            for (uint32_t k = 0; k <= levels; ++k)
                [views addObject:[m newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm textureType:MTLTextureTypeCube
                                                           levels:NSMakeRange(k, 1) slices:NSMakeRange(0, 6)]];
            // As ANGLE binds it: the whole chain for reading, although the
            // kernel writes the levels after the first one.
            if (size == 16) views[0] = m;
            if (!run(@"reduce", views, levels, MTLSizeMake(size / 2, size / 2, 6))) return 6;
            unsigned worst = 0;
            for (unsigned k = 1; k <= levels; ++k) for (unsigned face = 0; face < 6; ++face) {
                const unsigned n = size >> k, step = 1u << k;
                uint8_t got[8][8][4];
                [m getBytes:got bytesPerRow:32 bytesPerImage:0 fromRegion:MTLRegionMake2D(0, 0, n, n) mipmapLevel:k slice:face];
                for (unsigned y = 0; y < n; ++y) for (unsigned x = 0; x < n; ++x) for (unsigned c = 0; c < 4; ++c) {
                    unsigned sum = 0;
                    for (unsigned j = 0; j < step * step; ++j) sum += in[face][y * step + j / step][x * step + j % step][c];
                    const int off = abs((int)got[y][x][c] - (int)((sum + step * step / 2) / (step * step)));
                    if ((unsigned)off > worst) worst = (unsigned)off;
                }
            }
            printf("mip chain of %u texels: off by %u of 255 at most\n", size, worst);
            wrong += worst > 1;
        }
        printf("cube texture writes %s\n", wrong ? "FAILED" : "passed");
        return wrong ? 7 : 0;
    }
}
