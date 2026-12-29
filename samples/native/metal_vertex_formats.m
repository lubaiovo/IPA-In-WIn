// Every public MTLVertexFormat, read by a vertex function as floating point or
// as whole numbers. Each vertex begins one lane into its record and records
// follow without padding, so that data of 8 and 16 bits sits at odd places, and
// the last one ends with the buffer. Each format is read per vertex (from
// vertex 3 on), per instance with a step rate of 2 (from base instance 1 on)
// and as a constant.
#import <Metal/Metal.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { UC, SC, UCN, SCN, US, SS, USN, SSN, HF, FL, SI, UI, SPN, UPN, BGRA, F11, E5 };
static int family(int f, int *lanes) {
    *lanes = f <= 27 ? (f - 1) % 3 + 2 : f <= 39 ? f % 4 + 1 : f <= 42 ? 4 : f <= 53 ? 1 : 3;
    if (f <= 27) return (f - 1) / 3;
    if (f <= 39) return FL + (f - 28) / 4;
    if (f <= 42) return SPN + f - 40;
    return f <= 53 ? f - 45 : F11 + f - 54;
}
static int laneSize(int kind) { return kind < US ? 1 : kind < FL ? 2 : 4; }
static int sizeOf(int kind, int lanes) { return kind >= SPN ? 4 : lanes * laneSize(kind); }
static double small(unsigned bits, int mantissa) { // unsigned floating point with 5 bits of exponent
    const int e = bits >> mantissa, m = bits & ((1 << mantissa) - 1);
    return e ? ldexp(1 + m / (double)(1 << mantissa), e - 15) : ldexp(m, -14 - mantissa);
}
static double lane(int kind, const unsigned char *p, int k) {
    short s; unsigned short us; int i; unsigned u = 0; float f; __fp16 h;
    if (kind >= FL) memcpy(&u, p + (kind >= SPN ? 0 : 4 * k), 4);
    switch (kind) {
    case UC: return p[k];
    case SC: return (signed char)p[k];
    case UCN: return p[k] / 255.0;
    case SCN: return fmax((signed char)p[k] / 127.0, -1);
    case US: memcpy(&us, p + 2 * k, 2); return us;
    case SS: memcpy(&s, p + 2 * k, 2); return s;
    case USN: memcpy(&us, p + 2 * k, 2); return us / 65535.0;
    case SSN: memcpy(&s, p + 2 * k, 2); return fmax(s / 32767.0, -1);
    case HF: memcpy(&h, p + 2 * k, 2); return h;
    case FL: memcpy(&f, &u, 4); return f;
    case SI: memcpy(&i, &u, 4); return i;
    case UI: return u;
    case SPN: { const int w = k < 3 ? 10 : 2; return fmax(((int)(u << (32 - 10 * k - w)) >> (32 - w)) / (double)((1 << (w - 1)) - 1), -1); }
    case UPN: { const int w = k < 3 ? 10 : 2; return (u >> 10 * k & ((1u << w) - 1)) / (double)((1u << w) - 1); }
    case BGRA: return p[k == 3 ? 3 : 2 - k] / 255.0;
    case F11: return k < 2 ? small(u >> 11 * k & 0x7ff, 6) : small(u >> 22, 5);
    default: return ldexp(u >> 9 * k & 511, (int)(u >> 27) - 24);
    }
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        NSError *error = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\n"
            "struct R { float4 at [[position]]; float size [[point_size]]; float4 seen [[flat]]; };\n"
            "template <typename T> struct I { T value [[attribute(5)]]; };\n"
            "R make(float4 seen, uint n) { return {float4((n + 0.5) / 4 - 1, 0, 0, 1), 1, seen}; }\n"
            "vertex R real(I<float4> in [[stage_in]], uint v [[vertex_id]], uint i [[instance_id]]) { return make(in.value, v - 3 + i - 1); }\n"
            "vertex R whole(I<int4> in [[stage_in]], uint v [[vertex_id]], uint i [[instance_id]]) { return make(float4(in.value), v - 3 + i - 1); }\n"
            "vertex R count(I<uint4> in [[stage_in]], uint v [[vertex_id]], uint i [[instance_id]]) { return make(float4(in.value), v - 3 + i - 1); }\n"
            "fragment float4 show(R in [[stage_in]]) { return in.seen; }\n" options:nil error:&error];
        if (!lib) { printf("library: %s\n", error.localizedDescription.UTF8String); return 1; }
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA32Float width:8 height:1 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget;
        td.storageMode = MTLStorageModeShared;
        int wrong = 0, checked = 0;
        for (int f = 1; f <= 55; ++f) for (int step = 0; step < 3; ++step) {
            if (f == 43 || f == 44) continue; // not public
            int lanes;
            const int kind = family(f, &lanes), size = sizeOf(kind, lanes), offset = kind >= SPN ? 4 : laneSize(kind), stride = offset + size;
            unsigned char data[20 * 7];
            for (int k = 0; k < (int)sizeof data; ++k) data[k] = (unsigned char)(k * 73 + 29 * f + 5);
            for (int k = 0; kind == FL && k < 35; ++k) { const float x = k * 1.25f - 9; memcpy(data + 4 * k, &x, 4); }
            for (int k = 0; kind == HF && k < 70; ++k) { const __fp16 x = k * 1.25f - 9; memcpy(data + 2 * k, &x, 2); }
            for (int k = 0; kind == F11 && k < 35; ++k) { const unsigned x = (0x3c0 + k * 9) | (0x380 + k * 5) << 11 | (0x1e0 + k * 3u) << 22; memcpy(data + 4 * k, &x, 4); }
            MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
            const BOOL plain = kind == UC || kind == SC || kind == US || kind == SS || kind == SI || kind == UI;
            d.vertexFunction = [lib newFunctionWithName:!plain ? @"real" : kind == UC || kind == US || kind == UI ? @"count" : @"whole"];
            d.fragmentFunction = [lib newFunctionWithName:@"show"];
            d.colorAttachments[0].pixelFormat = td.pixelFormat;
            d.inputPrimitiveTopology = MTLPrimitiveTopologyClassPoint;
            d.vertexDescriptor.attributes[5].format = (MTLVertexFormat)f;
            d.vertexDescriptor.attributes[5].bufferIndex = 2;
            d.vertexDescriptor.attributes[5].offset = (NSUInteger)offset;
            d.vertexDescriptor.layouts[2].stride = (NSUInteger)stride;
            d.vertexDescriptor.layouts[2].stepFunction = step == 0 ? MTLVertexStepFunctionPerVertex : step == 1 ? MTLVertexStepFunctionPerInstance : MTLVertexStepFunctionConstant;
            d.vertexDescriptor.layouts[2].stepRate = step == 0 ? 1 : step == 1 ? 2 : 0;
            id<MTLRenderPipelineState> state = [dev newRenderPipelineStateWithDescriptor:d error:&error];
            if (!state) { printf("format %d: %s\n", f, error.localizedDescription.UTF8String); return 1; }
            const int records = step == 0 ? 7 : step == 1 ? 3 : 1; // of the last vertex or instance that is read
            id<MTLBuffer> buffer = [dev newBufferWithBytes:data length:(NSUInteger)(records * stride) options:MTLResourceStorageModeShared];
            id<MTLTexture> target = [dev newTextureWithDescriptor:td];
            MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = target;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLCommandBuffer> commands = [queue commandBuffer];
            id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
            [encoder setRenderPipelineState:state];
            [encoder setVertexBuffer:buffer offset:0 atIndex:2];
            if (step == 1) [encoder drawPrimitives:MTLPrimitiveTypePoint vertexStart:3 vertexCount:1 instanceCount:4 baseInstance:1];
            else [encoder drawPrimitives:MTLPrimitiveTypePoint vertexStart:3 vertexCount:4 instanceCount:1 baseInstance:1];
            [encoder endEncoding];
            [commands commit];
            [commands waitUntilCompleted];
            float seen[8][4];
            [target getBytes:seen bytesPerRow:sizeof seen fromRegion:MTLRegionMake2D(0, 0, 8, 1) mipmapLevel:0];
            for (int n = 0; n < 4; ++n) {
                // Instances 0..3 of a draw from base instance 1: the base comes on top of the number divided by the rate.
                const unsigned char *p = data + stride * (step == 0 ? 3 + n : step == 1 ? 1 + n / 2 : 0) + offset;
                for (int k = 0; k < 4; ++k) {
                    const double want = k < lanes ? lane(kind, p, k) : k == 3;
                    ++checked;
                    if (fabs(seen[n][k] - (float)want) <= fabs(want) * 1e-6 + 1e-7) continue;
                    if (++wrong <= 24) printf("format %d step %d vertex %d lane %d: %.9g instead of %.9g\n", f, step, n, k, seen[n][k], want);
                }
            }
        }
        printf("%d of %d lanes wrong\n", wrong, checked);
        if (wrong) return 1;
        printf("PASS vertex formats\n");
        return 0;
    }
}
