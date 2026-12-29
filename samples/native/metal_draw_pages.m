// Cross multiple D3D12 sampler and view heap boundaries. Each column
// selects a new texture, sampler and buffer offset, including null textures.
#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>

enum { Columns=229, Rows=3, Rounds=12, Lanes=2 };
static const uint8_t texels[2][2][4]={
    {{218,41,23,255},{13,136,96,255}},
    {{36,129,179,255},{229,224,127,255}}
};

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev=MTLCreateSystemDefaultDevice();
        NSString *source=@"#include <metal_stdlib>\nusing namespace metal;\n"
            "struct I { float2 xy [[attribute(0)]]; }; struct V { float4 p [[position]]; };"
            "struct T { float4 tint; }; struct F { float4 c [[color(0)]]; };"
            "vertex V vs(I i [[stage_in]]) { V v; v.p=float4(i.xy,0,1); return v; }"
            "fragment F fs(constant T &t [[buffer(0)]], texture2d<float,access::sample> im [[texture(0)]],"
            " sampler s [[sampler(0)]]) { F f; f.c=t.tint*im.sample(s,float2(1.25,0.5)); return f; }";
        NSError *error=nil;
        id<MTLLibrary> lib=[dev newLibraryWithSource:source options:nil error:&error];
        if (!lib) { NSLog(@"library %@",error); return 1; }
        MTLRenderPipelineDescriptor *pd=[MTLRenderPipelineDescriptor new];
        pd.vertexFunction=[lib newFunctionWithName:@"vs"];
        pd.fragmentFunction=[lib newFunctionWithName:@"fs"];
        pd.colorAttachments[0].pixelFormat=MTLPixelFormatRGBA8Unorm;
        MTLVertexDescriptor *vd=[MTLVertexDescriptor vertexDescriptor];
        vd.attributes[0].format=MTLVertexFormatFloat2;
        vd.attributes[0].bufferIndex=1;
        vd.layouts[1].stride=8;
        pd.vertexDescriptor=vd;
        id<MTLRenderPipelineState> pso=[dev newRenderPipelineStateWithDescriptor:pd error:&error];
        if (!pso) { NSLog(@"pipeline %@",error); return 2; }
        const float vertices[]={-1,-1,3,-1,-1,3};
        id<MTLBuffer> vb=[dev newBufferWithBytes:vertices length:sizeof(vertices) options:0];
        const float colors[][4]={{1,1,1,1},{1,0,1,1}};
        id<MTLBuffer> tints=[dev newBufferWithBytes:colors length:sizeof(colors) options:0];
        id<MTLTexture> images[2], targets[Lanes];
        id<MTLSamplerState> filtering[2];
        id<MTLCommandQueue> queues[Lanes];
        MTLTextureDescriptor *td=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
            width:2 height:1 mipmapped:NO];
        td.usage=MTLTextureUsageShaderRead;
        for (int i=0;i<2;++i) {
            images[i]=[dev newTextureWithDescriptor:td];
            [images[i] replaceRegion:MTLRegionMake2D(0,0,2,1) mipmapLevel:0 withBytes:texels[i] bytesPerRow:8];
            MTLSamplerDescriptor *sampler=[MTLSamplerDescriptor new];
            sampler.sAddressMode=i ? MTLSamplerAddressModeClampToEdge : MTLSamplerAddressModeRepeat;
            filtering[i]=[dev newSamplerStateWithDescriptor:sampler];
        }
        td.usage=MTLTextureUsageRenderTarget;
        td.width=Columns; td.height=Rows;
        for (int i=0;i<Lanes;++i) {
            queues[i]=[dev newCommandQueue];
            targets[i]=[dev newTextureWithDescriptor:td];
            if (!queues[i] || !targets[i]) return 3;
        }
        int checked=0;
        for (int n=0;n<Rounds;++n) @autoreleasepool {
            id<MTLCommandBuffer> work[Lanes];
            for (int i=0;i<Lanes;++i) {
                // Short command buffers between large draws make list-local
                // page retention suboptimal even with a list cache.
                for (int k=0;k<8;++k) [[queues[i] commandBuffer] commit];
                id<MTLCommandBuffer> cmd=work[i]=[queues[i] commandBuffer];
                MTLRenderPassDescriptor *pass=[MTLRenderPassDescriptor renderPassDescriptor];
                pass.colorAttachments[0].texture=targets[i];
                pass.colorAttachments[0].loadAction=MTLLoadActionClear;
                pass.colorAttachments[0].storeAction=MTLStoreActionStore;
                id<MTLRenderCommandEncoder> enc=[cmd renderCommandEncoderWithDescriptor:pass];
                [enc setRenderPipelineState:pso];
                [enc setVertexBuffer:vb offset:0 atIndex:1];
                for (int x=0;x<Columns;++x) {
                    const unsigned key=x+3*n+5*i;
                    [enc setFragmentTexture:key%17 ? images[key&1] : nil atIndex:0];
                    [enc setFragmentSamplerState:filtering[(key>>1)&1] atIndex:0];
                    [enc setFragmentBuffer:tints offset:((key>>2)&1)*16 atIndex:0];
                    [enc setScissorRect:(MTLScissorRect){x,0,1,Rows}];
                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                }
                [enc endEncoding];
                [cmd commit];
            }
            for (int i=Lanes-1;i>=0;--i) {
                [work[i] waitUntilCompleted];
                if (work[i].status!=MTLCommandBufferStatusCompleted) return 4;
                uint8_t pixels[Rows][Columns][4];
                [targets[i] getBytes:pixels bytesPerRow:Columns*4 fromRegion:MTLRegionMake2D(0,0,Columns,Rows) mipmapLevel:0];
                for (int y=0;y<Rows;++y) for (int x=0;x<Columns;++x) {
                    const unsigned key=x+3*n+5*i;
                    uint8_t want[4]={};
                    if (key%17) memcpy(want,texels[key&1][(key>>1)&1],4);
                    if (key&4) want[1]=0;
                    if (memcmp(want,pixels[y][x],4)) {
                        printf("mismatch n=%d lane=%d x=%d y=%d got=%u,%u,%u,%u\n",n,i,x,y,
                               pixels[y][x][0],pixels[y][x][1],pixels[y][x][2],pixels[y][x][3]);
                        return 5;
                    }
                    ++checked;
                }
            }
        }
        printf("draw pages: queues=%d rounds=%d draws=%d pixels=%d\n",Lanes,Rounds,Columns*Lanes*Rounds,checked);
        return 0;
    }
}
