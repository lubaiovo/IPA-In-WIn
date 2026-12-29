// Draw states that Apps ask for and Direct3D 12 has no direct word for: a viewport with the depth range of OpenGL, nearest
// filters with an anisotropy, OpenGL's line loops and triangle fans, a texture and a sampler chosen by a value of the draw,
// a pixel format without alpha, rows of a buffer texture with the driver's 16-byte alignment, and a shader that reads the
// stencil of a depth and stencil texture through an X32_Stencil8 view. A Unity player also asks a vertex function for
// its attributes before it makes a pipeline.
#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>

enum { Side = 16 };
static id<MTLDevice> device;
static id<MTLRenderPipelineState> plain, choose;
static id<MTLTexture> target;
static id<MTLCommandQueue> queue;
static uint8_t pixels[Side][Side][4];

static void draw(void (^commands)(id<MTLRenderCommandEncoder>)) {
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = target;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> buffer = [queue commandBuffer];
    id<MTLRenderCommandEncoder> encoder = [buffer renderCommandEncoderWithDescriptor:pass];
    commands(encoder);
    [encoder endEncoding];
    [buffer commit];
    [buffer waitUntilCompleted];
    [target getBytes:pixels bytesPerRow:Side * 4 fromRegion:MTLRegionMake2D(0, 0, Side, Side) mipmapLevel:0];
}
static BOOL is(unsigned x, unsigned y, uint32_t rgba) { return !memcmp(pixels[y][x], &rgba, 4); }
enum { Red = 0xff0000ff, Green = 0xff00ff00, White = 0xffffffff, Black = 0xff000000 };

static id<MTLTexture> image(MTLPixelFormat format, NSUInteger width, const uint32_t *texels) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:format width:width height:1 mipmapped:NO];
    id<MTLTexture> texture = [device newTextureWithDescriptor:d];
    [texture replaceRegion:MTLRegionMake2D(0, 0, width, 1) mipmapLevel:0 withBytes:texels bytesPerRow:width * 4];
    return texture;
}

int main(void) {
    @autoreleasepool {
        device = MTLCreateSystemDefaultDevice();
        queue = [device newCommandQueue];
        NSError *error = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\n"
            "struct V { float4 p [[position]]; float2 t; };"
            "vertex V vs(uint i [[vertex_id]], constant float4 *a [[buffer(0)]]) { return {float4(a[i].xy, 0.5, 1), a[i].zw}; }"
            "fragment float4 fs(V v [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) { return t.sample(s, v.t); }"
            "fragment float4 pick(V v [[stage_in]], texture2d<float> a [[texture(0)]], texture2d<float> b [[texture(1)]],"
            " sampler n [[sampler(0)]], sampler l [[sampler(1)]], constant uint &k [[buffer(0)]]) {"
            " texture2d<float> t = v.p.x < float(k) ? a : b; sampler s = v.p.y < float(k) ? n : l; return t.sample(s, v.t); }"
            "fragment void mark() {}"
            "fragment float4 marks(V v [[stage_in]], texture2d<uint> t [[texture(0)]]) { return float4(t.read(uint2(v.p.xy)).x / 255.0, 0, 0, 1); }"
            options:nil error:&error];
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [library newFunctionWithName:@"vs"];
        d.fragmentFunction = [library newFunctionWithName:@"fs"];
        d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        plain = [device newRenderPipelineStateWithDescriptor:d error:&error];
        d.fragmentFunction = [library newFunctionWithName:@"pick"];
        choose = [device newRenderPipelineStateWithDescriptor:d error:&error];
        if (!plain || !choose) { printf("pipelines: %s\n", error.localizedDescription.UTF8String); return 1; }
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:Side height:Side mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget;
        target = [device newTextureWithDescriptor:td];

        // In the order of the arguments, with those the function does not read or its constants remove.
        id<MTLLibrary> inputs = [device newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\n"
            "constant bool tinted [[function_constant(0)]];"
            "struct In { float3 place [[attribute(2)]]; half4 unread [[attribute(5)]]; uint2 cell [[attribute(0)]]; float4 tint [[attribute(7), function_constant(tinted)]]; };"
            "vertex float4 with(In in [[stage_in]]) { return float4(in.place.xy + float2(in.cell), in.place.z, 1) + (tinted ? in.tint : float4(0)); }"
            "vertex float4 none(uint i [[vertex_id]]) { return float4(i); }"
            "kernel void stage(In in [[stage_in]], device float4 *out [[buffer(0)]], uint i [[thread_position_in_grid]]) { out[i] = float4(in.place, in.cell.x); }"
            options:nil error:&error];
        for (unsigned tinted = 0; tinted < 2; ++tinted) {
            MTLFunctionConstantValues *values = [MTLFunctionConstantValues new];
            const bool value = tinted;
            [values setConstantValue:&value type:MTLDataTypeBool atIndex:0];
            NSMutableString *list = [NSMutableString string];
            id<MTLFunction> with = [inputs newFunctionWithName:@"with" constantValues:values error:&error];
            for (MTLVertexAttribute *a in with.vertexAttributes)
                [list appendFormat:@"%@ %lu %lu %d%d%d ", a.name, (unsigned long)a.attributeIndex, (unsigned long)a.attributeType, a.active, a.isPatchData, a.isPatchControlPointData];
            NSString *want = @"place 2 5 100 unread 5 19 000 cell 0 34 100 ";
            if (tinted) want = [want stringByAppendingString:@"tint 7 6 100 "];
            id<MTLFunction> kernel = [inputs newFunctionWithName:@"stage" constantValues:values error:&error];
            if (![list isEqualToString:want] || with.stageInputAttributes.count != 3 + tinted || kernel.vertexAttributes ||
                kernel.stageInputAttributes.count != 3 + tinted || [inputs newFunctionWithName:@"none"].vertexAttributes ||
                [library newFunctionWithName:@"fs"].stageInputAttributes) {
                printf("attributes: %s| %s, %s\n", list.UTF8String, kernel.stageInputAttributes.description.UTF8String, error.localizedDescription.UTF8String);
                return 10;
            }
        }

        // The left half of the picture is texel 0, the right half texel 1. The rows run far faster through the texture than
        // the columns, which is what makes a sampler take several samples.
        static const float quad[] = {-1,-1, 0,1,  -1,1, 0,0,  1,-1, 1,1,  1,1, 1,0};
        static const uint32_t two[] = {Red, Green}, clear[] = {0x00ff0000 | 0xff, 0x00ff00};
        id<MTLTexture> pair = image(MTLPixelFormatRGBA8Unorm, 2, two), white = image(MTLPixelFormatRGBA8Unorm, 1, (uint32_t[]){White});
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new];
        id<MTLSamplerState> nearest = [device newSamplerStateWithDescriptor:sd];
        unsigned filters = 0;
        for (unsigned min = 0; min < 2; ++min) for (unsigned mag = 0; mag < 2; ++mag) for (unsigned mip = 0; mip < 3; ++mip) {
            sd.minFilter = min; sd.magFilter = mag; sd.mipFilter = mip; sd.maxAnisotropy = 8;
            id<MTLSamplerState> sampler = [device newSamplerStateWithDescriptor:sd];
            draw(^(id<MTLRenderCommandEncoder> e) {
                [e setRenderPipelineState:plain];
                [e setVertexBytes:quad length:sizeof quad atIndex:0];
                [e setFragmentTexture:pair atIndex:0];
                [e setFragmentSamplerState:sampler atIndex:0];
                [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
            });
            // The picture is magnified across and minified down, so an implementation may use either filter in the middle.
            if (!is(0, 8, Red) || !is(15, 8, Green)) { printf("filter %u %u %u: %08x\n", min, mag, mip, *(uint32_t *)pixels[8][0]); return 2; }
            if (!min && !mag) for (unsigned x = 0; x < Side; ++x) if (!is(x, 8, x < 8 ? Red : Green)) { printf("nearest filter blends at %u\n", x); return 3; }
            ++filters;
        }

        // OpenGL's depth range, in a pass without a depth attachment.
        draw(^(id<MTLRenderCommandEncoder> e) {
            [e setRenderPipelineState:plain];
            [e setViewport:(MTLViewport){0, 0, Side, Side, -1, 1}];
            [e setVertexBytes:quad length:sizeof quad atIndex:0];
            [e setFragmentTexture:white atIndex:0];
            [e setFragmentSamplerState:nearest atIndex:0];
            [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        });
        for (unsigned y = 0; y < Side; ++y) for (unsigned x = 0; x < Side; ++x) if (!is(x, y, White)) return 4;

        // A viewport of negative width mirrors the picture, one of negative height too. Left of the target nothing is drawn.
        for (unsigned kind = 0; kind < 4; ++kind) {
            const MTLViewport places[] = {{Side, 0, -(double)Side, Side, 0, 1}, {Side, Side, -(double)Side, -(double)Side, 0, 1},
                                          {12, 0, -8, Side, 0, 1}, {0, 0, -6, -6, -1, 1}};
            const MTLViewport place = places[kind];
            draw(^(id<MTLRenderCommandEncoder> e) {
                [e setRenderPipelineState:plain];
                [e setViewport:place];
                [e setVertexBytes:quad length:sizeof quad atIndex:0];
                [e setFragmentTexture:pair atIndex:0];
                [e setFragmentSamplerState:nearest atIndex:0];
                [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
            });
            for (unsigned y = 0; y < Side; ++y) for (unsigned x = 0; x < Side; ++x) {
                const BOOL inside = kind < 2 || (kind == 2 && x >= 4 && x < 12);
                if (inside ? !is(x, y, x < 8 ? Green : Red) : *(uint32_t *)pixels[y][x] & 0xffffff) {
                    printf("viewport %u at %u %u: %08x\n", kind, x, y, *(uint32_t *)pixels[y][x]);
                    return 11;
                }
            }
        }

        // GL_LINE_LOOP and GL_TRIANGLE_FAN keep their OpenGL numbers' order after Metal's own types (21D61 0x21f196898).
        // A fan over a square, and the same four corners as a loop with an empty middle.
        static const float corners[] = {-0.8125f,-0.8125f,0,0, 0.8125f,-0.8125f,0,0, 0.8125f,0.8125f,0,0, -0.8125f,0.8125f,0,0};
        static const uint16_t order[] = {0, 1, 2, 3};
        id<MTLBuffer> indices = [device newBufferWithBytes:order length:sizeof order options:0];
        for (unsigned type = 5; type < 7; ++type) for (unsigned indexed = 0; indexed < 2; ++indexed) {
            draw(^(id<MTLRenderCommandEncoder> e) {
                [e setRenderPipelineState:plain];
                [e setVertexBytes:corners length:sizeof corners atIndex:0];
                [e setFragmentTexture:white atIndex:0];
                [e setFragmentSamplerState:nearest atIndex:0];
                if (indexed) [e drawIndexedPrimitives:(MTLPrimitiveType)type indexCount:4 indexType:MTLIndexTypeUInt16 indexBuffer:indices indexBufferOffset:0];
                else [e drawPrimitives:(MTLPrimitiveType)type vertexStart:0 vertexCount:4];
            });
            unsigned lit = 0;
            for (unsigned y = 0; y < Side; ++y) for (unsigned x = 0; x < Side; ++x) lit += is(x, y, White);
            const BOOL fan = type == 6;
            if (is(8, 8, White) != fan || !is(0, 0, Black) || !is(1, 8, White) || is(14, 8, White) == fan || lit < (fan ? 169 : 48) || lit > (fan ? 196 : 56)) {
                printf("primitive %u indexed %u: %u pixels\n", type, indexed, lit);
                return 5;
            }
        }

        // The texture is chosen by the column and the sampler by the row.
        sd = [MTLSamplerDescriptor new];
        sd.minFilter = sd.magFilter = MTLSamplerMinMagFilterLinear;
        id<MTLSamplerState> linear = [device newSamplerStateWithDescriptor:sd];
        static const float middle[] = {-1,-1, .5f,1,  -1,1, .5f,0,  1,-1, .5f,1,  1,1, .5f,0};
        static const uint32_t half = 8;
        draw(^(id<MTLRenderCommandEncoder> e) {
            [e setRenderPipelineState:choose];
            [e setVertexBytes:middle length:sizeof middle atIndex:0];
            [e setFragmentBytes:&half length:4 atIndex:0];
            [e setFragmentTexture:pair atIndex:0];
            [e setFragmentTexture:white atIndex:1];
            [e setFragmentSamplerState:nearest atIndex:0];
            [e setFragmentSamplerState:linear atIndex:1];
            [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        });
        const uint8_t *blend = pixels[12][2];
        if (!is(12, 2, White) || !is(12, 12, White) || !(is(2, 2, Red) || is(2, 2, Green)) || blend[0] < 120 || blend[0] > 135 || blend[1] < 120 || blend[1] > 135) {
            printf("chosen: %08x %08x\n", *(uint32_t *)pixels[2][2], *(uint32_t *)blend);
            return 6;
        }

        // MTLPixelFormatRGBX8Unorm (300) reads alpha as 1, whatever its fourth byte is.
        id<MTLTexture> opaque = image((MTLPixelFormat)300, 2, clear);
        // A buffer texture of three texels in rows of 16 bytes: the driver's own alignment.
        const uint32_t rows[] = {White, White, White, 0,  Red, Red, Red, 0,  Green, Green, Green, 0};
        id<MTLBuffer> bytes = [device newBufferWithBytes:rows length:sizeof rows options:0];
        td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:3 height:3 mipmapped:NO];
        id<MTLTexture> lines = [bytes newTextureWithDescriptor:td offset:0 bytesPerRow:16];
        for (unsigned pass = 0; pass < 2; ++pass) {
            draw(^(id<MTLRenderCommandEncoder> e) {
                [e setRenderPipelineState:plain];
                [e setVertexBytes:quad length:sizeof quad atIndex:0];
                [e setFragmentTexture:pass ? lines : opaque atIndex:0];
                [e setFragmentSamplerState:nearest atIndex:0];
                [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
            });
            if (pass ? !is(8, 2, White) || !is(8, 8, Red) || !is(8, 13, Green) : pixels[8][2][3] != 255 || pixels[8][13][3] != 255) {
                printf("%s: %08x %08x %08x\n", pass ? "rows" : "opaque", *(uint32_t *)pixels[2][8], *(uint32_t *)pixels[8][8], *(uint32_t *)pixels[13][8]);
                return 7 + (int)pass;
            }
        }

        // The left half of the stencil becomes 5 and the rest stays 2.
        td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float_Stencil8 width:Side height:Side mipmapped:NO];
        td.storageMode = MTLStorageModePrivate;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView;
        id<MTLTexture> both = [device newTextureWithDescriptor:td], stencil = [both newTextureViewWithPixelFormat:MTLPixelFormatX32_Stencil8];
        if (stencil.pixelFormat != MTLPixelFormatX32_Stencil8 || stencil.parentTexture != both) return 9;
        d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [library newFunctionWithName:@"vs"];
        d.fragmentFunction = [library newFunctionWithName:@"mark"];
        d.depthAttachmentPixelFormat = d.stencilAttachmentPixelFormat = MTLPixelFormatDepth32Float_Stencil8;
        id<MTLRenderPipelineState> mark = [device newRenderPipelineStateWithDescriptor:d error:&error];
        d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [library newFunctionWithName:@"vs"];
        d.fragmentFunction = [library newFunctionWithName:@"marks"];
        d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        id<MTLRenderPipelineState> marks = [device newRenderPipelineStateWithDescriptor:d error:&error];
        MTLDepthStencilDescriptor *ds = [MTLDepthStencilDescriptor new];
        ds.frontFaceStencil.depthStencilPassOperation = ds.backFaceStencil.depthStencilPassOperation = MTLStencilOperationReplace;
        id<MTLDepthStencilState> replace = [device newDepthStencilStateWithDescriptor:ds];
        if (!mark || !marks) { printf("stencil pipelines: %s\n", error.localizedDescription.UTF8String); return 9; }
        MTLRenderPassDescriptor *first = [MTLRenderPassDescriptor renderPassDescriptor];
        first.depthAttachment.texture = first.stencilAttachment.texture = both;
        first.stencilAttachment.loadAction = MTLLoadActionClear;
        first.stencilAttachment.clearStencil = 2;
        first.stencilAttachment.storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> marking = [queue commandBuffer];
        id<MTLRenderCommandEncoder> e = [marking renderCommandEncoderWithDescriptor:first];
        [e setRenderPipelineState:mark];
        [e setDepthStencilState:replace];
        [e setStencilReferenceValue:5];
        [e setViewport:(MTLViewport){0, 0, Side / 2, Side, 0, 1}];
        [e setVertexBytes:quad length:sizeof quad atIndex:0];
        [e drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        [e endEncoding];
        [marking commit];
        draw(^(id<MTLRenderCommandEncoder> second) {
            [second setRenderPipelineState:marks];
            [second setVertexBytes:quad length:sizeof quad atIndex:0];
            [second setFragmentTexture:stencil atIndex:0];
            [second drawPrimitives:MTLPrimitiveTypeTriangleStrip vertexStart:0 vertexCount:4];
        });
        for (unsigned y = 0; y < Side; ++y) for (unsigned x = 0; x < Side; ++x) if (pixels[y][x][0] != (x < Side / 2 ? 5 : 2)) {
            printf("stencil at %u %u: %u\n", x, y, pixels[y][x][0]);
            return 9;
        }
        printf("%u anisotropic filters, OpenGL depth range, mirrored viewports, loops, fans, chosen bindings, stencil view, opaque texels and 16-byte rows verified\n", filters);
    }
    return 0;
}
