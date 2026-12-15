#import <Metal/Metal.h>
#include <stdio.h>

@protocol GroupDevice
- (id)newResourceGroupFromResources:(const id __unsafe_unretained *)resources count:(NSUInteger)count;
@end

static BOOL verifyGroup(void) {
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    __weak id weakBuffer, weakTexture;
    __attribute__((objc_precise_lifetime)) id group;
    @autoreleasepool {
        id<MTLBuffer> buffer = [dev newBufferWithLength:64 options:MTLResourceStorageModeShared];
        id<MTLTexture> tex = [dev newTextureWithDescriptor:[MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:4 height:4 mipmapped:NO]];
        weakBuffer = buffer; weakTexture = tex;
        id __unsafe_unretained objects[] = {buffer, tex};
        group = [(id<GroupDevice>)dev newResourceGroupFromResources:objects count:2];
        if (!buffer || !tex || !group) return NO;
    }
    @autoreleasepool { if (!weakBuffer || !weakTexture) return NO; }
    group = nil;
    return !weakBuffer && !weakTexture;
}

static int verify(MTLPixelFormat format) {
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format
        width:4 height:2 mipmapped:NO];
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsagePixelFormatView;
    id<MTLTexture> image = [dev newTextureWithDescriptor:desc];
    id<MTLTexture> bits = [image newTextureViewWithPixelFormat:MTLPixelFormatR32Uint];
    if (!image || bits.parentTexture != image || bits.pixelFormat != MTLPixelFormatR32Uint) return 1;
    NSString *src = @"#include <metal_stdlib>\nusing namespace metal;\n"
        "kernel void fill(texture2d<uint, access::write> image [[texture(0)]], uint2 p [[thread_position_in_grid]]) {"
        "image.write(uint4(0x40003c00u + p.x + p.y * 4u),p); }";
    NSError *error = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&error];
    id<MTLComputePipelineState> pipe = [dev newComputePipelineStateWithFunction:[lib newFunctionWithName:@"fill"] error:&error];
    if (!pipe) { printf("%s\n",error.localizedDescription.UTF8String); return 2; }
    id<MTLCommandQueue> queue = [dev newCommandQueue];
    id<MTLCommandBuffer> cmd = [queue commandBuffer];
    id<MTLComputeCommandEncoder> encoder = [cmd computeCommandEncoder];
    [encoder setComputePipelineState:pipe];
    [encoder setTexture:bits atIndex:0];
    [encoder dispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(4,2,1)];
    [encoder endEncoding];
    [cmd commit]; [cmd waitUntilCompleted];
    if (cmd.status != MTLCommandBufferStatusCompleted) return 3;
    uint32_t values[8] = {};
    [image getBytes:values bytesPerRow:16 fromRegion:MTLRegionMake2D(0,0,4,2) mipmapLevel:0];
    for (unsigned i = 0; i < 8; ++i) if (values[i] != 0x40003c00u + i) return 4;
    return 0;
}

int main(void) { @autoreleasepool {
    if (!verifyGroup()) return 9;
    // A depth/stencil attachment can be requested with a broad usage mask.
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8
        width:40 height:24 mipmapped:NO];
    desc.storageMode = MTLStorageModePrivate;
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget;
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    id<MTLTexture> depth = [dev newTextureWithDescriptor:desc];
    if (!depth || depth.usage != desc.usage || depth.allocatedSize < 40*24*5) return 10;
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.depthAttachment.texture = depth;
    pass.depthAttachment.loadAction = MTLLoadActionClear;
    pass.depthAttachment.storeAction = MTLStoreActionStore;
    pass.depthAttachment.clearDepth = 0.25;
    id<MTLCommandBuffer> cmd = [[dev newCommandQueue] commandBuffer];
    [[cmd renderCommandEncoderWithDescriptor:pass] endEncoding];
    [cmd commit]; [cmd waitUntilCompleted];
    if (cmd.status != MTLCommandBufferStatusCompleted) return 11;
    int status = verify(MTLPixelFormatRG16Float);
    if (status) return status;
    status = verify(MTLPixelFormatRGBA8Unorm);
    if (status) return status + 4;
    puts("R32Uint GPU writes visible as eight RG16Float pixel pairs and eight RGBA8 pixels");
    return 0;
} }
