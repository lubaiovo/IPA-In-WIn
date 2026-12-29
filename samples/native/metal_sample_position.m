// get_sample_position() and get_num_samples() of a fragment function: each
// sample of a multisample pass writes its own place in the pixel, which must be
// the device's default pattern (-[MTLDevice getDefaultSamplePositions:count:]).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <stdio.h>

static NSString *const kSource =
    @"#include <metal_stdlib>\n"
     "using namespace metal;\n"
     "vertex float4 cover(uint i [[vertex_id]]) { return float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0, 1); }\n"
     "fragment float4 place(uint sample [[sample_id]]) {\n"
     "    return float4(get_sample_position(sample), float(sample), float(get_num_samples()));\n"
     "}\n"
     "kernel void collect(texture2d_ms<float> drawn [[texture(0)]], device float4 *out [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
     "    out[i] = drawn.read(uint2(1, 1), i);\n"
     "}\n";

@protocol Positions
- (void)getDefaultSamplePositions:(MTLSamplePosition *)positions count:(NSUInteger)count;
@end

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:kSource options:nil error:&error];
        if (!library) { printf("FAIL library %s\n", error.localizedDescription.UTF8String); return 1; }
        id<MTLComputePipelineState> collect = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"collect"] error:&error];
        for (NSUInteger samples = 2; samples <= 4; samples *= 2) {
            MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
            d.vertexFunction = [library newFunctionWithName:@"cover"];
            d.fragmentFunction = [library newFunctionWithName:@"place"];
            d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA32Float;
            d.rasterSampleCount = samples;
            id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:d error:&error];
            if (!pipeline) { printf("FAIL pipeline %s\n", error.localizedDescription.UTF8String); return 1; }
            MTLTextureDescriptor *t = [MTLTextureDescriptor new];
            t.textureType = MTLTextureType2DMultisample;
            t.pixelFormat = MTLPixelFormatRGBA32Float;
            t.width = t.height = 4;
            t.sampleCount = samples;
            t.storageMode = MTLStorageModePrivate;
            t.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
            id<MTLTexture> target = [device newTextureWithDescriptor:t];
            id<MTLBuffer> out = [device newBufferWithLength:16 * samples options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> commands = [queue commandBuffer];
            MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = target;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> render = [commands renderCommandEncoderWithDescriptor:pass];
            [render setRenderPipelineState:pipeline];
            [render drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [render endEncoding];
            id<MTLComputeCommandEncoder> compute = [commands computeCommandEncoder];
            [compute setComputePipelineState:collect];
            [compute setTexture:target atIndex:0];
            [compute setBuffer:out offset:0 atIndex:0];
            [compute dispatchThreads:MTLSizeMake(samples, 1, 1) threadsPerThreadgroup:MTLSizeMake(1, 1, 1)];
            [compute endEncoding];
            [commands commit];
            [commands waitUntilCompleted];
            MTLSamplePosition expected[4];
            [(id<Positions>)device getDefaultSamplePositions:expected count:samples];
            const float *got = out.contents;
            for (NSUInteger i = 0; i < samples; ++i, got += 4) {
                printf("%lu samples: %lu at %.4f %.4f, %.0f of %.0f\n", (unsigned long)samples, (unsigned long)i, got[0], got[1], got[2], got[3]);
                if (fabsf(got[0] - expected[i].x) > 1e-4f || fabsf(got[1] - expected[i].y) > 1e-4f || got[2] != i || got[3] != samples) {
                    printf("FAIL sample position\n");
                    return 1;
                }
            }
        }
        puts("PASS sample positions");
    }
    return 0;
}
