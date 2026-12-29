// Compare every lane with the CPU, including both signed and unsigned high products.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdint.h>
#include <stdio.h>
#include <stddef.h>

static NSString *const source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct Input { uint shift; ulong value; ulong2 pair; uint tag; };\n"
     "struct Options { uint tag; ulong bias; };\n"
     "struct Output { uint tag; ulong scalar; ulong2 lanes[10]; };\n"
     "kernel void integers(device const Input *src [[buffer(0)]], device Output *dst [[buffer(1)]],\n"
     "                     constant Options &cfg [[buffer(2)]], uint i [[thread_position_in_grid]]) {\n"
     "    ulong x = src[i].value;\n"
     "    ulong2 v = src[i].pair, w = ulong2(x, cfg.bias);\n"
     "    long2 s = long2(v);\n"
     "    uint n = src[i].shift;\n"
     "    dst[i].tag = src[i].tag ^ cfg.tag;\n"
     "    dst[i].scalar = (x * 0xdeadbeef12345679ul + cfg.bias) ^ (x >> n);\n"
     "    dst[i].lanes[0] = v * w + ulong2(17ul);\n"
     "    dst[i].lanes[1] = (v << n) | (v >> (64u - n));\n"
     "    dst[i].lanes[2] = ulong2(s >> n);\n"
     "    dst[i].lanes[3] = ulong2(popcount(v)) + (ulong2(clz(v)) << 16) + (ulong2(ctz(v)) << 32);\n"
     "    dst[i].lanes[4] = mulhi(v, w);\n"
     "    dst[i].lanes[5] = ulong2(mulhi(s, long2(w)));\n"
     "    dst[i].lanes[6] = select(v, w, s < long2(w));\n"
     "    dst[i].lanes[7] = ulong2(long2(int2(v))) ^ ulong2(uint2(w));\n"
     "    dst[i].lanes[8] = ulong2(long2(float2(s >> 42))) + ulong2(float2(v >> 43));\n"
     "    dst[i].lanes[9] = select(v, w, v >= w);\n"
     "}\n";

typedef uint64_t Pair __attribute__((ext_vector_type(2)));
typedef struct { uint32_t shift; uint64_t value; Pair pair; uint32_t tag; } Input;
typedef struct { uint32_t tag; uint64_t bias; } Options;
typedef struct { uint32_t tag; uint64_t scalar; Pair lanes[10]; } Output;
_Static_assert(sizeof(Input) == 48 && offsetof(Input, pair) == 16 && sizeof(Output) == 176, "Metal layout");

static int check(const Input *p, const Output *got, Options cfg) {
    uint64_t x = p->value;
    unsigned n = p->shift;
    if (got->tag != (p->tag ^ cfg.tag) || got->scalar != ((x * 0xdeadbeef12345679ull + cfg.bias) ^ (x >> n)))
        return printf("scalar/tag mismatch at %u\n", p->tag), 1;
    for (int j = 0; j < 2; ++j) {
        uint64_t v = p->pair[j], w = j ? cfg.bias : x;
        int64_t s = (int64_t)v;
        uint64_t expected[] = {
            v * w + 17, (v << n) | (v >> (64 - n)), (uint64_t)(s >> n),
            (uint64_t)__builtin_popcountll(v) + ((uint64_t)(v ? __builtin_clzll(v) : 64) << 16)
                + ((uint64_t)(v ? __builtin_ctzll(v) : 64) << 32),
            (uint64_t)(((__uint128_t)v * w) >> 64), (uint64_t)(((__int128)s * (int64_t)w) >> 64),
            s < (int64_t)w ? w : v, (uint64_t)(int64_t)(int32_t)v ^ (uint32_t)w,
            (uint64_t)(int64_t)(float)(s >> 42) + (uint64_t)(float)(v >> 43), v >= w ? w : v
        };
        for (int k = 0; k < 10; ++k)
            if (expected[k] != got->lanes[k][j])
                return printf("i=%u op=%d lane=%d got=%#llx expected=%#llx\n", p->tag, k, j, got->lanes[k][j], expected[k]), 1;
    }
    return 0;
}

int main(void) {
    @autoreleasepool {
        const uint64_t edge[] = {0, 1, UINT64_MAX, 1ull << 63, INT64_MAX, 1ull << 32, 0xffffffff, 0xffff000080000001};
        const unsigned shifts[] = {1, 31, 32, 33, 40, 47, 62, 63};
        Options cfg = {0xa55a, 0x87654321fedcba99};
        Input data[64] = {};
        for (unsigned i = 0; i < 64; ++i) {
            data[i].shift = shifts[i / 8];
            data[i].value = edge[i / 8];
            data[i].pair = (Pair){edge[i % 8], edge[(i + 3) % 8] ^ (i * 0x9e3779b97f4a7c15ull)};
            data[i].tag = i;
        }
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
        if (!library) return printf("library %s\n", error.localizedDescription.UTF8String), 1;
        id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"integers"] error:&error];
        if (!pipeline) return printf("pipeline %s\n", error.localizedDescription.UTF8String), 1;
        id<MTLBuffer> input = [device newBufferWithBytes:data length:sizeof(data) options:0];
        id<MTLBuffer> output = [device newBufferWithLength:64 * sizeof(Output) options:0];
        id<MTLCommandBuffer> commands = [[device newCommandQueue] commandBuffer];
        id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
        [encoder setComputePipelineState:pipeline];
        [encoder setBuffer:input offset:0 atIndex:0];
        [encoder setBuffer:output offset:0 atIndex:1];
        [encoder setBytes:&cfg length:sizeof(cfg) atIndex:2];
        [encoder dispatchThreadgroups:MTLSizeMake(8, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        if (commands.status != MTLCommandBufferStatusCompleted || !output.contents) return 2;
        const Output *values = output.contents;
        for (int i = 0; i < 64; ++i) if (check(data + i, values + i, cfg)) return 3;
        puts("PASS Metal int64 64 records 1280 lanes");
        return 0;
    }
}
