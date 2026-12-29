// Additional checks for metal_wide.m. Compute expectations from the Metal
// component values, independent of DXGI format, host rounding tables or BMP.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

enum { W = 8, H = 4, Pitch = 256, Offset = 256, BufferBytes = Offset + H*Pitch };
static id<MTLDevice> device;
static id<MTLCommandQueue> queue;
static id<MTLLibrary> lib;
static id<MTLComputePipelineState> probe, paint;
static id<MTLSamplerState> sampler;
static unsigned bpp(unsigned f) { return f == 552 || f == 553 ? 8 : f == 31 || f == 240 || f == 241 ? 2 : 4; }
static double curve(double x, BOOL encode) {
    double a = fabs(x);
    if (encode) return copysign(a < .0031308 ? 12.92*a : 1.055*pow(a, 1/2.4)-.055, x);
    return copysign(a <= .04045 ? a/12.92 : pow((a+.055)/1.055,2.4), x);
}
static double value(unsigned f, int k, int code) {
    if (f == 31) return k < 2 ? curve(code/255., NO) : k == 3;
    if (f == 94) return code/(k == 3 ? 3. : 1023.);
    if (k == 3 && f >= 554) return 1;
    double x = (code-384)/510.;
    return k < 3 && (f&1) ? curve(x,NO) : x;
}
static int quantize(unsigned f, int k, double x) {
    if (f == 31) return (int)nearbyint(255*fmin(1,fmax(0,curve(x,YES))));
    if (f == 94) return (int)nearbyint((k == 3 ? 3 : 1023)*fmin(1,fmax(0,x)));
    if (k == 3 && f >= 554) return 0;
    if (k < 3 && (f&1)) x = curve(x,YES);
    return (int)nearbyint(fmin(1023,fmax(0,x*510+384)));
}
static uint64_t pack(unsigned f, const unsigned *c) {
    if (f == 31) return c[0] | c[1]<<8;
    if (bpp(f) == 8) return (uint64_t)c[3]<<54 | (uint64_t)c[0]<<38 | (uint64_t)c[1]<<22 | (uint64_t)c[2]<<6;
    return (f == 94 ? c[3]<<30 : 0) | c[0]<<20 | c[1]<<10 | c[2];
}
static BOOL complete(id<MTLCommandBuffer> cmd) {
    [cmd commit]; [cmd waitUntilCompleted];
    return cmd.status == MTLCommandBufferStatusCompleted;
}
static BOOL paths(unsigned f) {
    BOOL pair = f == 240 || f == 241;
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:W height:H mipmapped:NO];
    d.usage = MTLTextureUsageShaderRead;
    if (!pair) d.usage |= MTLTextureUsageRenderTarget | MTLTextureUsageShaderWrite;
    id<MTLTexture> image = [device newTextureWithDescriptor:d];
    id<MTLBuffer> src = [device newBufferWithLength:BufferBytes options:0], dst = [device newBufferWithLength:BufferBytes options:0];
    id<MTLBuffer> store = [device newBufferWithLength:BufferBytes options:MTLResourceStorageModePrivate];
    id<MTLBuffer> samples = [device newBufferWithLength:W*H*32 options:0];
    if (!image || !src || !dst || !store || !samples) return NO;
    uint8_t *in = src.contents, *out = dst.contents;
    memset(in,0xad,BufferBytes); memset(out,0xad,BufferBytes);
    double want[H][W][4];
    for (int y=0; y<H; ++y) for (int x=0; x<W; ++x) {
        uint8_t *p = in + Offset + y*Pitch + x*bpp(f);
        if (pair) {
            unsigned cb = 5 + (x/2)*20, cr = 211 - y*11, lum = 13*x + y;
            p[f==241] = lum; p[f==240] = x&1 ? cr : cb;
            want[y][x][0] = cr/255.; want[y][x][1] = lum/255.; want[y][x][2] = cb/255.; want[y][x][3] = 1;
        } else {
            // Adjacent representable codes on either side of both knees.
            const unsigned xr[] = {0,363,364,384,404,405,950,1023}, rg[] = {0,1,9,10,11,12,192,255};
            unsigned c[4];
            for (int k=0; k<4; ++k) {
                int i = (x+y+3*k)%W;
                c[k] = f == 31 ? rg[i] : f == 94 && k == 3 ? i%4 : xr[i];
                want[y][x][k] = value(f,k,c[k]);
            }
            uint64_t word = pack(f,c);
            memcpy(p,&word,bpp(f));
        }
    }
    MTLRegion region = MTLRegionMake2D(0,0,W,H);
    [image replaceRegion:region mipmapLevel:0 withBytes:in+Offset bytesPerRow:Pitch];
    [image getBytes:out+Offset bytesPerRow:Pitch fromRegion:region mipmapLevel:0];
    if (memcmp(in,out,BufferBytes)) return NO;
    memset(out,0xad,BufferBytes);
    MTLTextureDescriptor *alias = [d copy];
    alias.storageMode = MTLStorageModePrivate;
    id<MTLTexture> t = pair ? [device newTextureWithDescriptor:d] : [store newTextureWithDescriptor:alias offset:Offset bytesPerRow:Pitch];
    if (!t) return NO;
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cmd blitCommandEncoder];
    [blit copyFromBuffer:src sourceOffset:0 toBuffer:store destinationOffset:0 size:BufferBytes];
    if (pair) [blit copyFromBuffer:store sourceOffset:Offset sourceBytesPerRow:Pitch sourceBytesPerImage:H*Pitch sourceSize:region.size
                         toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:region.origin];
    [blit copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:region.origin sourceSize:region.size
                toTexture:image destinationSlice:0 destinationLevel:0 destinationOrigin:region.origin];
    [blit copyFromTexture:image sourceSlice:0 sourceLevel:0 sourceOrigin:region.origin sourceSize:region.size
                 toBuffer:dst destinationOffset:Offset destinationBytesPerRow:Pitch destinationBytesPerImage:H*Pitch];
    [blit endEncoding];
    id<MTLComputeCommandEncoder> e = [cmd computeCommandEncoder];
    [e setComputePipelineState:probe]; [e setTexture:t atIndex:0]; [e setSamplerState:sampler atIndex:0];
    [e setBuffer:samples offset:0 atIndex:0];
    [e dispatchThreads:MTLSizeMake(W,H,1) threadsPerThreadgroup:MTLSizeMake(W,H,1)];
    [e endEncoding];
    if (!complete(cmd) || memcmp(in,out,BufferBytes)) { puts("blit or alias"); return NO; }
    const float *got = samples.contents;
    const double *first = want[0][0];
    printf("sample %u expected %.6f %.6f %.6f %.6f actual %.6f %.6f %.6f %.6f\n",
           f,first[0],first[1],first[2],first[3],got[0],got[1],got[2],got[3]);
    for (int y=0; y<H; ++y) for (int x=0; x<W; ++x) for (int j=0; j<2; ++j) for (int k=0; k<4; ++k) {
        double v = want[y][x][k];
        if (j && x+1<W) v = (v+want[y][x+1][k])/2;
        float actual = got[4*(y*W+x+j*W*H)+k];
        if (!(fabs(actual-v) <= (f==31 ? .004 : .0006))) {
            printf("filter %d %d %d %d: %.6f expected %.6f\n",x,y,j,k,actual,v); return NO;
        }
    }
    if (pair) return YES;
    // Store through the alias. Preserve the offset and every row's padding.
    cmd = [queue commandBuffer];
    e = [cmd computeCommandEncoder]; [e setComputePipelineState:paint]; [e setTexture:t atIndex:0];
    [e dispatchThreads:MTLSizeMake(W,H,1) threadsPerThreadgroup:MTLSizeMake(W,H,1)]; [e endEncoding];
    blit = [cmd blitCommandEncoder];
    [blit copyFromBuffer:store sourceOffset:0 toBuffer:dst destinationOffset:0 size:BufferBytes];
    [blit endEncoding];
    if (!complete(cmd)) return NO;
    const double color[] = {.00313,1.125,-.25,1};
    unsigned c[4];
    for (int k=0; k<4; ++k) c[k] = quantize(f,k,color[k]);
    uint64_t word = pack(f,c), stored = 0;
    memcpy(&stored,out+Offset,bpp(f));
    printf("alias %u expected %llx actual %llx\n",f,word,stored);
    for (int y=0; y<H; ++y) for (int x=0; x<W; ++x)
        memcpy(in+Offset+y*Pitch+x*bpp(f),&word,bpp(f));
    for (int i=0; i<BufferBytes; ++i) if (in[i]!=out[i]) {
        printf("store byte %d: %u expected %u\n", i,out[i],in[i]); return NO;
    }
    return YES;
}

static BOOL draw(unsigned f, unsigned count, BOOL unit) {
    NSError *error = nil;
    MTLRenderPipelineDescriptor *p = [MTLRenderPipelineDescriptor new];
    p.vertexFunction = [lib newFunctionWithName:@"cover"];
    p.fragmentFunction = [lib newFunctionWithName:unit ? @"addUnit" : count == 1 ? @"addColor" : @"perSample"];
    p.colorAttachments[0].pixelFormat = f;
    p.rasterSampleCount = count;
    if (count == 1) {
        p.colorAttachments[0].blendingEnabled = YES;
        p.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
        p.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
    }
    id<MTLRenderPipelineState> pipe = [device newRenderPipelineStateWithDescriptor:p error:&error];
    if (!pipe) { printf("draw pipeline %s\n",error.localizedDescription.UTF8String); return NO; }
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:W height:H mipmapped:NO];
    d.usage = count == 1 ? MTLTextureUsageRenderTarget : count == 2 ? MTLTextureUsageShaderRead :
        MTLTextureUsageShaderWrite | MTLTextureUsagePixelFormatView;
    id<MTLTexture> dst = [device newTextureWithDescriptor:d];
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    MTLRenderPassColorAttachmentDescriptor *a = pass.colorAttachments[0];
    a.loadAction = MTLLoadActionClear;
    a.clearColor = MTLClearColorMake(.25,.125,.5,1);
    if (count == 1) {
        a.texture = dst; a.storeAction = MTLStoreActionStore;
    } else {
        d.usage = MTLTextureUsageRenderTarget;
        d.textureType = MTLTextureType2DMultisample; d.sampleCount = count; d.storageMode = MTLStorageModePrivate;
        a.texture = [device newTextureWithDescriptor:d];
        a.resolveTexture = dst; a.storeAction = MTLStoreActionMultisampleResolve;
    }
    if (!a.texture || !dst) return NO;
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    id<MTLRenderCommandEncoder> e = [cmd renderCommandEncoderWithDescriptor:pass];
    [e setRenderPipelineState:pipe];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [e endEncoding];
    if (!complete(cmd)) return NO;
    uint8_t out[H*Pitch];
    [dst getBytes:out bytesPerRow:Pitch fromRegion:MTLRegionMake2D(0,0,W,H) mipmapLevel:0];
    const double base[] = {.25,.125,.5,1}, add[] = {-.375,1.0,.003131,0};
    const double positive[] = {.125,.25,.375,0};
    const double even[] = {3,-2,.0031307,1}, odd[] = {-.25,.625,.003131,1};
    int channels = f == 31 ? 2 : f >= 554 ? 3 : 4;
    uint64_t first = 0;
    memcpy(&first,out,bpp(f));
    unsigned codes[4] = {0};
    for (int k=0; k<channels; ++k) {
        // The D3D12 fixed-point blend unit clamps its input before adding.
        // Keep this backend check separate from the in-range blend case.
        double source = unit ? positive[k] : add[k];
        if (f == 31 || f == 94) source = fmin(1,fmax(0,source));
        double sum = value(f,k,quantize(f,k,base[k])) + source;
        if (count > 1) sum = (value(f,k,quantize(f,k,even[k])) + value(f,k,quantize(f,k,odd[k])))/2;
        int expected = codes[k] = quantize(f,k,sum);
        int shift = f == 31 ? 8*k : k == 3 ? (f == 94 ? 30 : 54) : bpp(f) == 8 ? 38-16*k : 20-10*k;
        for (int y=0; y<H; ++y) for (int x=0; x<W; ++x) {
            uint64_t pixel = 0;
            memcpy(&pixel,out+y*Pitch+x*bpp(f),bpp(f));
            int actual = (pixel>>shift) & (f == 31 ? 255 : f == 94 && k == 3 ? 3 : 1023);
            if (abs(expected-actual) > (k==3 ? 0 : 1)) {
                printf("%ux at %d,%d channel %d got %d expected %d\n",count,x,y,k,actual,expected); return NO;
            }
        }
    }
    printf("%s %u %ux expected %llx actual %llx\n",unit ? "unit" : "draw",f,count,pack(f,codes),first);
    return YES;
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        device = MTLCreateSystemDefaultDevice(); queue = [device newCommandQueue];
        NSError *error = nil;
        lib = [device newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\n"
            "vertex float4 cover(uint i [[vertex_id]]) { return float4(i == 1 ? 3 : -1, i == 2 ? 3 : -1, 0, 1); }\n"
            "fragment float4 addUnit() { return float4(.125,.25,.375,1); }\n"
            "fragment float4 addColor() { return float4(-.375,1.0,.003131,1); }\n"
            "fragment float4 perSample(uint i [[sample_id]]) { return (i & 1) ? float4(-.25,.625,.003131,1) : float4(3,-2,.0031307,1); }\n"
            "kernel void probe(texture2d<float, access::sample> t [[texture(0)]], sampler s [[sampler(0)]],"
            "device float4 *out [[buffer(0)]], uint3 p [[thread_position_in_grid]]) {"
            "out[8*p.y+p.x]=t.sample(s,float2((p.x+.5)/8,(p.y+.5)/4),level(0));"
            "out[32+8*p.y+p.x]=t.sample(s,float2((p.x+1.0)/8,(p.y+.5)/4),level(0)); }\n"
            "kernel void paint(texture2d<float,access::write> t [[texture(0)]],uint3 p [[thread_position_in_grid]]) {"
            "t.write(float4(.00313,1.125,-.25,1),p.xy); }\n" options:nil error:&error];
        if (!lib) { printf("library %s\n",error.localizedDescription.UTF8String); return 1; }
        probe = [device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"probe"] error:&error];
        paint = [device newComputePipelineStateWithFunction:[lib newFunctionWithName:@"paint"] error:&error];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear;
        sampler = [device newSamplerStateWithDescriptor:sd];
        if (!probe || !paint || !sampler) {
            printf("pipeline %s\n",error.localizedDescription.UTF8String);
            return 2;
        }
        const unsigned formats[] = {94,552,553,554,555,31,240,241};
        int failures = 0, tested = 0;
        for (unsigned i=0; i<sizeof(formats)/sizeof(*formats); ++i) @autoreleasepool {
            unsigned f = formats[i];
            if (argc > 1 && atoi(argv[1]) != f) continue;
            ++tested;
            BOOL blendOnly = argc > 2 && !strcmp(argv[2],"blend");
            if (blendOnly && (f == 240 || f == 241)) return 1;
            BOOL ok = blendOnly || paths(f);
            if (f != 240 && f != 241) {
                if (f == 94 || f == 31) ok &= draw(f,1,YES);
                for (unsigned n=1; n<=(blendOnly ? 1 : 4); n*=2) ok &= draw(f,n,NO);
            }
            printf("%s %u %s\n",blendOnly ? "blend" : "format",f,ok ? "passed" : "failed");
            if (!ok) ++failures;
        }
        return tested ? failures : 1;
    }
}
