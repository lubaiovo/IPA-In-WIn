// CPU indirect command buffers. Compute writes a colour for an indexed draw.
// The two lower quadrants check inherited state and the direct draw after it.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>

static NSString *const source =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
     "kernel void green(device float4 *p [[buffer(0)]]) { p[0]=float4(0,1,0,1); }"
     "vertex float4 cover(uint i [[vertex_id]],constant float &x [[buffer(0)]]) {"
     "  return float4(x+float(i&1), (i>=2?1:-1),0,1); }"
     "fragment float4 paint(constant float4 &c [[buffer(0)]]) { return c; }";

static id<MTLIndirectCommandBuffer> make(id<MTLDevice> dev, MTLIndirectCommandType types, BOOL inherit) {
    MTLIndirectCommandBufferDescriptor *desc = [MTLIndirectCommandBufferDescriptor new];
    desc.commandTypes = types;
    desc.inheritPipelineState = desc.inheritBuffers = inherit;
    if (types == MTLIndirectCommandTypeConcurrentDispatch) desc.maxKernelBufferBindCount = 1;
    else if (!inherit) desc.maxVertexBufferBindCount = desc.maxFragmentBufferBindCount = 1;
    return [dev newIndirectCommandBufferWithDescriptor:desc maxCommandCount:5 options:MTLResourceStorageModeShared];
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        NSError *error = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:source options:nil error:&error];
        if (!lib) { printf("FAIL library %s\n", error.localizedDescription.UTF8String); return 1; }
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [lib newFunctionWithName:@"cover"];
        d.fragmentFunction = [lib newFunctionWithName:@"paint"];
        d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        d.supportIndirectCommandBuffers = YES;
        id<MTLRenderPipelineState> render = [dev newRenderPipelineStateWithDescriptor:d error:&error];
        MTLComputePipelineDescriptor *k = [MTLComputePipelineDescriptor new];
        k.computeFunction = [lib newFunctionWithName:@"green"];
        k.supportIndirectCommandBuffers = YES;
        id<MTLComputePipelineState> compute = [dev newComputePipelineStateWithDescriptor:k options:0 reflection:NULL error:&error];
        if (!render.supportIndirectCommandBuffers || !compute.supportIndirectCommandBuffers) {
            printf("FAIL pipeline %s\n", error.localizedDescription.UTF8String);
            return 1;
        }
        float data[][4] = {{-1}, {0}, {1,0,0,1}, {0}, {0,0,1,1}, {1,1,1,1}};
        id<MTLBuffer> args = [dev newBufferWithBytes:data length:sizeof data options:MTLResourceStorageModeShared];
        id<MTLBuffer> indices = [dev newBufferWithBytes:(uint16_t[]){9,9,1,2,3,4} length:12 options:MTLResourceStorageModeShared];
        id<MTLIndirectCommandBuffer> work = make(dev, MTLIndirectCommandTypeConcurrentDispatch, NO);
        id<MTLIndirectComputeCommand> job = [work indirectComputeCommandAtIndex:2];
        [job setComputePipelineState:compute];
        [job setKernelBuffer:args offset:48 atIndex:0];
        [job concurrentDispatchThreadgroups:MTLSizeMake(1,1,1) threadsPerThreadgroup:MTLSizeMake(1,1,1)];
        id<MTLIndirectCommandBuffer> draws = make(dev, MTLIndirectCommandTypeDraw | MTLIndirectCommandTypeDrawIndexed, NO);
        id<MTLIndirectCommandBuffer> inherited = make(dev, MTLIndirectCommandTypeDraw, YES);
        if (draws.size != 5 || !work || !inherited) return 1;
        [[inherited indirectRenderCommandAtIndex:0] drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0
                                                   vertexCount:4 instanceCount:1 baseInstance:0];
        for (int i = 1; i <= 4; ++i) {
            id<MTLIndirectRenderCommand> slot = [draws indirectRenderCommandAtIndex:i];
            [slot setRenderPipelineState:render];
            [slot setVertexBuffer:args offset:0 atIndex:0];
            [slot setFragmentBuffer:args offset:i == 1 ? 32 : 80 atIndex:0];
            [slot drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4 instanceCount:1 baseInstance:0];
        }
        MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                   width:8 height:8 mipmapped:NO];
        t.usage = MTLTextureUsageRenderTarget;
        id<MTLTexture> target = [dev newTextureWithDescriptor:t];
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        id<MTLComputeCommandEncoder> c = [cb computeCommandEncoderWithDispatchType:MTLDispatchTypeConcurrent];
        [c useResource:args usage:MTLResourceUsageWrite];
        [c executeCommandsInBuffer:work withRange:NSMakeRange(1,3)];
        [c endEncoding];
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = target;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:pass];
        [e useResource:args usage:MTLResourceUsageRead];
        [e useResource:indices usage:MTLResourceUsageRead];
        [e setViewport:(MTLViewport){0,0,8,4,0,1}];
        [e setRenderPipelineState:render];
        [e setVertexBuffer:args offset:0 atIndex:0];
        [e setFragmentBuffer:args offset:64 atIndex:0];
        [e executeCommandsInBuffer:draws withRange:NSMakeRange(1,3)];
        [e setViewport:(MTLViewport){0,4,8,4,0,1}];
        [e executeCommandsInBuffer:inherited withRange:NSMakeRange(0,1)];
        [e setFragmentBuffer:args offset:80 atIndex:0];
        [e setViewport:(MTLViewport){4,4,8,4,0,1}];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e endEncoding];
        // Replace slot 2 after execute, clear 3, leave 4 out of range.
        id<MTLIndirectRenderCommand> slot = [draws indirectRenderCommandAtIndex:2];
        [draws resetWithRange:NSMakeRange(2,2)];
        [slot setRenderPipelineState:render];
        [slot setVertexBuffer:args offset:16 atIndex:0];
        [slot setFragmentBuffer:args offset:48 atIndex:0];
        [slot drawIndexedPrimitives:MTLPrimitiveTypeTriangleStrip indexCount:4 indexType:MTLIndexTypeUInt16
                       indexBuffer:indices indexBufferOffset:4 instanceCount:1 baseVertex:-1 baseInstance:0];
        [cb commit];
        [cb waitUntilCompleted];
        uint32_t pixels[8][8] = {0};
        [target getBytes:pixels bytesPerRow:32 fromRegion:MTLRegionMake2D(0,0,8,8) mipmapLevel:0];
        const uint32_t colors[] = {0xff0000ff,0xff00ff00,0xffff0000,0xffffffff};
        for (int y = 0; y < 8; ++y) for (int x = 0; x < 8; ++x) {
            uint32_t expected = colors[(y/4)*2 + x/4];
            if (pixels[y][x] != expected) {
                printf("FAIL (%d,%d) %08x expected %08x\n",x,y,pixels[y][x],expected);
                return 1;
            }
        }
        printf("PASS CPU ICB compute and render: 64 RGBA pixels\n");
    }
    return 0;
}
