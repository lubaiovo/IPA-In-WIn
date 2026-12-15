// Calls the device's own Metal frontend in process, as Metal.framework's
// MonolithicCompilerConnection does (21D61 Metal 0x187a77e20): MTLCompiler's
// MTLCodeGenServiceCreate / MTLCodeGenServiceBuildRequest with a "library from
// source" request laid out as MTLLibraryBuilder::newLibraryWithSource builds it
// (0x187aa8c50..0x187aa9448): u32 source length + 1, u32 linked-library bytes,
// u32 option string length + 1, u32 flags; the NUL-terminated source; padding
// to 4; the libraries; the option string. Request type 3.
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (^Reply)(uint32_t status, const void *data, size_t size, const char *log);

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *source = argc > 1 ? argv[1] :
            "#include <metal_stdlib>\nusing namespace metal;\n"
            "struct V { float4 pos [[position]]; };\n"
            "vertex V vs(uint vid [[vertex_id]]) { V v; v.pos = float4(float(vid), 0, 0, 1); return v; }\n"
            "fragment float4 fs(V in [[stage_in]]) { return float4(fma(in.pos.x, 0.5, 0.25), 0, 0, 1); }\n"
            "kernel void kernel_long_name(device uint *out [[buffer(0)]], uint id [[thread_position_in_grid]]) { out[id] = id; }\n";
        const char *options = "-ffast-math -std=metal3.1 --driver-mode=metal -x metal -working-directory \"/\" ";
        void *compiler = dlopen("/System/Library/PrivateFrameworks/MTLCompiler.framework/MTLCompiler", RTLD_NOW);
        if (!compiler) { printf("dlopen: %s\n", dlerror()); return 1; }
        void *(*create)(void) = dlsym(compiler, "MTLCodeGenServiceCreate");
        void (*build)(void *, int, uint32_t, const void *, size_t, Reply) = dlsym(compiler, "MTLCodeGenServiceBuildRequest");
        if (!create || !build) { printf("dlsym failed\n"); return 2; }
        void *service = create();
        uint32_t source_size = (uint32_t)strlen(source) + 1, option_size = (uint32_t)strlen(options) + 1;
        size_t options_at = (0x10 + source_size + 3) & ~(size_t)3;
        size_t length = options_at + option_size;
        uint8_t *request = calloc(1, length);
        uint32_t header[4] = {source_size, 0, option_size, 0};
        memcpy(request, header, sizeof header);
        memcpy(request + 0x10, source, source_size);
        memcpy(request + options_at, options, option_size);
        __block int done = 0;
        NSDate *start = [NSDate date];
        build(service, -1, 3, request, length, ^(uint32_t status, const void *data, size_t size, const char *log) {
            printf("reply status %u size %zu log %s\n", status, size, log ? log : "(none)"); fflush(stdout); if (!data) return;
            if (getenv("REPLYHEX")) { printf("REPLYHEX "); for (size_t i = 0; i < size; ++i) printf("%02x", ((const uint8_t *)data)[i]); printf("\n"); }
            const uint8_t *bytes = data;
            for (size_t i = 0; i < size && i < 0x68; ++i) printf("%02x%s", bytes[i], i % 16 == 15 ? "\n" : " ");
            printf("\n");
            for (size_t i = 0; i + 8 <= size; ++i) {
                uint64_t v; memcpy(&v, bytes + i, 8);
                if ((v >> 52) == 0x807 && (v & 0x000fff0000000000ull) == 0x000bff0000000000ull) printf("sampler state %#llx at %#zx\n", (unsigned long long)v, i);
            }
            // Printable view of the region after the fixed header.
            for (size_t i = 0x68; i < size && i < 0xe0; ++i) printf("%c", bytes[i] >= 32 && bytes[i] < 127 ? bytes[i] : '.');
            printf("\n");
            uint32_t info_at, info_size; memcpy(&info_at, bytes + 0x10, 4); memcpy(&info_size, bytes + 0x14, 4);
            for (size_t i = info_at; i < size && i < info_at + info_size + 24; ++i) printf("%02x%s", bytes[i], (i - info_at) % 16 == 15 ? "\n" : " ");
            printf("\n");
            uint32_t first = 0;
            memcpy(&first, bytes + 0xc2, 4);
            printf("module 0 length %u; next at %#x:", first, 0xc2 + 4 + first);
            for (size_t i = 0xc2 + 4 + first; i < size && i < 0xc2 + 4 + first + 24; ++i) printf(" %02x", bytes[i]);
            printf("\n");
            for (size_t i = size > 0x30 ? size - 0x30 : 0; i < size; ++i) printf("%02x ", bytes[i]);
            printf("\n");
            const char *mtlb = size >= 4 ? memmem(data, size, "MTLB", 4) : NULL;
            if (mtlb) printf("metallib at offset %td\n", mtlb - (const char *)data);
            done = 1;
        });
        printf("build returned after %.2f s, replied %d\n", -start.timeIntervalSinceNow, done);
        for (int again = 0; again < 2; ++again) { start = [NSDate date]; build(service, -1, 3, request, length, ^(uint32_t status, const void *data, size_t size, const char *log) { printf("again status %u size %zu\n", status, size); }); printf("again took %.2f s\n", -start.timeIntervalSinceNow); }
        free(request);
    }
    return 0;
}
