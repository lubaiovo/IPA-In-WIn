// Draws that sample the texture they draw into. The GPU of a device keeps the
// drawing of a pass in tile memory until the pass ends, so the samples see what
// the texture held before the pass: also behind other draws of the pass and
// behind its clear. The next pass sees all of it. OpenGL ES Apps do so in
// effects over a whole picture (Kwaiying).
#import <Metal/Metal.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

static int wrong = 0, checked = 0;
static void judge(const char *title, id<MTLTexture> texture, NSUInteger level, NSUInteger slice, float (^want)(int x, int y)) {
    const int n = (int)texture.width >> level;
    float seen[16 * 16];
    [texture getBytes:seen bytesPerRow:(NSUInteger)n * 4 bytesPerImage:0 fromRegion:MTLRegionMake2D(0, 0, (NSUInteger)n, (NSUInteger)n) mipmapLevel:level slice:slice];
    for (int y = 0; y < n; ++y) for (int x = 0; x < n; ++x) {
        ++checked;
        if (fabsf(seen[y * n + x] - want(x, y)) < 1e-4f) continue;
        if (++wrong <= 12) printf("%s at %d %d: %g instead of %g\n", title, x, y, seen[y * n + x], want(x, y));
    }
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        NSError *error = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\n"
            "struct V { float4 at [[position]]; };\n"
            "vertex V cover(uint n [[vertex_id]], constant float &z [[buffer(0)]]) { return {float4(n == 1 ? 3 : -1, n == 2 ? 3 : -1, z, 1)}; }\n"
            "fragment float next(V in [[stage_in]], texture2d<float> t [[texture(3)]]) { uint2 p = uint2(in.at.xy); return t.read(uint2((p.x + 1) % t.get_width(), p.y)).x + 100; }\n"
            "fragment float halved(V in [[stage_in]], texture2d<float> t [[texture(3)]]) { return t.read(uint2(in.at.xy) * 2, 0).x + 1000; }\n"
            "fragment float layer(V in [[stage_in]], texture2d_array<float> t [[texture(3)]]) { return t.read(uint2(in.at.xy), 0).x + t.read(uint2(in.at.xy), 1).x; }\n"
            "fragment float far(V in [[stage_in]], depth2d<float> t [[texture(3)]]) { return t.read(uint2(in.at.xy)); }\n"
            "fragment float plain(V in [[stage_in]]) { return 7; }\n" options:nil error:&error];
        if (!lib) { printf("library: %s\n", error.localizedDescription.UTF8String); return 1; }
        id<MTLRenderPipelineState> (^pipeline)(NSString *, BOOL) = ^(NSString *name, BOOL depth) {
            MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
            d.vertexFunction = [lib newFunctionWithName:@"cover"];
            d.fragmentFunction = [lib newFunctionWithName:name];
            d.colorAttachments[0].pixelFormat = MTLPixelFormatR32Float;
            if (depth) d.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
            NSError *problem = nil;
            id<MTLRenderPipelineState> state = [dev newRenderPipelineStateWithDescriptor:d error:&problem];
            if (!state) { printf("pipeline %s: %s\n", name.UTF8String, problem.localizedDescription.UTF8String); exit(1); }
            return state;
        };
        id<MTLRenderPipelineState> next = pipeline(@"next", NO), halved = pipeline(@"halved", NO), layer = pipeline(@"layer", NO),
                                   plain = pipeline(@"plain", NO), far = pipeline(@"far", YES);
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        id<MTLTexture> (^texture)(MTLTextureType, MTLPixelFormat) = ^(MTLTextureType type, MTLPixelFormat format) {
            MTLTextureDescriptor *d = [MTLTextureDescriptor new];
            d.textureType = type;
            d.pixelFormat = format;
            d.width = d.height = 16;
            d.mipmapLevelCount = format == MTLPixelFormatR32Float ? 3 : 1;
            if (type == MTLTextureType2DArray) d.arrayLength = 3;
            d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
            d.storageMode = format == MTLPixelFormatR32Float ? MTLStorageModeShared : MTLStorageModePrivate;
            return [dev newTextureWithDescriptor:d];
        };
        void (^fill)(id<MTLTexture>, NSUInteger) = ^(id<MTLTexture> t, NSUInteger slice) { // x + 16y, and 1000 for each slice
            float values[256];
            for (int k = 0; k < 256; ++k) values[k] = k + 1000.0f * slice;
            [t replaceRegion:MTLRegionMake2D(0, 0, 16, 16) mipmapLevel:0 slice:slice withBytes:values bytesPerRow:64 bytesPerImage:0];
        };
        id<MTLRenderCommandEncoder> (^begin)(id<MTLCommandBuffer>, id<MTLTexture>, NSUInteger, NSUInteger, MTLLoadAction) =
            ^(id<MTLCommandBuffer> commands, id<MTLTexture> t, NSUInteger level, NSUInteger slice, MTLLoadAction load) {
            MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = t;
            pass.colorAttachments[0].level = level;
            pass.colorAttachments[0].slice = slice;
            pass.colorAttachments[0].loadAction = load;
            pass.colorAttachments[0].clearColor = MTLClearColorMake(5, 5, 5, 5);
            return [commands renderCommandEncoderWithDescriptor:pass];
        };
        void (^draw)(id<MTLRenderCommandEncoder>, id<MTLRenderPipelineState>, id<MTLTexture>, float) =
            ^(id<MTLRenderCommandEncoder> encoder, id<MTLRenderPipelineState> state, id<MTLTexture> t, float z) {
            [encoder setRenderPipelineState:state];
            [encoder setVertexBytes:&z length:4 atIndex:0];
            [encoder setFragmentTexture:t atIndex:3];
            [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
        };
        void (^finish)(id<MTLCommandBuffer>) = ^(id<MTLCommandBuffer> commands) {
            [commands commit];
            [commands waitUntilCompleted];
            if (commands.error) { printf("commands: %s\n", commands.error.localizedDescription.UTF8String); exit(1); }
        };

        // One draw; then one behind another draw, and one behind the clear.
        for (int kind = 0; kind < 3; ++kind) {
            id<MTLTexture> t = texture(MTLTextureType2D, MTLPixelFormatR32Float);
            fill(t, 0);
            id<MTLCommandBuffer> commands = [queue commandBuffer];
            id<MTLRenderCommandEncoder> encoder = begin(commands, t, 0, 0, kind == 2 ? MTLLoadActionClear : MTLLoadActionLoad);
            if (kind == 1) draw(encoder, plain, nil, 0);
            draw(encoder, next, t, 0);
            [encoder endEncoding];
            finish(commands);
            judge(kind == 0 ? "one draw" : kind == 1 ? "behind a draw" : "behind the clear", t, 0, 0, ^(int x, int y) { return (float)((x + 1) % 16 + 16 * y + 100); });
        }
        // Three passes of one command buffer, each over the result of the one
        // before; the second samples a view of the texture.
        id<MTLTexture> t = texture(MTLTextureType2D, MTLPixelFormatR32Float);
        fill(t, 0);
        id<MTLTexture> view = [t newTextureViewWithPixelFormat:MTLPixelFormatR32Float];
        id<MTLCommandBuffer> commands = [queue commandBuffer];
        for (int k = 0; k < 3; ++k) {
            id<MTLRenderCommandEncoder> encoder = begin(commands, t, 0, 0, MTLLoadActionLoad);
            draw(encoder, next, k == 1 ? view : t, 0);
            [encoder endEncoding];
        }
        finish(commands);
        judge("three passes", t, 0, 0, ^(int x, int y) { return (float)((x + 3) % 16 + 16 * y + 300); });

        // Two encoders of one parallel pass, behind its clear: the second adds
        // to nothing the first drew.
        t = texture(MTLTextureType2D, MTLPixelFormatR32Float);
        fill(t, 0);
        commands = [queue commandBuffer];
        MTLRenderPassDescriptor *shared = [MTLRenderPassDescriptor renderPassDescriptor];
        shared.colorAttachments[0].texture = t;
        shared.colorAttachments[0].loadAction = MTLLoadActionClear;
        shared.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLParallelRenderCommandEncoder> parallel = [commands parallelRenderCommandEncoderWithDescriptor:shared];
        id<MTLRenderCommandEncoder> first = [parallel renderCommandEncoder], second = [parallel renderCommandEncoder];
        draw(first, plain, nil, 0);
        draw(second, next, t, 0);
        [second endEncoding];
        [first endEncoding];
        [parallel endEncoding];
        finish(commands);
        judge("a parallel pass", t, 0, 0, ^(int x, int y) { return (float)((x + 1) % 16 + 16 * y + 100); });

        // Each level from the one above, with the whole texture bound.
        t = texture(MTLTextureType2D, MTLPixelFormatR32Float);
        fill(t, 0);
        commands = [queue commandBuffer];
        id<MTLRenderCommandEncoder> encoder = begin(commands, t, 1, 0, MTLLoadActionDontCare);
        draw(encoder, halved, t, 0);
        [encoder endEncoding];
        finish(commands);
        judge("the next level", t, 1, 0, ^(int x, int y) { return (float)(2 * x + 32 * y + 1000); });
        judge("the level above", t, 0, 0, ^(int x, int y) { return (float)(x + 16 * y); });

        // A slice from itself and the one before.
        t = texture(MTLTextureType2DArray, MTLPixelFormatR32Float);
        for (NSUInteger k = 0; k < 3; ++k) fill(t, k);
        commands = [queue commandBuffer];
        encoder = begin(commands, t, 0, 1, MTLLoadActionClear);
        draw(encoder, layer, t, 0);
        [encoder endEncoding];
        finish(commands);
        judge("a slice", t, 0, 1, ^(int x, int y) { return (float)(2 * (x + 16 * y) + 1000); });
        judge("the slice after", t, 0, 2, ^(int x, int y) { return (float)(x + 16 * y + 2000); });

        // Depth that the draw reads and replaces.
        t = texture(MTLTextureType2D, MTLPixelFormatR32Float);
        id<MTLTexture> depth = texture(MTLTextureType2D, MTLPixelFormatDepth32Float);
        MTLDepthStencilDescriptor *d = [MTLDepthStencilDescriptor new];
        d.depthCompareFunction = MTLCompareFunctionAlways;
        d.depthWriteEnabled = YES;
        id<MTLDepthStencilState> replace = [dev newDepthStencilStateWithDescriptor:d];
        commands = [queue commandBuffer];
        for (int k = 0; k < 3; ++k) {
            MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = t;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            pass.depthAttachment.texture = depth;
            pass.depthAttachment.loadAction = k ? MTLLoadActionLoad : MTLLoadActionClear;
            pass.depthAttachment.clearDepth = 0.125;
            pass.depthAttachment.storeAction = MTLStoreActionStore;
            encoder = [commands renderCommandEncoderWithDescriptor:pass];
            [encoder setDepthStencilState:replace];
            if (k) draw(encoder, far, depth, k == 1 ? 0.75f : 0.5f);
            [encoder endEncoding];
            if (k != 1) continue;
            [commands commit];
            [commands waitUntilCompleted];
            judge("the depth before", t, 0, 0, ^(int x, int y) { (void)x, (void)y; return 0.125f; });
            commands = [queue commandBuffer];
        }
        finish(commands);
        judge("the depth of the pass before", t, 0, 0, ^(int x, int y) { (void)x, (void)y; return 0.75f; });

        printf("%d of %d pixels wrong\n", wrong, checked);
        if (wrong) return 1;
        printf("PASS feedback\n");
        return 0;
    }
}
