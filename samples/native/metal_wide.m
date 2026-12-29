// Exercise Metal's actual byte boundaries and render paths. No host conversion helpers.
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <IOSurface/IOSurfaceRef.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

enum { N = 32, Pitch = 512, Offset = 256, Bytes = N * Pitch + 2 * Offset };
static id<MTLDevice> device;
static id<MTLCommandQueue> queue;
static id<MTLLibrary> library;
static id<MTLComputePipelineState> probe, paint;
static const float colors[][4] = {
    {-2, 0.5f, 2, 1}, {0.125f, 1.125f, -0.25f, 0.625f},
    {0.75f, -0.5f, 0.0625f, 0.25f}, {0.003f, 0.25f, 0.875f, 1}
};
static BOOL curved(unsigned f) { return f == 553 || f == 555; }
static unsigned stride(unsigned f) { return f == 552 || f == 553 ? 8 : 4; }
static double encode(double v) {
    double a = fabs(v);
    return copysign(a < 0.0031308 ? 12.92*a : 1.055*pow(a, 1/2.4) - 0.055, v);
}
static double decode(double v) {
    double a = fabs(v);
    return copysign(a < 0.04045 ? a/12.92 : pow((a + 0.055)/1.055, 2.4), v);
}
static uint64_t word(unsigned f, unsigned r, unsigned g, unsigned b, unsigned a) {
    if (stride(f) == 8) return ((uint64_t)a<<54) | ((uint64_t)r<<38) | ((uint64_t)g<<22) | ((uint64_t)b<<6);
    return b | g<<10 | r<<20 | (f == 94 ? (a & 3)<<30 : 0);
}
static uint64_t expected(unsigned f, const float *rgba) {
    unsigned c[4];
    for (int k = 0; k < 4; ++k) {
        double v = rgba[k];
        if (curved(f) && k < 3) v = encode(v);
        int limit = f == 94 && k == 3 ? 3 : 1023;
        c[k] = (unsigned)nearbyint(fmin(limit, fmax(0, f == 94 ? v*limit : v*510+384)));
    }
    return word(f, c[0], c[1], c[2], c[3]);
}
static void codes(unsigned i, unsigned *c) {
    c[0] = i; c[1] = 1023-i; c[2] = (i+207)%1024; c[3] = (3*i+1)%1024;
}
static BOOL finish(id<MTLCommandBuffer> cmd) {
    [cmd commit];
    [cmd waitUntilCompleted];
    return cmd.status == MTLCommandBufferStatusCompleted;
}
static BOOL transfers(unsigned f, MTLTextureDescriptor *desc) {
    id<MTLTexture> a = [device newTextureWithDescriptor:desc], b = [device newTextureWithDescriptor:desc];
    id<MTLBuffer> input = [device newBufferWithLength:Bytes options:0], output = [device newBufferWithLength:Bytes options:0];
    id<MTLBuffer> samples = [device newBufferWithLength:N*N*16 options:0];
    if (!a || !b || !input || !output || !samples) return NO;
    uint8_t *src = input.contents, *dst = output.contents;
    memset(src, 0xa5, Bytes);
    memset(dst, 0x5a, Bytes);
    for (unsigned i = 0; i < N*N; ++i) {
        unsigned c[4];
        codes(i,c);
        uint64_t w = word(f,c[0],c[1],c[2],c[3]);
        memcpy(src+Offset+i/N*Pitch+i%N*stride(f), &w, stride(f));
    }
    MTLRegion region = MTLRegionMake2D(0,0,N,N);
    [a replaceRegion:region mipmapLevel:0 withBytes:src+Offset bytesPerRow:Pitch];
    [a getBytes:dst+Offset bytesPerRow:Pitch fromRegion:region mipmapLevel:0];
    for (unsigned y = 0; y < N; ++y)
        if (memcmp(src+Offset+y*Pitch, dst+Offset+y*Pitch, N*stride(f))) return NO;
    memset(dst, 0x5a, Bytes);
    // The texture-to-texture copy must overwrite something different.
    [a replaceRegion:region mipmapLevel:0 withBytes:dst+Offset bytesPerRow:Pitch];
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    id<MTLBlitCommandEncoder> copy = [cmd blitCommandEncoder];
    [copy copyFromBuffer:input sourceOffset:Offset sourceBytesPerRow:Pitch sourceBytesPerImage:N*Pitch sourceSize:region.size
               toTexture:b destinationSlice:0 destinationLevel:0 destinationOrigin:region.origin];
    [copy copyFromTexture:b sourceSlice:0 sourceLevel:0 sourceOrigin:region.origin sourceSize:region.size
                toTexture:a destinationSlice:0 destinationLevel:0 destinationOrigin:region.origin];
    [copy copyFromTexture:a sourceSlice:0 sourceLevel:0 sourceOrigin:region.origin sourceSize:region.size
                 toBuffer:output destinationOffset:Offset destinationBytesPerRow:Pitch destinationBytesPerImage:N*Pitch];
    [copy endEncoding];
    id<MTLComputeCommandEncoder> enc = [cmd computeCommandEncoder];
    [enc setComputePipelineState:probe];
    [enc setTexture:[a newTextureViewWithPixelFormat:f] atIndex:0];
    [enc setBuffer:samples offset:0 atIndex:0];
    [enc dispatchThreadgroups:MTLSizeMake(4,4,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
    [enc endEncoding];
    if (!finish(cmd)) return NO;
    for (unsigned i = 0; i < Bytes; ++i) {
        BOOL payload = i >= Offset && i < Offset+N*Pitch && (i-Offset)%Pitch < N*stride(f);
        if (dst[i] != (payload ? src[i] : 0x5a)) {
            printf("buffer f=%u byte=%u value=%u\n",f,i,dst[i]);
            return NO;
        }
    }
    const float *read = samples.contents;
    for (unsigned i = 0; i < N*N; ++i) {
        unsigned c[4];
        codes(i,c);
        for (int k = 0; k < 4; ++k) {
            double v = ((int)c[k]-384)/510.;
            if (curved(f) && k < 3) v = decode(v);
            if (f >= 554 && k == 3) v = 1;
            if (f == 94) v = k == 3 ? (c[k]&3)/3. : c[k]/1023.;
            if (!(fabs(v-read[4*i+k]) <= 0.0005)) {
                printf("sample f=%u i=%u k=%d expected=%g got=%g\n",f,i,k,v,read[4*i+k]);
                return NO;
            }
        }
    }
    // Aligned private buffers would normally select a raw GPU copy.
    // Inspect the intermediate bytes too: two wrong swaps cancel out.
    id<MTLBuffer> scratch = [device newBufferWithLength:Bytes options:MTLResourceStorageModePrivate];
    if (!scratch) return NO;
    memset(dst, 0x5a, Bytes);
    [b replaceRegion:region mipmapLevel:0 withBytes:dst bytesPerRow:Pitch];
    cmd = [queue commandBuffer];
    copy = [cmd blitCommandEncoder];
    [copy copyFromTexture:a sourceSlice:0 sourceLevel:0 sourceOrigin:region.origin sourceSize:region.size
                 toBuffer:scratch destinationOffset:512 destinationBytesPerRow:Pitch destinationBytesPerImage:N*Pitch];
    [copy copyFromBuffer:scratch sourceOffset:512 toBuffer:output destinationOffset:0 size:N*Pitch];
    [copy copyFromBuffer:scratch sourceOffset:512 sourceBytesPerRow:Pitch sourceBytesPerImage:N*Pitch sourceSize:region.size
               toTexture:b destinationSlice:0 destinationLevel:0 destinationOrigin:region.origin];
    [copy endEncoding];
    if (!finish(cmd)) return NO;
    for (unsigned y = 0; y < N; ++y)
        if (memcmp(src+Offset+y*Pitch, dst+y*Pitch, N*stride(f))) return NO;
    memset(dst, 0x5a, Bytes);
    [b getBytes:dst bytesPerRow:Pitch fromRegion:region mipmapLevel:0];
    for (unsigned y = 0; y < N; ++y)
        if (memcmp(src+Offset+y*Pitch, dst+y*Pitch, N*stride(f))) return NO;
    return YES;
}
static BOOL verify(unsigned f, const uint8_t *pixels, unsigned row, BOOL stripes) {
    for (int y = 0; y < N; ++y) for (int x = 0; x < N; ++x) {
        uint64_t got = 0, want = expected(f, colors[stripes ? x/8 : 0]);
        memcpy(&got,pixels+y*row+x*stride(f),stride(f));
        if (got != want) {
            printf("render f=%u x=%d y=%d got=%llx expected=%llx\n",f,x,y,got,want);
            return NO;
        }
    }
    return YES;
}
static MTLRenderPassDescriptor *passFor(id<MTLTexture> texture) {
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(-2,0.5,2,1);
    return pass;
}
static BOOL surfaceAndResolve(unsigned f, MTLTextureDescriptor *d) {
    unsigned code = f == 94 ? 'l10r' : stride(f) == 8 ? 'w40a' : 'w30r';
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)@{
        (id)kIOSurfaceWidth:@(N), (id)kIOSurfaceHeight:@(N), (id)kIOSurfaceBytesPerElement:@(stride(f)),
        (id)kIOSurfacePixelFormat:@(code), (id)kIOSurfaceBytesPerRow:@(Pitch)});
    if (!surface) return NO;
    id<MTLTexture> target = [device newTextureWithDescriptor:d iosurface:surface plane:0];
    IOSurfaceLock(surface,0,NULL);
    memset(IOSurfaceGetBaseAddress(surface),0xa5,N*Pitch);
    IOSurfaceUnlock(surface,0,NULL);
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    [[cmd renderCommandEncoderWithDescriptor:passFor(target)] endEncoding];
    if (!finish(cmd)) return NO;
    IOSurfaceLock(surface,kIOSurfaceLockReadOnly,NULL);
    const uint8_t *base = IOSurfaceGetBaseAddress(surface);
    BOOL ok = verify(f,base,Pitch,NO);
    for (int i = 0; i < N*Pitch; ++i) if (i%Pitch >= stride(f)*N && base[i] != 0xa5) ok = NO;
    IOSurfaceUnlock(surface,kIOSurfaceLockReadOnly,NULL);
    if (!ok) return NO;
    // Mixed typed / typeless resolve over an IOSurface with no UAV flag.
    MTLTextureDescriptor *ro = [d copy];
    ro.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
    target = [device newTextureWithDescriptor:ro iosurface:surface plane:0];
    if (!target) return NO;
    IOSurfaceLock(surface,0,NULL);
    memset(IOSurfaceGetBaseAddress(surface),0xa5,N*Pitch);
    IOSurfaceUnlock(surface,0,NULL);
    MTLTextureDescriptor *multi = [d copy];
    multi.textureType = MTLTextureType2DMultisample;
    multi.sampleCount = 4;
    multi.storageMode = MTLStorageModePrivate;
    multi.usage = MTLTextureUsageRenderTarget;
    MTLRenderPassDescriptor *pass = passFor([device newTextureWithDescriptor:multi]);
    pass.colorAttachments[0].resolveTexture = target;
    pass.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
    cmd = [queue commandBuffer];
    [[cmd renderCommandEncoderWithDescriptor:pass] endEncoding];
    if (!finish(cmd)) return NO;
    IOSurfaceLock(surface,kIOSurfaceLockReadOnly,NULL);
    ok = verify(f, IOSurfaceGetBaseAddress(surface), Pitch, NO);
    IOSurfaceUnlock(surface,kIOSurfaceLockReadOnly,NULL);
    CFRelease(surface);
    if (!ok) return NO;
    uint8_t bytes[N*Pitch];
    [target getBytes:bytes bytesPerRow:Pitch fromRegion:MTLRegionMake2D(0,0,N,N) mipmapLevel:0];
    return verify(f,bytes,Pitch,NO);
}
static BOOL present(unsigned f, CAMetalLayer *layer) {
    layer.pixelFormat = f;
    id<CAMetalDrawable> drawable = layer.nextDrawable;
    if (!drawable || drawable.texture.pixelFormat != f) return NO;
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [library newFunctionWithName:@"vs"];
    d.fragmentFunction = [library newFunctionWithName:@"fs"];
    d.colorAttachments[0].pixelFormat = f;
    NSError *error = nil;
    id<MTLRenderPipelineState> state = [device newRenderPipelineStateWithDescriptor:d error:&error];
    if (!state) { printf("pipeline: %s\n",error.localizedDescription.UTF8String); return NO; }
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    MTLRenderPassDescriptor *pass = passFor(drawable.texture);
    pass.colorAttachments[0].clearColor = MTLClearColorMake(0,0,0,0);
    id<MTLRenderCommandEncoder> enc = [cmd renderCommandEncoderWithDescriptor:pass];
    [enc setRenderPipelineState:state];
    const float vertices[] = {-1,-1, 3,-1, -1,3};
    [enc setVertexBytes:vertices length:sizeof vertices atIndex:0];
    for (unsigned i = 1; i < 4; ++i) {
        [enc setScissorRect:(MTLScissorRect){8*i,0,8,N}];
        [enc setFragmentBytes:colors[i] length:16 atIndex:0];
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }
    [enc endEncoding];
    // Sample the draw on the GPU before the blit. A conversion done only
    // on CPU readback would miss this pass boundary.
    id<MTLBuffer> samples = [device newBufferWithLength:N*N*16 options:0];
    id<MTLComputeCommandEncoder> compute = [cmd computeCommandEncoder];
    [compute setComputePipelineState:paint];
    [compute setTexture:drawable.texture atIndex:0];
    [compute dispatchThreadgroups:MTLSizeMake(1,4,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
    [compute endEncoding];
    compute = [cmd computeCommandEncoder];
    [compute setComputePipelineState:probe];
    [compute setTexture:drawable.texture atIndex:0];
    [compute setBuffer:samples offset:0 atIndex:0];
    [compute dispatchThreadgroups:MTLSizeMake(4,4,1) threadsPerThreadgroup:MTLSizeMake(8,8,1)];
    [compute endEncoding];
    id<MTLBuffer> out = [device newBufferWithLength:N*Pitch options:0];
    id<MTLBlitCommandEncoder> copy = [cmd blitCommandEncoder];
    [copy copyFromTexture:drawable.texture sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
               sourceSize:MTLSizeMake(N,N,1) toBuffer:out destinationOffset:0
        destinationBytesPerRow:Pitch destinationBytesPerImage:N*Pitch];
    [copy endEncoding];
    if (!finish(cmd) || !verify(f,out.contents,Pitch,YES)) return NO;
    const float *read = samples.contents;
    for (int i = 0; i < N*N; ++i) {
        uint64_t pixel = expected(f,colors[i%N/8]);
        for (int k = 0; k < 4; ++k) {
            int shift = k == 3 ? 3 : 2-k;
            int bits = stride(f) == 8 ? 6 + 16*shift : 10*shift;
            int code = (int)(pixel >> bits) & 1023;
            double v = (code - 384)/510.;
            if (curved(f) && k < 3) v = decode(v);
            if (f >= 554 && k == 3) v = 1;
            if (f == 94) v = code / (k == 3 ? 3. : 1023.);
            if (!(fabs(v-read[4*i+k]) <= 0.0005)) {
                printf("draw sample f=%u i=%d k=%d expected=%g got=%g\n",f,i,k,v,read[4*i+k]);
                return NO;
            }
        }
    }
    [drawable present];
    return YES;
}
int main(void) {
    @autoreleasepool {
        device = MTLCreateSystemDefaultDevice();
        queue = [device newCommandQueue];
        CAMetalLayer *layer = [CAMetalLayer layer];
        layer.device = device;
        layer.framebufferOnly = NO;
        layer.drawableSize = CGSizeMake(N,N);
        NSError *error = nil;
        library = [device newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\n"
            "vertex float4 vs(uint i [[vertex_id]], constant float2 *p [[buffer(0)]]) { return float4(p[i],0,1); }"
            "fragment float4 fs(constant float4 &c [[buffer(0)]]) { return c; }"
            "kernel void paint(texture2d<float,access::write> target [[texture(0)]],"
            "uint3 p [[thread_position_in_grid]]) { target.write(float4(-2.0,0.5,2.0,1.0),p.xy); }"
            "kernel void probe(texture2d<float,access::read> image [[texture(0)]], device float4 *out [[buffer(0)]],"
            "uint3 p [[thread_position_in_grid]]) { out[p.y*32+p.x] = image.read(p.xy); }"
            options:nil error:&error];
        probe = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"probe"] error:&error];
        paint = [device newComputePipelineStateWithFunction:[library newFunctionWithName:@"paint"] error:&error];
        if (!probe || !paint) { printf("probe: %s\n",error.localizedDescription.UTF8String); return 1; }
        unsigned formats[] = {94,552,553,554,555};
        for (int i = 0; i < 5; ++i) @autoreleasepool {
            unsigned f = formats[i];
            printf("checking %u\n",f);
            MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:N height:N mipmapped:NO];
            desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
            if (!transfers(f,desc)) return 2;
            if (!surfaceAndResolve(f,desc)) return 3;
            if (!present(f,layer)) return 4;
            printf("wide %u passed\n",f);
        }
        // Change both the transfer and the input storage on the same
        // layer without changing the size of the scRGB swap chain.
        CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceDisplayP3);
        layer.colorspace = space;
        CGColorSpaceRelease(space);
        if (!present(94,layer) || !present(555,layer)) return 5;
        space = CGColorSpaceCreateWithName(kCGColorSpaceExtendedLinearSRGB);
        layer.colorspace = space;
        CGColorSpaceRelease(space);
        if (!present(554,layer) || !present(553,layer) || !present(555,layer)) return 6;
        puts("wide color spaces passed");
    }
    return 0;
}
