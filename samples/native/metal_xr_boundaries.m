// ABI mixing, XR write boundaries and host compositing. The AIR blend
// function in air/stages.cl computes previous * 0.5 + tint.
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include "../../native/guest/shim/metal_bridge.h"
#include "attached_abi.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

@protocol WideDevice
- (BOOL)supportsExtendedXR10Formats;
@end
// The sample runs on 21D61. The cross linker does not provide the
// compiler-rt availability helper for an iOS 14 deployment target.
@protocol WideBarrier
- (void)memoryBarrierWithResources:(const id<MTLResource> *)resources count:(NSUInteger)count
                       afterStages:(MTLRenderStages)after beforeStages:(MTLRenderStages)before;
@end
@protocol WideTexture
- (uint64_t)handle;
@end
static id<MTLDevice> device;
static id<MTLCommandQueue> queue;
static BOOL done(id<MTLCommandBuffer> cmd) {
    [cmd commit];
    [cmd waitUntilCompleted];
    return cmd.status == MTLCommandBufferStatusCompleted;
}
static MTLTextureDescriptor *desc(unsigned f, unsigned n, MTLTextureUsage usage) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:f width:n height:n mipmapped:NO];
    d.usage = usage;
    return d;
}
static MTLRenderPassDescriptor *pass(id<MTLTexture> t) {
    MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
    p.colorAttachments[0].texture = t;
    p.colorAttachments[0].loadAction = MTLLoadActionClear;
    p.colorAttachments[0].storeAction = MTLStoreActionStore;
    p.colorAttachments[0].clearColor = MTLClearColorMake(0,0,0,1);
    return p;
}
static BOOL linearBuffers(void) {
    const unsigned formats[] = {94,552,553,554,555};
    for (int i = 0; i < 5; ++i) {
        const unsigned f = formats[i], b = f==552 || f==553 ? 64 : 32;
        MTLTextureDescriptor *d = desc(f,8,MTLTextureUsageRenderTarget);
        d.height = 2;
        const unsigned length = 64+64+b;
        id<MTLBuffer> bytes = [device newBufferWithLength:length options:0];
        id<MTLBuffer> shortOne = [device newBufferWithLength:length-1 options:0];
        if ([shortOne newTextureWithDescriptor:d offset:64 bytesPerRow:64] ||
            [bytes newTextureWithDescriptor:d offset:64 bytesPerRow:b-1] ||
            [bytes newTextureWithDescriptor:d offset:64 bytesPerRow:NSUIntegerMax]) return NO;
        if (b == 64 && [[device newBufferWithLength:96 options:0] newTextureWithDescriptor:d offset:0 bytesPerRow:64]) return NO;
        memset(bytes.contents,0xa5,length);
        id<MTLTexture> t = [bytes newTextureWithDescriptor:d offset:64 bytesPerRow:64];
        if (!t) return NO;
        id<MTLCommandBuffer> cmd = [queue commandBuffer];
        [[cmd renderCommandEncoderWithDescriptor:pass(t)] endEncoding];
        if (!done(cmd)) return NO;
        const unsigned char *p = bytes.contents;
        const uint64_t black = b==64 ? ((uint64_t)894<<54)|((uint64_t)384<<38)|(384<<22)|(384<<6) :
                               f==94 ? 0xc0000000u : (384<<20)|(384<<10)|384;
        for (int x=0; x<length; ++x) {
            unsigned char wanted = x<64 || (x%64)>=b ? 0xa5 : ((const unsigned char *)&black)[x%(b/8)];
            if (p[x]!=wanted) { printf("linear f=%u x=%d got=%d want=%d\n",f,x,p[x],wanted); return NO; }
        }
    }
    return YES;
}

// Exercise the interval between Schedule and Complete directly. The shim
// normally retires a WritesShared ticket before the same queue can read it.
static BOOL crossQueue(void) {
    uint64_t (*bridge)(uint64_t,uint64_t,uint64_t,uint64_t) = dlsym(RTLD_DEFAULT,"ipa_bridge");
    __attribute__((objc_precise_lifetime)) id<MTLCommandQueue> other = [device newCommandQueue];
    id<MTLBuffer> source = [device newBufferWithLength:128 options:0];
    id<MTLBuffer> copy = [device newBufferWithLength:128 options:0];
    __attribute__((objc_precise_lifetime)) id<MTLTexture> t =
        [source newTextureWithDescriptor:desc(552,1,MTLTextureUsageRenderTarget) offset:64 bytesPerRow:64];
    if (!bridge || !other || !t || !copy) return NO;
    memset(source.contents,0xa5,128);
    IPAMetalCommand clear = {.kind=IPAMetalClearColor, .clear={[(id<WideTexture>)t handle], {1,0,0,1}}};
    IPAMetalCommand read = {.kind=IPAMetalCopyBuffer, .copy={[(id<WideTexture>)source handle],
                                                           [(id<WideTexture>)copy handle],0,0,128}};
    uint64_t a = bridge(IPAMetalSchedule,[(id<WideTexture>)queue handle],(uintptr_t)&clear,1);
    uint64_t b = bridge(IPAMetalSchedule,[(id<WideTexture>)other handle],(uintptr_t)&read,1);
    double times[2];
    bridge(IPAMetalComplete,b,(uintptr_t)times,0);
    uint64_t red = ((uint64_t)894<<54)|((uint64_t)894<<38)|(384<<22)|(384<<6);
    uint8_t expected[128];
    memset(expected,0xa5,sizeof expected);
    memcpy(expected+64,&red,8);
    memset(source.contents,0x5a,128); // A must not publish the same rows twice.
    bridge(IPAMetalComplete,a,(uintptr_t)times,0);
    if (!(a & b & IPAMetalTicketWritesShared) || memcmp(copy.contents,expected,128)) return NO;
    for (int i=0;i<128;i++) if (((uint8_t *)source.contents)[i]!=0x5a) return NO;
    puts("wide cross-queue publication passed");
    return YES;
}
static BOOL mipmaps(void) {
    MTLTextureDescriptor *d = desc(554,4,MTLTextureUsageShaderRead);
    d.mipmapLevelCount = 3;
    id<MTLTexture> t = [device newTextureWithDescriptor:d];
    uint32_t data[16];
    for (int i=0;i<16;i++) data[i] = 384 + ((i&1) || (i>=8 && i%4>=2));
    [t replaceRegion:MTLRegionMake2D(0,0,4,4) mipmapLevel:0 withBytes:data bytesPerRow:16];
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    id<MTLBlitCommandEncoder> enc = [cmd blitCommandEncoder];
    [enc generateMipmapsForTexture:t];
    [enc endEncoding];
    if (!done(cmd)) return NO;
    uint32_t code = 0;
    [t getBytes:&code bytesPerRow:4 fromRegion:MTLRegionMake2D(0,0,1,1) mipmapLevel:2];
    printf("mip code %u\n",code & 1023);
    return (code & 1023) == 384;
}
static BOOL fetch(void) {
    id<MTLLibrary> lib = [device newDefaultLibrary];
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [lib newFunctionWithName:@"vertex_main"];
    d.fragmentFunction = [lib newFunctionWithName:@"blend"];
    d.colorAttachments[0].pixelFormat = 552;
    MTLVertexDescriptor *v = [MTLVertexDescriptor vertexDescriptor];
    v.attributes[0].format = MTLVertexFormatFloat3;
    v.attributes[1].format = MTLVertexFormatUChar4Normalized;
    v.attributes[1].offset = 12;
    v.layouts[0].stride = 16;
    d.vertexDescriptor = v;
    NSError *error = nil;
    id<MTLRenderPipelineState> state = [device newRenderPipelineStateWithDescriptor:d error:&error];
    if (!state) { printf("fetch %s\n",error.localizedDescription.UTF8String); return NO; }
    id<MTLTexture> t = [device newTextureWithDescriptor:desc(552,8,MTLTextureUsageRenderTarget)];
    const float corners[][4] = {{-1,-1},{-1,1},{1,-1},{1,1}}, none[4]={0}, red[4]={2};
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    MTLRenderPassDescriptor *p = pass(t);
    for (int i=0;i<2;i++) {
        if (i) p.colorAttachments[0].loadAction = MTLLoadActionLoad;
        id<MTLRenderCommandEncoder> e = [cmd renderCommandEncoderWithDescriptor:p];
        [e setRenderPipelineState:state];
        [e setVertexBytes:corners length:sizeof corners atIndex:0];
        [e setVertexBytes:none length:16 atIndex:2];
        [e setFragmentBytes:i ? none : red length:16 atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e endEncoding];
    }
    if (!done(cmd)) return NO;
    uint64_t data[64];
    [t getBytes:data bytesPerRow:64 fromRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0];
    for (int i=0;i<64;i++) {
        int r = (data[i]>>38)&1023;
        if (r<703 || r>704) { printf("fetch pixel %d code %d\n",i,r); return NO; }
    }
    puts("XR two-pass fetch passed");
    return YES;
}
static BOOL draws(void) {
    NSError *error = nil;
    id<MTLLibrary> lib = [device newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\n"
        "vertex float4 vs(uint i [[vertex_id]], constant float2 *p [[buffer(0)]]) { return float4(p[i],0,1); }\n"
        "fragment float4 fs(constant float4 &c [[buffer(0)]]) { return c; }\n"
        "fragment float4 ms(uint s [[sample_id]]) { return float4((s & 1) ? 2.0 : 0.0,0,0,1); }\n"
        "fragment float4 store(texture2d<float, access::write> mark [[texture(1)]]) {"
        "mark.write(float4(2,0,0,1),uint2(0,0)); return float4(0,0,0,1); }\n"
        "fragment float4 load(texture2d<float, access::read> mark [[texture(1)]]) {"
        "return mark.read(uint2(0,0)) - float4(1,0,0,0); }" options:nil error:&error];
    if (!lib) { printf("source %s\n",error.localizedDescription.UTF8String); return NO; }
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [lib newFunctionWithName:@"vs"];
    d.colorAttachments[0].pixelFormat = 554;
    id<MTLRenderPipelineState> states[4];
    for (int i=0;i<4;i++) {
        d.fragmentFunction = [lib newFunctionWithName:i<2 ? @"fs" : i==2 ? @"store" : @"load"];
        d.colorAttachments[0].blendingEnabled = i==1;
        d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOne;
        states[i] = [device newRenderPipelineStateWithDescriptor:d error:&error];
        if (!states[i]) { printf("pipeline %s\n",error.localizedDescription.UTF8String); return NO; }
    }
    id<MTLTexture> mark = [device newTextureWithDescriptor:desc(552,1,MTLTextureUsageShaderRead|MTLTextureUsageShaderWrite)];
    const float positions[] = {-1,-1, 3,-1, -1,3}, a[4]={2}, b[4]={-1};
    for (unsigned test=0;test<3;test++) {
        id<MTLTexture> t = [device newTextureWithDescriptor:desc(554,1,MTLTextureUsageRenderTarget)];
        id<MTLCommandBuffer> cmd = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e = [cmd renderCommandEncoderWithDescriptor:pass(t)];
        [e setVertexBytes:positions length:sizeof positions atIndex:0];
        if (test==2) [e setFragmentTexture:mark atIndex:1];
        for (int i=0;i<2;i++) {
            [e setRenderPipelineState:states[(test==2 ? 2 : 0)+i]];
            [e setFragmentBytes:i ? b : a length:16 atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            if (!i && test==1) { [e pushDebugGroup:@"group"]; [e insertDebugSignpost:@"marker"]; [e popDebugGroup]; }
            if (!i && test==2) {
                id<MTLResource> __unsafe_unretained resources[] = {mark};
                [(id<WideBarrier>)e memoryBarrierWithResources:resources count:1
                    afterStages:MTLRenderStageFragment beforeStages:MTLRenderStageFragment];
            }
        }
        [e endEncoding];
        if (!done(cmd)) return NO;
        uint32_t data=0;
        [t getBytes:&data bytesPerRow:4 fromRegion:MTLRegionMake2D(0,0,1,1) mipmapLevel:0];
        printf("draw %u red %u\n",test,data>>20);
        if ((data>>20)!=513) return NO;
    }
    // Half the samples exceed the XR maximum. Clipping only after
    // ResolveSubresource would produce red code 894 instead of 703/704.
    for (unsigned n=2;n<=4;n*=2) {
        d.fragmentFunction = [lib newFunctionWithName:@"ms"];
        d.rasterSampleCount = n;
        id<MTLRenderPipelineState> state = [device newRenderPipelineStateWithDescriptor:d error:&error];
        if (!state) { printf("MSAA pipeline %s\n",error.localizedDescription.UTF8String); return NO; }
        MTLTextureDescriptor *td = desc(554,4,MTLTextureUsageRenderTarget);
        id<MTLTexture> resolved = [device newTextureWithDescriptor:td];
        td.textureType = MTLTextureType2DMultisample;
        td.sampleCount = n;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> target = [device newTextureWithDescriptor:td];
        MTLRenderPassDescriptor *p = pass(target);
        p.colorAttachments[0].resolveTexture = resolved;
        p.colorAttachments[0].storeAction = MTLStoreActionMultisampleResolve;
        id<MTLCommandBuffer> cmd = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e = [cmd renderCommandEncoderWithDescriptor:p];
        [e setRenderPipelineState:state];
        [e setVertexBytes:positions length:sizeof positions atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        [e endEncoding];
        if (!done(cmd)) return NO;
        uint32_t data[16];
        [resolved getBytes:data bytesPerRow:16 fromRegion:MTLRegionMake2D(0,0,4,4) mipmapLevel:0];
        printf("MSAA %u red %u\n",n,data[0]>>20);
        for (int i=0;i<16;i++) if ((data[i]>>20)<703 || (data[i]>>20)>704) return NO;
    }
    return YES;
}
static BOOL compose(void) {
    CAMetalLayer *layer = [CAMetalLayer layer];
    layer.device = device;
    layer.drawableSize = CGSizeMake(32,32);
    layer.pixelFormat = 555;
    CGColorSpaceRef linear = CGColorSpaceCreateWithName(kCGColorSpaceExtendedLinearSRGB);
    layer.colorspace = linear;
    CGColorSpaceRelease(linear);
    id<CAMetalDrawable> drawable = layer.nextDrawable;
    layer.colorspace = NULL;
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    MTLRenderPassDescriptor *p = pass(drawable.texture);
    p.colorAttachments[0].clearColor = MTLClearColorMake(.25,.25,.25,1);
    [[cmd renderCommandEncoderWithDescriptor:p] endEncoding];
    if (!done(cmd)) return NO;
    [drawable present];
    id (*snapshot)(CAMetalLayer *) = dlsym(RTLD_DEFAULT,"ipa_drawable_image");
    BOOL (*enqueue)(CAMetalLayer *,NSMutableArray *) = dlsym(RTLD_DEFAULT,"ipa_queue_drawable");
    setenv("IPA_TRACE_GPU_WINDOWS","1",1);
    if (!snapshot || !enqueue || enqueue(layer,[NSMutableArray array])) return NO;
    CGImageRef image = (__bridge CGImageRef)snapshot(layer);
    if (!image || !CFEqual(CGColorSpaceGetName(CGImageGetColorSpace(image)),kCGColorSpaceExtendedLinearSRGB)) return NO;
    CFDataRef pixels = CGDataProviderCopyData(CGImageGetDataProvider(image));
    int gray = CFDataGetBytePtr(pixels)[0];
    CFRelease(pixels);
    printf("linear snapshot %d\n",gray);
    if (gray<136 || gray>138) return NO;
    // As with an upper CAMetalLayer, snapshot a completed render target.
    id<MTLTexture> gpu = [device newTextureWithDescriptor:desc(70,1,MTLTextureUsageRenderTarget)];
    cmd = [queue commandBuffer];
    p = pass(gpu);
    p.colorAttachments[0].clearColor = MTLClearColorMake(128./255,128./255,128./255,1);
    [[cmd renderCommandEncoderWithDescriptor:p] endEncoding];
    if (!done(cmd)) return NO;
    uint32_t gray128=0xff808080, halfGray=0x80404040, mask=0x80000000, empty=0;
    IPAFilteredOverlayLayer planes[4]={0};
    uint32_t *values[4]={&gray128,&halfGray,&mask,&empty};
    for (int i=0;i<4;i++) planes[i].plane=(IPAMetalOverlayLayer){0,{(uintptr_t)values[i],1,1},i*.25f,0,.25f,1};
    planes[2].plane.texture=[(id<WideTexture>)gpu handle];
    planes[2].backdrop=2;
    uint64_t (*bridge)(uint64_t,uint64_t,uint64_t,uint64_t)=dlsym(RTLD_DEFAULT,"ipa_bridge");
    return bridge && !bridge(IPAMetalFilteredOverlayLayers,(uintptr_t)planes,4,0);
}
int main(int argc,char **argv) {
    @autoreleasepool {
        device=MTLCreateSystemDefaultDevice();
        queue=[device newCommandQueue];
        BOOL support=[(id<WideDevice>)device supportsExtendedXR10Formats];
        printf("ABI %llu XR %d\n",attached_abi(),support);
        if (argc>1 && !strcmp(argv[1],"legacy")) {
            if (!device || attached_abi()!=31 || support) return 8;
            for (int f=554;f<=555;f++) {
                id<MTLTexture> t=[device newTextureWithDescriptor:desc(f,1,MTLTextureUsageShaderRead)];
                uint32_t pixel=0x12345678, back=0;
                [t replaceRegion:MTLRegionMake2D(0,0,1,1) mipmapLevel:0 withBytes:&pixel bytesPerRow:4];
                [t getBytes:&back bytesPerRow:4 fromRegion:MTLRegionMake2D(0,0,1,1) mipmapLevel:0];
                if (pixel!=back) return 9;
            }
            puts("legacy XR read passed");
            return 0;
        }
        if (!support || attached_abi()!=31) return 1;
        if (!linearBuffers()) return 2;
        if (!crossQueue()) return 7;
        if (!mipmaps()) return 3;
        if (!fetch()) return 4;
        if (!draws()) return 5;
        if (!compose()) return 6;
        puts("wide edges passed");
    }
    return 0;
}
