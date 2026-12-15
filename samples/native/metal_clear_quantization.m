#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>

// A deliberately small diagnostic for FLOAT -> UNORM conversion.  It keeps
// the clear path and the CPU upload path separate: replaceRegion supplies the
// exact byte pattern, while MTLLoadActionClear supplies host FLOAT values.
// The runner can compile this with the normal native sample builder; no
// production assertions or compositor tolerances belong here.

static int clear_pixel(id<MTLDevice> device, id<MTLCommandQueue> queue,
                       MTLPixelFormat format, MTLClearColor color,
                       unsigned char out[4]) {
    MTLTextureDescriptor *desc = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:format width:1 height:1 mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> texture = [device newTextureWithDescriptor:desc];
    if (!texture) return 10;

    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = color;
    id<MTLCommandBuffer> command = [queue commandBuffer];
    id<MTLRenderCommandEncoder> encoder =
        [command renderCommandEncoderWithDescriptor:pass];
    [encoder endEncoding];
    [command commit];
    [command waitUntilCompleted];
    if (command.status != MTLCommandBufferStatusCompleted) return 11;
    [texture getBytes:out bytesPerRow:4
            fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0];
    return 0;
}

static int uploaded_pixel(id<MTLDevice> device, MTLPixelFormat format,
                          const unsigned char bytes[4], unsigned char out[4]) {
    MTLTextureDescriptor *desc = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:format width:1 height:1 mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    id<MTLTexture> texture = [device newTextureWithDescriptor:desc];
    if (!texture) return 20;
    [texture replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0
                withBytes:bytes bytesPerRow:4];
    [texture getBytes:out bytesPerRow:4
            fromRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0];
    return 0;
}

static void print_pixel(const char *label, MTLPixelFormat format,
                        const unsigned char pixel[4]) {
    printf("%s format=%u bytes=%u/%u/%u/%u\n", label, (unsigned)format,
           pixel[0], pixel[1], pixel[2], pixel[3]);
}

// AArch64 FPCR.RMode: 00 nearest-even, 01 +infinity, 10 -infinity,
// 11 toward zero.  The values are changed only around the diagnostic calls;
// the original guest control word is restored before returning.
static uint64_t read_fpcr(void) {
    uint64_t value;
    __asm__ volatile("mrs %0, fpcr" : "=r"(value));
    return value;
}

static void write_fpcr(uint64_t value) {
    __asm__ volatile("msr fpcr, %0" :: "r"(value) : "memory");
    __asm__ volatile("isb" ::: "memory");
}

int main(void) {
    @autoreleasepool {
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device) return 1;
        id<MTLCommandQueue> queue = [device newCommandQueue];
        if (!queue) return 2;
        printf("Metal adapter %s\n", device.name.UTF8String);

        // 0.5 is exactly representable as an input FLOAT.  The green case
        // makes channel order visible while the alpha byte tests alpha too.
        const MTLPixelFormat formats[] = { MTLPixelFormatRGBA8Unorm,
                                           MTLPixelFormatBGRA8Unorm };
        const MTLClearColor colors[] = {
            MTLClearColorMake(0.0, 0.5, 0.0, 0.5),
            MTLClearColorMake(0.5, 0.0, 0.0, 0.5),
        };
        const unsigned char exact[] = { 0, 128, 0, 128 };
        // Adjacent binary32 values around the half step, plus saturation.
        // All constants are exactly representable in the bridge's float ABI.
        const MTLClearColor edges = MTLClearColorMake(0x1.fffffep-2, 0x1.000002p-1, -0.25, 1.25);
        const unsigned char expected_edges[][4] = {{127,128,0,255}, {0,128,127,255}};
        const uint64_t original_fpcr = read_fpcr();
        int failed = 0;
        for (unsigned mode = 0; mode != 4 && !failed; ++mode) {
            const uint64_t before = read_fpcr();
            write_fpcr((before & ~(UINT64_C(3) << 22)) | ((uint64_t)mode << 22));
            const uint64_t mode_fpcr = read_fpcr();
            printf("fpcr mode=%u before=0x%llx active=0x%llx\n", mode,
                   (unsigned long long)before, (unsigned long long)mode_fpcr);
            for (unsigned f = 0; f != sizeof(formats)/sizeof(formats[0]) && !failed; ++f) {
                unsigned char edge[4] = {0};
                if (clear_pixel(device, queue, formats[f], edges, edge)) { failed = 5; break; }
                print_pixel("clear-edges", formats[f], edge);
                if (memcmp(edge, expected_edges[f], 4)) { failed = 6; break; }
                for (unsigned c = 0; c != sizeof(colors)/sizeof(colors[0]); ++c) {
                    unsigned char clear[4] = {0}, upload[4] = {0};
                    if (clear_pixel(device, queue, formats[f], colors[c], clear)) { failed = 3; break; }
                    if (uploaded_pixel(device, formats[f], exact, upload)) { failed = 4; break; }
                    print_pixel(c ? "clear-red-half" : "clear-green-half", formats[f], clear);
                    print_pixel("upload-exact-128", formats[f], upload);
                    unsigned char expected[4] = {0,0,0,128};
                    expected[c ? (f ? 2 : 0) : 1] = 128;
                    if (memcmp(clear, expected, 4) || memcmp(upload, exact, 4)) { failed = 7; break; }
                }
            }
            const uint64_t after = read_fpcr();
            printf("fpcr mode=%u after=0x%llx\n", mode, (unsigned long long)after);
            if (after != mode_fpcr || ((mode_fpcr >> 22) & 3) != mode) failed = 8;
        }
        write_fpcr(original_fpcr);
        printf("fpcr restored=0x%llx\n", (unsigned long long)read_fpcr());
        return read_fpcr() == original_fpcr ? failed : 9;
    }
}
