// Pipeline reflection as the iOS 16 bindings and as the older arguments: the
// same buffers, textures, samplers and threadgroup memory with their types;
// an argument encoder made from a binding; and the small queries of functions,
// pipelines and command buffers that have one answer here.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#pragma clang diagnostic ignored "-Wunguarded-availability-new" // iOS 16
#pragma clang diagnostic ignored "-Wdeprecated-declarations"    // arguments, newComputePipelineState's reflection

static int failed;
#define CHECK(ok, ...) do { if (!(ok)) { printf("FAIL " __VA_ARGS__); puts(""); failed = 1; } } while (0)

static NSString *const source = @"#include <metal_stdlib>\nusing namespace metal;\n"
    "struct Light { float3 color; half2 angle; };\n"
    "struct Pack { device float *out [[id(0)]]; texture2d<float> map [[id(1)]]; float scale [[id(2)]]; };\n"
    "kernel void work(constant Light &light [[buffer(0)]], device uint *words [[buffer(3)]], constant Pack &pack [[buffer(5)]],\n"
    "                 texture2d<half, access::write> image [[texture(2)]], sampler smooth [[sampler(1)]],\n"
    "                 threadgroup float4 *room [[threadgroup(0)]], uint i [[thread_position_in_threadgroup]]) {\n"
    "    room[i] = light.color.x + light.angle.y; pack.out[i] = pack.scale + pack.map.sample(smooth, float2(.5)).x;\n"
    "    image.write(half4(room[i]), uint2(i, 0)); words[i] = i; }\n"
    "vertex float4 corner(constant float4 *at [[buffer(1)]], uint i [[vertex_id]]) { return at[i]; }\n"
    "fragment float4 color(texture2d<float> map [[texture(0)]], sampler smooth [[sampler(0)]]) { return map.sample(smooth, float2(.5)); }\n";

static id<MTLBinding> named(NSArray *list, NSString *name) {
    for (id<MTLBinding> b in list) if ([b.name isEqualToString:name]) return b;
    return nil;
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:source options:nil error:&error];
        id<MTLFunction> work = [library newFunctionWithName:@"work"];
        MTLComputePipelineReflection *compute = nil;
        const MTLPipelineOption all = MTLPipelineOptionArgumentInfo | MTLPipelineOptionBufferTypeInfo;
        id<MTLComputePipelineState> kernel = [device newComputePipelineStateWithFunction:work options:all reflection:&compute error:&error];
        if (!kernel) { printf("FAIL kernel %s\n", error.description.UTF8String); return 1; }

        NSArray<id<MTLBinding>> *bindings = compute.bindings;
        CHECK(bindings.count == 6 && compute.arguments.count == 6, "bindings %lu arguments %lu", (unsigned long)bindings.count, (unsigned long)compute.arguments.count);
        for (NSUInteger i = 0; i < bindings.count && i < compute.arguments.count; ++i) {
            MTLArgument *a = compute.arguments[i];
            CHECK([a.name isEqualToString:bindings[i].name] && a.index == bindings[i].index && (NSUInteger)a.type == (NSUInteger)bindings[i].type &&
                  (NSUInteger)a.access == (NSUInteger)bindings[i].access && a.active == bindings[i].used && bindings[i].argument, "argument %s", a.name.UTF8String);
        }
        id<MTLBufferBinding> light = (id)named(bindings, @"light"), words = (id)named(bindings, @"words"), pack = (id)named(bindings, @"pack");
        CHECK([light conformsToProtocol:@protocol(MTLBufferBinding)] && light.type == MTLBindingTypeBuffer && light.index == 0 && light.bufferDataSize == 32 &&
              light.bufferAlignment == 16 && light.bufferDataType == MTLDataTypeStruct && light.access == MTLArgumentAccessReadOnly, "constant structure");
        CHECK(light.bufferStructType.members.count == 2 && [light.bufferStructType memberByName:@"angle"].offset == 16 &&
              [light.bufferStructType memberByName:@"angle"].dataType == MTLDataTypeHalf2, "its members");
        CHECK(words.index == 3 && words.access == MTLArgumentAccessReadWrite && words.bufferDataType == MTLDataTypeUInt && words.bufferDataSize == 4, "device words");
        id<MTLTextureBinding> image = (id)named(bindings, @"image");
        CHECK(image.type == MTLBindingTypeTexture && image.index == 2 && image.textureType == MTLTextureType2D && image.textureDataType == MTLDataTypeHalf &&
              image.access == MTLArgumentAccessWriteOnly && !image.depthTexture && image.arrayLength == 1, "written texture");
        CHECK(named(bindings, @"smooth").type == MTLBindingTypeSampler && named(bindings, @"smooth").index == 1, "sampler");
        id<MTLThreadgroupBinding> room = (id)named(bindings, @"room");
        CHECK(room.type == MTLBindingTypeThreadgroupMemory && room.threadgroupMemoryDataSize == 16 && room.threadgroupMemoryAlignment == 16, "threadgroup memory %lu %lu",
              (unsigned long)room.threadgroupMemoryDataSize, (unsigned long)room.threadgroupMemoryAlignment);

        id<MTLArgumentEncoder> byBinding = [device newArgumentEncoderWithBufferBinding:pack], byIndex = [work newArgumentEncoderWithBufferIndex:5];
        CHECK(byBinding.encodedLength && byBinding.encodedLength == byIndex.encodedLength && byBinding.alignment == byIndex.alignment, "argument encoder of a binding");

        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [library newFunctionWithName:@"corner"];
        d.fragmentFunction = [library newFunctionWithName:@"color"];
        d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        MTLRenderPipelineReflection *render = nil;
        id<MTLRenderPipelineState> pipeline = [device newRenderPipelineStateWithDescriptor:d options:all reflection:&render error:&error];
        CHECK(render.vertexBindings.count == 1 && render.vertexBindings[0].index == 1 && render.fragmentBindings.count == 2 &&
              named(render.fragmentBindings, @"map").type == MTLBindingTypeTexture, "render bindings");
        CHECK(render.tileBindings && !render.tileBindings.count && render.meshBindings && !render.meshBindings.count && !render.objectBindings.count, "no tile or mesh bindings");
        d.fragmentFunction = nil;
        d.rasterizationEnabled = NO;
        d.colorAttachments[0].pixelFormat = MTLPixelFormatInvalid;
        CHECK([device newRenderPipelineStateWithDescriptor:d options:all reflection:&render error:&error] && render.fragmentBindings && !render.fragmentBindings.count,
              "no fragment function");

        CHECK(work.options == MTLFunctionOptionNone && pipeline.maxTotalThreadsPerThreadgroup == 0 && !pipeline.threadgroupSizeMatchesTileSize &&
              pipeline.maxTotalThreadsPerMeshThreadgroup == 0 && pipeline.maxTotalThreadsPerObjectThreadgroup == 0 && pipeline.maxTotalThreadgroupsPerMeshGrid == 0 &&
              pipeline.meshThreadExecutionWidth == 32 && [kernel imageblockMemoryLengthForDimensions:MTLSizeMake(32, 32, 1)] == 0, "pipeline queries");
        CHECK(device.maxArgumentBufferSamplerCount == 96, "maxArgumentBufferSamplerCount");

        MTLTextureDescriptor *t = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:4 height:4 mipmapped:NO];
        t.usage = MTLTextureUsageRenderTarget;
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = [device newTextureWithDescriptor:t];
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        id<MTLCommandBuffer> commands = [[device newCommandQueue] commandBuffer];
        id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
        [encoder setVertexAmplificationCount:1 viewMappings:NULL];
        [encoder endEncoding];
        [commands commit];
        [commands waitUntilCompleted];
        NSUInteger logs = 0;
        for (id<MTLFunctionLog> log in commands.logs) logs += log != nil;
        CHECK(commands.logs && !logs && commands.status == MTLCommandBufferStatusCompleted, "command buffer logs");
        if (!failed) puts("PASS pipeline reflection bindings");
        return failed;
    }
}
