// The 64-bit integer rules of Metal's LP64 model, each expression compiled by
// both the shader compiler and the CPU's. MSL masks a shift amount, C does not.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef unsigned long U64;
// Same text on both sides.
#define SAME(X) \
    X(a < u) X(a < b) X(a > i) X(u > a) X(x > u) X(a + u) X(a - u) X(a * i) X(x * u) X(i + u) \
    X(a / 7) X(a % 5) X(a / (u | 1)) X(x / (y | 1)) X(x % (y | 1)) X(i / long(7)) \
    X(long(i)) X(long(u)) X(ulong(i)) X(uint(x)) X(int(a)) X(long(int(x))) X(-a) X(~x) X(!x) X(bool(x)) \
    X(a > b ? x : y) X(a > b ? long(u) : a) X(x & u) X(x | i) X(x ^ 0xffffffff00000000ul) \
    X(x + 4294967296) X(a + 0x80000000) X((x >> 32) + (y & 0xfffffffful)) X((x << 63) >> 1) X((a >> 63) & y)
// Metal text, then the same on the CPU.
#define EACH(X) \
    X(x << n, x << (n & 63)) X(x >> n, x >> (n & 63)) X(a >> n, a >> (n & 63)) \
    X(x << y, x << (y & 63)) X(a >> b, a >> (b & 63)) \
    X(u << ulong(n), u << (n & 31)) X(u >> ulong(n), u >> (n & 31)) X(i >> ulong(n), i >> (n & 31)) \
    X(1ul << n, 1ul << (n & 63)) X(~0l << n, ~0ul << (n & 63)) X(ulong(u) << n, (U64)u << (n & 63)) \
    X(min(x, y), x < y ? x : y) X(max(a, b), a > b ? a : b) X(min(a, b), a < b ? a : b) \
    X(abs(a), a < 0 ? 0 - (U64)a : (U64)a) X(clamp(x, y, y | 1023), x < y ? y : x > (y | 1023) ? y | 1023 : x) \
    X(popcount(x), __builtin_popcountl(x)) X(clz(x), x ? __builtin_clzl(x) : 64) X(ctz(a), a ? __builtin_ctzl(a) : 64) \
    X(clz(u), u ? __builtin_clz(u) : 32) X(rotate(x, ulong(n)), turn(x, n)) X(mulhi(x, y), high(x, y)) \
    X(mulhi(a, b), (__int128)a * b >> 64) X(select(x, y, a < b), a < b ? y : x) \
    X(as_type<ulong>(as_type<uint2>(x)), x) X(as_type<uint2>(x).y, x >> 32)
// Forms that only the AIR path takes.
#define MORE(X) \
    X(clz(ushort(x)), (uint16_t)x ? __builtin_clz((uint16_t)x) - 16 : 16) X(long(short(x)), (int16_t)x) X(long(char(x)), (int8_t)x) \
    X(ulong(uchar(x)), (uint8_t)x) X(ulong(short(x)), (U64)(int16_t)x) \
    X(extract_bits(x, n & 31, 33), x >> (n & 31) & 0x1ffffffffull) X(extract_bits(a, n & 31, 33), (int64_t)(x << (31 - (n & 31))) >> 31) \
    X(extract_bits(x, 0u, 64u), x) X(extract_bits(a, n & 63, 0u), 0) \
    X(insert_bits(x, y, n & 31, 33), (x & ~(0x1ffffffffull << (n & 31))) | (y & 0x1ffffffffull) << (n & 31)) \
    X(insert_bits(x, y, 0u, 64u), y) X(absdiff(a, b), a > b ? (U64)a - b : (U64)b - a) \
    X(hadd(a, b), ((__int128)a + b) >> 1) X(rhadd(x, y), ((unsigned __int128)x + y + 1) >> 1) X(reverse_bits(reverse_bits(x)), x) \
    X(as_type<ulong>(as_type<ushort4>(x).wzyx), x >> 48 | (x >> 16 & 0xffff0000) | (x & 0xffff0000) << 16 | x << 48) \
    X(kTable[n & 3], kTable[n & 3]) X(scratch(x, n), scratch(x, n)) X(pick(x), pick(x)) \
    X(as_type<uint>(float(x)), bits(x)) X(as_type<uint>(float(a)), bits(a)) \
    X(ulong(float(x >> 8)), (U64)(float)(x >> 8)) X(long(float(a >> 8)), (long)(float)(a >> 8))

#define HELPERS \
    constant ulong kTable[4] = {1ul << 40, 0xfedcba9876543210ul, 5ul, ~0ul}; \
    static ulong scratch(ulong x, uint n) { \
        ulong s[5]; for (ulong k = 0; k < 5; ++k) s[k] = x * (k + 0x100000001ul); \
        ulong r = 0; for (long k = 4; k >= 0; --k) r = r * 31 + s[(k + n) % 5]; return r; } \
    static ulong pick(ulong x) { \
        switch (x) { case 1: return 11; case 0x100000000ul: return 12; case 0xfffffffffffffffful: return 13; default: return x >> 1; } }

typedef struct { uint64_t x, y; int32_t i; uint32_t u, n, pad; } Input;
enum { kRecords = 256, kMax = 128 };
#define TEXT(...) #__VA_ARGS__
#define TEXT_OF(...) TEXT(__VA_ARGS__)

#define NAME_ONE(e) #e,
#define NAME_TWO(e, c) #e,
static const char *names[] = { SAME(NAME_ONE) EACH(NAME_TWO) MORE(NAME_TWO) };

static uint64_t turn(uint64_t x, unsigned n) { n &= 63; return n ? x << n | x >> (64 - n) : x; }
static uint64_t high(uint64_t x, uint64_t y) { return (unsigned __int128)x * y >> 64; }
#define bits(v) ({ float f = (float)(v); uint32_t w; memcpy(&w, &f, 4); w; })
#define constant static const
#define ulong U64
HELPERS
#undef ulong
#undef constant

static void expect(const Input *p, uint64_t *out) {
    typedef unsigned long ulong;
    const uint64_t x0 = p->x, y0 = p->y;
    const ulong x = x0, y = y0;
    const long a = (long)x, b = (long)y;
    const int i = p->i;
    const uint u = p->u, n = p->n;
#define long(v) ((long)(v))
#define ulong(v) ((ulong)(v))
#define uint(v) ((unsigned)(v))
#define int(v) ((int)(v))
#undef bool
#define bool(v) ((_Bool)(v))
#define ONE(e) *out++ = (uint64_t)(e);
#define TWO(e, c) *out++ = (uint64_t)(c);
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wsign-compare"
    SAME(ONE) EACH(TWO) MORE(TWO)
#pragma clang diagnostic pop
#undef long
#undef ulong
#undef uint
#undef int
#undef bool
#define bool _Bool
}

int main(void) {
    @autoreleasepool {
        const BOOL direct = getenv("IPA_METAL_SOURCE_TRANSLATOR") != NULL; // not every form
        const int all = sizeof(names) / sizeof(*names);
#define COUNT_TWO(e, c) + 1
        const int count = direct ? all - (0 MORE(COUNT_TWO)) : all;
        NSMutableString *source = [@"#include <metal_stdlib>\nusing namespace metal;\n"
            "struct Input { ulong x; ulong y; int i; uint u; uint n; uint pad; };\n" mutableCopy];
        if (!direct) [source appendString:@TEXT_OF(HELPERS)];
        [source appendString:@"\nkernel void rules(const device Input *src [[buffer(0)]], device ulong *dst [[buffer(1)]],\n"
            "uint row [[thread_position_in_grid]]) {\n"
            "ulong x = src[row].x; ulong y = src[row].y; long a = long(x); long b = long(y);\n"
            "int i = src[row].i; uint u = src[row].u; uint n = src[row].n;\n"];
        for (int k = 0; k < count; ++k)
            [source appendFormat:@"dst[row * %d + %d] = ulong(%s);\n", kMax, k, names[k]];
        [source appendString:@"}\n"];

        const uint64_t edge[] = {0, 1, UINT64_MAX, 1ull << 63, INT64_MAX, 1ull << 32, 0xffffffff, 0xffff000080000001,
            0x8000000080000000, 0x0000000100000001, 0x4000008000000001, 0x0123456789abcdef, 0xfffffffffffffff9, 0x1000001, 0x7fffff80, 0x20000040000001};
        const uint32_t shifts[] = {0, 1, 31, 32, 33, 63, 64, 65};
        Input data[kRecords];
        for (int k = 0; k < kRecords; ++k)
            data[k] = (Input){edge[k % 16], edge[(k / 16 + k) % 16], (int32_t)edge[(k * 7 + 3) % 16], (uint32_t)edge[(k * 5 + 2) % 16], shifts[(k * 3 + k / 16) % 8], 0};
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
        if (!library) return printf("library %s\n", error.localizedDescription.UTF8String), 1;
        id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"rules"] error:&error];
        if (!pipeline) return printf("pipeline %s\n", error.localizedDescription.UTF8String), 1;
        id<MTLBuffer> input = [device newBufferWithBytes:data length:sizeof(data) options:0];
        id<MTLBuffer> output = [device newBufferWithLength:kRecords * kMax * 8 options:0];
        id<MTLCommandBuffer> commands = [[device newCommandQueue] commandBuffer];
        id<MTLComputeCommandEncoder> encoder = [commands computeCommandEncoder];
        [encoder setComputePipelineState:pipeline];
        [encoder setBuffer:input offset:0 atIndex:0];
        [encoder setBuffer:output offset:0 atIndex:1];
        [encoder dispatchThreadgroups:MTLSizeMake(kRecords / 8, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        if (commands.status != MTLCommandBufferStatusCompleted) return 2;
        const uint64_t *got = output.contents;
        int wrong = 0;
        for (int k = 0; k < count; ++k) {
            int bad = 0;
            for (int row = 0; row < kRecords; ++row) {
                uint64_t want[kMax];
                expect(data + row, want);
                if (got[row * kMax + k] == want[k]) continue;
                if (!bad++) printf("%s: x=%llx y=%llx i=%x u=%x n=%u got=%llx want=%llx\n", names[k], data[row].x, data[row].y,
                                   data[row].i, data[row].u, data[row].n, got[row * kMax + k], want[k]);
            }
            wrong += bad != 0;
        }
        printf("%d expressions, %d records, %d wrong\n", count, kRecords, wrong);
        return wrong != 0;
    }
}
