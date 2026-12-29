#import <Metal/Metal.h>
#import <MetalPerformanceShaders/MetalPerformanceShaders.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    float d[12][14];
    __fp16 f[10][11];
} Output;

// The dimensions select 21D61 Winograd. A non-power-of-two height
// catches point samples rounded to the preceding row at pixel boundaries.
static int convolution(id<MTLDevice> device, id<MTLCommandQueue> queue) {
    enum { width = 32, height = 24, channels = 32 };
    static __fp16 src[height][width][channels], dst[height][width][channels];
    static float weights[channels][3][3][channels];
    for (int c = 0; c < channels; ++c) {
        weights[c][1][1][(c * 3 + 1) % channels] = 1;
        weights[c][0][0][(c * 7 + 5) % channels] = -2;
        for (int y = 0; y < height; ++y)
            for (int x = 0; x < width; ++x)
                src[y][x][c] = (((y * width + x) * channels + c) * 13 % 41) - 19;
    }
    MPSImageDescriptor *desc = [MPSImageDescriptor imageDescriptorWithChannelFormat:MPSImageFeatureChannelFormatFloat16
        width:width height:height featureChannels:channels];
    desc.storageMode = MTLStorageModeShared;
    MPSImage *input = [[MPSImage alloc] initWithDevice:device imageDescriptor:desc];
    MPSImage *output = [[MPSImage alloc] initWithDevice:device imageDescriptor:desc];
    [input writeBytes:src dataLayout:MPSDataLayoutHeightxWidthxFeatureChannels imageIndex:0];
    MPSCNNConvolutionDescriptor *conv = [MPSCNNConvolutionDescriptor cnnConvolutionDescriptorWithKernelWidth:3
        kernelHeight:3 inputFeatureChannels:channels outputFeatureChannels:channels neuronFilter:nil];
    MPSCNNConvolution *f = [[MPSCNNConvolution alloc] initWithDevice:device convolutionDescriptor:conv
        kernelWeights:&weights[0][0][0][0] biasTerms:NULL flags:0];
    f.offset = (MPSOffset){0,0,0};
    id<MTLCommandBuffer> command = [queue commandBuffer];
    [f encodeToCommandBuffer:command sourceImage:input destinationImage:output];
    [command commit];
    [command waitUntilCompleted];
    if (command.status != MTLCommandBufferStatusCompleted) return 13;
    [output readBytes:dst dataLayout:MPSDataLayoutHeightxWidthxFeatureChannels imageIndex:0];
    for (int y = 0; y < height; ++y) for (int x = 0; x < width; ++x) {
        for (int c = 0; c < channels; ++c) {
            float expected = src[y][x][(c * 3 + 1) % channels];
            if (x && y) expected -= 2 * src[y-1][x-1][(c * 7 + 5) % channels];
            if (dst[y][x][c] != expected) {
                printf("convolution %d,%d,%d got %g expected %g\n", x,y,c,(double)dst[y][x][c],expected);
                return 14;
            }
        }
    }
    puts("convolution ok");
    return 0;
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLLibrary> library = [device newDefaultLibrary];
        id<MTLCommandQueue> queue = [device newCommandQueue];
        if (!library || !queue) return 1;
        __fp16 a[10][15];
        float b[10][13];
        for (int r = 0; r < 10; ++r) {
            for (int x = 0; x < 15; ++x) a[r][x] = (r * 7 + x * 3) % 19 - 8;
            for (int x = 0; x < 13; ++x) b[r][x] = (r * 5 - x * 2) % 13;
        }
        id<MTLBuffer> left = [device newBufferWithBytes:a length:sizeof a options:MTLResourceStorageModeShared];
        id<MTLBuffer> right = [device newBufferWithBytes:b length:sizeof b options:MTLResourceStorageModeShared];
        id<MTLBuffer> output = [device newBufferWithLength:sizeof(Output) options:MTLResourceStorageModeShared];
        if (!left || !right || !output) return 2;
        NSError *error = nil;
        id<MTLFunction> function = [library newFunctionWithName:@"tiles"];
        id<MTLComputePipelineState> pipeline = [device newComputePipelineStateWithFunction:function error:&error];
        if (!pipeline) { printf("pipeline %s\n", error.localizedDescription.UTF8String); return 3; }
        Output expected;
        memset(&expected, 0xa5, sizeof expected);
        for (int r = 0; r < 8; ++r) {
            for (int x = 0; x < 8; ++x) {
                float d = r == x ? 3 : 0, f = 0;
                for (int k = 0; k < 8; ++k) {
                    if (r && k < 7) d += a[k + 3][r - 1] * b[k + 2][x + 3];
                    f += b[r + 2][k + 3] * 2;
                }
                expected.d[x + 3][r + 1] = d;
                expected.f[r + 1][x + 2] = f;
            }
        }
        printf("width %lu\n", (unsigned long)pipeline.threadExecutionWidth);
        fflush(stdout);
        for (unsigned n = 1; n <= 32; n *= 32) {
            memset(output.contents, 0xa5, sizeof expected);
            id<MTLCommandBuffer> command = [queue commandBuffer];
            id<MTLComputeCommandEncoder> encoder = [command computeCommandEncoder];
            [encoder setComputePipelineState:pipeline];
            [encoder setBuffer:left offset:0 atIndex:0];
            [encoder setBuffer:right offset:0 atIndex:1];
            [encoder setBuffer:output offset:0 atIndex:2];
            [encoder setThreadgroupMemoryLength:224 atIndex:0];
            [encoder dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(n,1,1)];
            [encoder endEncoding];
            [command commit];
            [command waitUntilCompleted];
            if (command.status != MTLCommandBufferStatusCompleted) return 4;
            const unsigned char *got = output.contents, *want = (const unsigned char *)&expected;
            for (unsigned i = 0; i < sizeof expected; ++i) {
                if (got[i] != want[i]) {
                    printf("threads %u byte %u got %02x expected %02x\n", n, i, got[i], want[i]);
                    return 5;
                }
            }
            printf("tile %u ok\n", n);
        }
        if (pipeline.threadExecutionWidth != 32) {
            puts("fragments require wave32");
            return 6;
        }
        function = [library newFunctionWithName:@"fragments"];
        pipeline = [device newComputePipelineStateWithFunction:function error:&error];
        if (!pipeline) { printf("pipeline %s\n", error.localizedDescription.UTF8String); return 7; }
        id<MTLCommandBuffer> command = [queue commandBuffer];
        id<MTLComputeCommandEncoder> encoder = [command computeCommandEncoder];
        [encoder setComputePipelineState:pipeline];
        [encoder setBuffer:left offset:0 atIndex:0];
        [encoder setBuffer:right offset:0 atIndex:1];
        [encoder setBuffer:output offset:0 atIndex:2];
        [encoder dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
        [encoder endEncoding];
        [command commit];
        [command waitUntilCompleted];
        if (command.status != MTLCommandBufferStatusCompleted) return 8;
        const float *got = output.contents;
        // Invert the layout from logical row/column to lane, independently
        // of the shader's thread-to-coordinate arithmetic.
        for (int r = 0; r < 8; ++r) {
            for (int x = 0; x < 8; ++x) {
                int lane = (r / 4) * 16 + (x / 4) * 8 + (r % 4) * 2 + (x % 4) / 2;
                int index = lane * 2 + x % 2;
                float sum = 0;
                for (int k = 0; k < 8; ++k) sum += a[r][k] * b[k][x];
                if (got[index] != sum + a[r][x] || got[64 + index] != sum + a[r][x] ||
                    got[128 + index] != sum + (r == x)) {
                    printf("lane %d at %d,%d product %g got %g %g %g\n",
                           lane,r,x,sum,got[index],got[64+index],got[128+index]);
                    return 9;
                }
            }
        }
        puts("fragments ok");
        function = [library newFunctionWithName:@"lanes"];
        pipeline = [device newComputePipelineStateWithFunction:function error:&error];
        if (!pipeline) { printf("pipeline %s\n", error.localizedDescription.UTF8String); return 10; }
        const unsigned width = (unsigned)pipeline.threadExecutionWidth;
        if (width < 2 || width & (width - 1)) { printf("lanes width %u\n", width); return 10; }
        output = [device newBufferWithLength:512 * 16 options:MTLResourceStorageModeShared];
        memset(output.contents, 0xff, output.length);
        command = [queue commandBuffer];
        encoder = [command computeCommandEncoder];
        [encoder setComputePipelineState:pipeline];
        [encoder setBuffer:output offset:0 atIndex:0];
        [encoder setThreadgroupMemoryLength:1024 atIndex:0];
        [encoder dispatchThreadgroups:MTLSizeMake(2,1,1) threadsPerThreadgroup:MTLSizeMake(32,4,2)];
        [encoder endEncoding];
        [command commit];
        [command waitUntilCompleted];
        if (command.status != MTLCommandBufferStatusCompleted) return 11;
        const unsigned *words = output.contents;
        for (unsigned i = 0; i < 512; ++i) {
            unsigned tid = (i / 64) * 32 + i % 32, lane = tid % width;
            const unsigned *v = words + 4 * i;
            if (v[0] != lane || v[1] != tid || v[2] != width - 1 - lane || v[3] != (tid ^ (width - 1))) {
                printf("thread %u got %u %u %u %u\n", i,v[0],v[1],v[2],v[3]);
                return 12;
            }
        }
        printf("lanes ok %u\n", width);
        return convolution(device, queue);
    }
}
