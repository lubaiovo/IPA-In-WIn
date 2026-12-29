// Compare every lane with the CPU, including both signed and unsigned high products.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdint.h>
#include <stdio.h>
#include <stddef.h>

static NSString *const source =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "struct InRec { uint n; ulong x; ulong3 v; uint tag; };\n"
     "struct OutRec { uint tag; long3 a[2]; ulong value[9]; };\n"
     "kernel void integers(const device InRec *src [[buffer(0)]], device OutRec *dst [[buffer(1)]],\n"
     "                     uint i [[thread_position_in_grid]]) {\n"
     "    ulong x = src[i].x; uint n = src[i].n; long y = long(x);\n"
     "    ulong3 v = src[i].v; long3 a = long3(v);\n"
     "    dst[i].tag = src[i].tag;\n"
     "    dst[i].a[0] = a >> n; dst[i].a[1] = long3(v << n);\n"
     "    dst[i].value[0] = x >> n; dst[i].value[1] = x << n;\n"
     "    dst[i].value[2] = ulong(y >> n);\n"
     "    dst[i].value[3] = ulong(long(int(x))); dst[i].value[4] = ulong(uint(x));\n"
     "    dst[i].value[5] = x / v.y; dst[i].value[6] = x % v.y;\n"
     "    dst[i].value[7] = ulong(y / a.y); dst[i].value[8] = ulong(y % a.y);\n"
     "}\n";

typedef struct { uint32_t n; uint64_t x; uint8_t pad[16]; uint64_t v[4]; uint32_t tag; uint8_t tail[28]; } Input;
typedef struct { uint32_t tag; uint8_t pad[28]; uint64_t a[2][4]; uint64_t value[9]; uint8_t tail[24]; } Output;
_Static_assert(sizeof(Input)==96 && sizeof(Output)==192,"Metal layout");

int main(void) {
    @autoreleasepool {
        const uint64_t edge[] = {0, 1, UINT64_MAX, 1ull << 63, INT64_MAX, 1ull << 32, 0xffffffff, 0xffff000080000001};
        const unsigned shifts[] = {0,31,32,63,64,65,129,UINT32_MAX};
        Input data[64] = {};
        for (unsigned i=0;i<64;++i) {
            data[i].n = shifts[i/8];
            data[i].x = edge[i%8];
            data[i].v[0] = ~edge[i%8];
            data[i].v[1] = i<8 ? (i==3 ? UINT64_MAX : 0) : edge[(i/8)%8];
            data[i].v[2] = edge[i/8];
            data[i].tag = 123+i;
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
        [encoder dispatchThreadgroups:MTLSizeMake(8, 1, 1) threadsPerThreadgroup:MTLSizeMake(8, 1, 1)];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        if (commands.status != MTLCommandBufferStatusCompleted || !output.contents) return 2;
        const Output *values = output.contents;
        int failures = 0;
        for (int i=0;i<64;++i) {
            const Output *got = values+i;
            const unsigned n = data[i].n & 63;
            const uint64_t x = data[i].x, d = data[i].v[1];
            const int64_t y = x, z = d;
            if (got->tag != data[i].tag) return printf("layout failure %d\n",i),4;
            uint64_t want[9] = {x>>n,x<<n,(uint64_t)(y>>n),(uint64_t)(int64_t)(int32_t)x,(uint32_t)x};
            int count=5;
            if (d) {
                want[5]=x/d; want[6]=x%d;
                count=7;
                if (y!=INT64_MIN || z!=-1) {
                    want[7]=y/z; want[8]=y%z; count=9;
                }
            }
            for (int j=0;j<count;++j) if (got->value[j]!=want[j]) {
                if (failures++<10) printf("bad i=%d op=%d got=%llx want=%llx\n",i,j,got->value[j],want[j]);
            }
            for (int j=0;j<3;++j) {
                uint64_t v=data[i].v[j];
                if (got->a[0][j]!=(uint64_t)((int64_t)v>>n) || got->a[1][j]!=(v<<n)) {
                    if (failures++<10) printf("vector i=%d j=%d got=%llx %llx\n",i,j,got->a[0][j],got->a[1][j]);
                }
            }
        }
        printf("64 records failures=%d\n",failures);
        return failures != 0;
    }
}
