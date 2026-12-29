// Storage counterpart to metal_format_paths.m. One 16x16 level per
// remaining public format. Check the original bytes, including block
// payloads, before comparing GPU results. Supply a format ID to isolate it.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { N = 16, Row = 256, Bytes = N*Row };
static id<MTLDevice> device;
static id<MTLCommandQueue> queue;

static BOOL finish(id<MTLCommandBuffer> cmd) {
    [cmd commit]; [cmd waitUntilCompleted];
    return cmd.status == MTLCommandBufferStatusCompleted;
}

static BOOL stencil(unsigned f) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f==253 ? 253 : 260
        width:N height:N mipmapped:NO];
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    d.storageMode = MTLStorageModePrivate;
    id<MTLTexture> t = [device newTextureWithDescriptor:d];
    if (!t) return NO;
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
    p.stencilAttachment.texture = t;
    p.stencilAttachment.clearStencil = 173;
    p.stencilAttachment.loadAction = MTLLoadActionClear;
    p.stencilAttachment.storeAction = MTLStoreActionStore;
    if (f != 253) {
        p.depthAttachment.texture = t;
        p.depthAttachment.clearDepth = .375;
        p.depthAttachment.loadAction = MTLLoadActionClear;
        p.depthAttachment.storeAction = MTLStoreActionStore;
    }
    [[cmd renderCommandEncoderWithDescriptor:p] endEncoding];
    id<MTLBuffer> dst = [device newBufferWithLength:Bytes options:0];
    if (f == 261) {
        NSError *error = nil;
        id<MTLLibrary> lib = [device newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\n"
            "kernel void collect(texture2d<uint, access::read> t [[texture(0)]], device uint *out [[buffer(0)]],"
            "uint3 i [[thread_position_in_grid]]) { out[i.y*16+i.x] = t.read(i.xy).r; }" options:nil error:&error];
        id<MTLComputePipelineState> state = [device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"collect"] error:&error];
        id<MTLTexture> v = [t newTextureViewWithPixelFormat:MTLPixelFormatX32_Stencil8];
        if (!v || !state) return NO;
        id<MTLComputeCommandEncoder> e = [cmd computeCommandEncoder];
        [e setComputePipelineState:state]; [e setTexture:v atIndex:0]; [e setBuffer:dst offset:0 atIndex:0];
        [e dispatchThreads:MTLSizeMake(N,N,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)]; [e endEncoding];
        if (!finish(cmd)) return NO;
        for (int i=0; i<N*N; ++i) if (((uint32_t*)dst.contents)[i] != 173) return NO;
    } else {
        id<MTLBlitCommandEncoder> b = [cmd blitCommandEncoder];
        [b copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(N,N,1)
                  toBuffer:dst destinationOffset:0 destinationBytesPerRow:N destinationBytesPerImage:N*N
                   options:f==253 ? MTLBlitOptionNone : MTLBlitOptionStencilFromDepthStencil];
        if (f == 260)
            [b copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(N,N,1)
                      toBuffer:dst destinationOffset:512 destinationBytesPerRow:N*4 destinationBytesPerImage:N*N*4
                       options:MTLBlitOptionDepthFromDepthStencil];
        [b endEncoding];
        if (!finish(cmd)) return NO;
        for (int i=0; i<N*N; ++i) {
            if (((uint8_t*)dst.contents)[i] != 173) return NO;
            if (f == 260 && ((float*)dst.contents)[128+i] != .375f) return NO;
        }
    }
    return YES;
}

static BOOL check(unsigned f, unsigned bw, unsigned bh, unsigned bytes) {
    if (f == 253 || f == 260 || f == 261) return stencil(f);
    const BOOL pvrtc = f >= 160 && f <= 167, astc = f >= 186 && f <= 236;
    const unsigned payload = bytes*((N+bw-1)/bw), rows = (N+bh-1)/bh;
    const unsigned pitch = pvrtc ? payload : Row;
    uint8_t input[Bytes], output[Bytes];
    memset(input,0xa5,sizeof input);
    for (unsigned y=0; y<rows; ++y) {
        uint8_t *line = input + y*pitch;
        for (unsigned x=0; x<payload; ++x) line[x] = (x*13+y*7+f)%251;
        if (astc) for (unsigned x=0; x<payload; x+=16) {
            // UNORM16 void-extent, also legal in the HDR profile.
            memset(line+x,255,8); line[x] = 0xfc; line[x+1] = 0xfd;
        }
        if (f >= 170 && f <= 183) memset(line,0,payload);
    }
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:N height:N mipmapped:NO];
    d.usage = MTLTextureUsageShaderRead;
    d.storageMode = MTLStorageModeShared;
    id<MTLTexture> t = [device newTextureWithDescriptor:d];
    if (!t || t.pixelFormat != f) return NO;
    MTLRegion r = MTLRegionMake2D(0,0,N,N);
    [t replaceRegion:r mipmapLevel:0 withBytes:input bytesPerRow:pvrtc ? 0 : pitch];
    memset(output,0xa5,sizeof output);
    [t getBytes:output bytesPerRow:pvrtc ? 0 : pitch fromRegion:r mipmapLevel:0];
    if (memcmp(input,output,sizeof input)) return NO;
    id<MTLBuffer> dst = [device newBufferWithLength:Bytes options:0];
    memset(dst.contents,0xa5,Bytes);
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cmd blitCommandEncoder];
    [blit copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:r.origin sourceSize:r.size
                 toBuffer:dst destinationOffset:0 destinationBytesPerRow:pitch destinationBytesPerImage:pitch*rows];
    [blit endEncoding];
    if (!finish(cmd) || memcmp(input,dst.contents,Bytes)) return NO;
    // ASTC blocks are retained for CPU uploads only.
    if (astc) return YES;
    id<MTLTexture> copy = [device newTextureWithDescriptor:d];
    if (!copy) return NO;
    cmd = [queue commandBuffer]; blit = [cmd blitCommandEncoder];
    [blit copyFromBuffer:dst sourceOffset:0 sourceBytesPerRow:pitch sourceBytesPerImage:pitch*rows sourceSize:r.size
               toTexture:copy destinationSlice:0 destinationLevel:0 destinationOrigin:r.origin];
    [blit endEncoding];
    if (!finish(cmd)) return NO;
    memset(output,0xa5,sizeof output);
    [copy getBytes:output bytesPerRow:pvrtc ? 0 : pitch fromRegion:r mipmapLevel:0];
    return memcmp(input,output,sizeof input)==0;
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        device = MTLCreateSystemDefaultDevice(); queue = [device newCommandQueue];
        // MTLPixelFormat.h: format, texels per block in X/Y, bytes per block.
        static const unsigned layout[][4] = {
            {1,1,1,1}, {10,1,1,1}, {11,1,1,1}, {12,1,1,1}, {13,1,1,1}, {14,1,1,1},
            {20,1,1,2}, {22,1,1,2}, {23,1,1,2}, {24,1,1,2}, {25,1,1,2}, {30,1,1,2},
            {32,1,1,2}, {33,1,1,2}, {34,1,1,2}, {40,1,1,2}, {41,1,1,2}, {42,1,1,2},
            {43,1,1,2}, {53,1,1,4}, {54,1,1,4}, {55,1,1,4}, {60,1,1,4}, {62,1,1,4},
            {63,1,1,4}, {64,1,1,4}, {65,1,1,4}, {70,1,1,4}, {71,1,1,4}, {72,1,1,4},
            {73,1,1,4}, {74,1,1,4}, {80,1,1,4}, {81,1,1,4}, {90,1,1,4}, {91,1,1,4},
            {92,1,1,4}, {93,1,1,4}, {103,1,1,8}, {104,1,1,8}, {105,1,1,8}, {110,1,1,8},
            {112,1,1,8}, {113,1,1,8}, {114,1,1,8}, {115,1,1,8}, {123,1,1,16}, {124,1,1,16},
            {125,1,1,16}, {130,4,4,8}, {131,4,4,8}, {132,4,4,16}, {133,4,4,16}, {134,4,4,16},
            {135,4,4,16}, {140,4,4,8}, {141,4,4,8}, {142,4,4,16}, {143,4,4,16}, {150,4,4,16},
            {151,4,4,16}, {152,4,4,16}, {153,4,4,16}, {160,8,4,8}, {161,8,4,8}, {162,4,4,8},
            {163,4,4,8}, {164,8,4,8}, {165,8,4,8}, {166,4,4,8}, {167,4,4,8}, {170,4,4,8},
            {172,4,4,8}, {174,4,4,16}, {176,4,4,16}, {178,4,4,16}, {179,4,4,16}, {180,4,4,8},
            {181,4,4,8}, {182,4,4,8}, {183,4,4,8}, {186,4,4,16}, {187,5,4,16}, {188,5,5,16},
            {189,6,5,16}, {190,6,6,16}, {192,8,5,16}, {193,8,6,16}, {194,8,8,16}, {195,10,5,16},
            {196,10,6,16}, {197,10,8,16}, {198,10,10,16}, {199,12,10,16}, {200,12,12,16}, {204,4,4,16},
            {205,5,4,16}, {206,5,5,16}, {207,6,5,16}, {208,6,6,16}, {210,8,5,16}, {211,8,6,16},
            {212,8,8,16}, {213,10,5,16}, {214,10,6,16}, {215,10,8,16}, {216,10,10,16}, {217,12,10,16},
            {218,12,12,16}, {222,4,4,16}, {223,5,4,16}, {224,5,5,16}, {225,6,5,16}, {226,6,6,16},
            {228,8,5,16}, {229,8,6,16}, {230,8,8,16}, {231,10,5,16}, {232,10,6,16}, {233,10,8,16},
            {234,10,10,16}, {235,12,10,16}, {236,12,12,16}, {250,1,1,2}, {252,1,1,4}, {253,1,1,1},
            {260,1,1,8}, {261,1,1,8},
        };
        unsigned tried = 0, failures = 0;
        for (unsigned i=0; i<sizeof(layout)/sizeof(*layout); ++i) @autoreleasepool {
            const unsigned *item = layout[i];
            if (argc > 1 && atoi(argv[1]) != item[0]) continue;
            ++tried;
            if (!check(item[0],item[1],item[2],item[3])) { ++failures; printf("failed format %u\n",item[0]); }
        }
        printf("storage formats %u, failures %u\n",tried,failures);
        return !tried || failures;
    }
}
