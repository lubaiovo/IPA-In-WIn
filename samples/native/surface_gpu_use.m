// A surface counts as in use from the commit of a command buffer that reads or
// draws it until the GPU is done, so a CVPixelBufferPool does not hand it out.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurfaceRef.h>

static int fail(const char *what) { printf("surface gpu use failed: %s\n",what); return 1; }

int main(void) { @autoreleasepool {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    id<MTLCommandQueue> queue = [device newCommandQueue];
    IOSurfaceRef surfaces[2];
    id<MTLTexture> textures[2];
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
    d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    for (int i = 0; i < 2; ++i) {
        surfaces[i] = IOSurfaceCreate((__bridge CFDictionaryRef)@{(id)kIOSurfaceWidth:@64,(id)kIOSurfaceHeight:@64,(id)kIOSurfaceBytesPerElement:@4,(id)kIOSurfacePixelFormat:@((unsigned)'BGRA')});
        textures[i] = [device newTextureWithDescriptor:d iosurface:surfaces[i] plane:0];
        if (!textures[i]) return fail("texture");
        if (IOSurfaceIsInUse(surfaces[i])) return fail("in use before the commit");
    }
    id<MTLSharedEvent> event = [device newSharedEvent];
    id<MTLCommandBuffer> buffer = [queue commandBuffer];
    [buffer encodeWaitForEvent:event value:1];
    id<MTLBlitCommandEncoder> blit = [buffer blitCommandEncoder];
    [blit copyFromTexture:textures[0] sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1)
                toTexture:textures[1] destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
    [blit endEncoding];
    if (IOSurfaceIsInUse(surfaces[0]) || IOSurfaceIsInUse(surfaces[1])) return fail("in use while encoding");
    [buffer commit];
    if (!IOSurfaceIsInUse(surfaces[0]) || !IOSurfaceIsInUse(surfaces[1])) return fail("free while the GPU has the buffer");
    event.signaledValue = 1;
    [buffer waitUntilCompleted];
    if (IOSurfaceIsInUse(surfaces[0]) || IOSurfaceIsInUse(surfaces[1])) return fail("in use after completion");
    printf("surface gpu use passed\n");
    return 0;
} }
