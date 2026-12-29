// newBufferWithBytesNoCopy: 的内存在应用解除映射以后仍归显卡用完：真机内核用
// IOMemoryDescriptor 留住这些页。命令已排定、还在等事件时应用就归还内存。
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

@interface NSObject (LinearTextureSPI)
- (id)newLinearTextureWithDescriptor:(MTLTextureDescriptor *)d offset:(NSUInteger)offset bytesPerRow:(NSUInteger)row bytesPerImage:(NSUInteger)image;
@end

enum { side = 256, row = side * 4, bytes = row * side };
static int failures;
static void check(BOOL ok, const char *what) {
    printf("%s %s\n", ok ? "ok" : "FAIL", what);
    if (!ok) ++failures;
}
static uint32_t pixel(uint32_t seed, unsigned k) { return seed ^ (k * 2654435761u); }
static uint32_t *map(void *at, uint32_t seed) {
    uint32_t *p = mmap(at, bytes, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE | (at ? MAP_FIXED : 0), -1, 0);
    if (p == MAP_FAILED) { perror("mmap"); exit(2); }
    for (unsigned k = 0; k < side * side; ++k) p[k] = pixel(seed, k);
    return p;
}
static BOOL holds(id<MTLBuffer> b, uint32_t seed) {
    const uint32_t *p = b.contents;
    for (unsigned k = 0; k < side * side; ++k) if (p[k] != pixel(seed, k)) { printf("  word %u is %08x\n", k, p[k]); return NO; }
    return YES;
}

int main(void) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IONBF, 0);
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        id<MTLSharedEvent> event = [device newSharedEvent];
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                     width:side height:side mipmapped:NO];
        d.storageMode = MTLStorageModeShared;
        // 压缩格式走另一条上传路径：每块 8 字节，每行 64 块。
        enum { block_row = side / 4 * 8, block_bytes = block_row * side / 4 };
        MTLTextureDescriptor *packed = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatETC2_RGB8
                                                                                          width:side height:side mipmapped:NO];
        id<MTLBuffer> (^fresh)(void) = ^{ return [device newBufferWithLength:bytes options:MTLResourceStorageModeShared]; };
        // 第一轮：归还后地址空着；第二轮：同一地址马上有了别的内容。
        for (uint32_t reuse = 0; reuse < 2; ++reuse) {
            const uint32_t seed = 0x11223344 + reuse;
            uint32_t *client = map(NULL, seed);
            id<MTLBuffer> source = [device newBufferWithBytesNoCopy:client length:bytes options:MTLResourceStorageModeShared deallocator:nil];
            id<MTLTexture> image = [(id)source newLinearTextureWithDescriptor:d offset:0 bytesPerRow:row bytesPerImage:bytes];
            id<MTLBuffer> copied = fresh(), sampled = fresh(), again = fresh(), blocks = fresh();
            id<MTLTexture> uploaded = [device newTextureWithDescriptor:d], etc = [device newTextureWithDescriptor:packed];
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            [cb encodeWaitForEvent:event value:reuse + 1];
            id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
            [e copyFromBuffer:source sourceOffset:0 toBuffer:copied destinationOffset:0 size:bytes];
            [e copyFromTexture:image sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(side, side, 1)
                      toBuffer:sampled destinationOffset:0 destinationBytesPerRow:row destinationBytesPerImage:bytes];
            // 同一批命令里先传进纹理、再读这张纹理：次序不能乱。
            [e copyFromBuffer:source sourceOffset:0 sourceBytesPerRow:row sourceBytesPerImage:bytes sourceSize:MTLSizeMake(side, side, 1)
                    toTexture:uploaded destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
            [e copyFromTexture:uploaded sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(side, side, 1)
                      toBuffer:again destinationOffset:0 destinationBytesPerRow:row destinationBytesPerImage:bytes];
            [e copyFromBuffer:source sourceOffset:0 sourceBytesPerRow:block_row sourceBytesPerImage:block_bytes sourceSize:MTLSizeMake(side, side, 1)
                    toTexture:etc destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
            [e copyFromTexture:etc sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(side, side, 1)
                      toBuffer:blocks destinationOffset:0 destinationBytesPerRow:block_row destinationBytesPerImage:block_bytes];
            [e endEncoding];
            [cb commit];
            [cb waitUntilScheduled];
            client[5] = 0xabcdef01; // 归还之前的最后一次写入显卡仍看得到
            // 显卡占着的页，系统不会因为应用说“可以回收”就丢掉（vm_object.c deactivate_pages_in_object 跳过钉住的页）。
            check(!madvise(client, bytes, MADV_FREE_REUSABLE), "pages of a waiting command marked reusable");
            munmap(client, bytes);
            id<MTLBuffer> other = nil, otherCopied = fresh(), otherSampled = fresh();
            id<MTLTexture> otherImage = nil;
            if (reuse) {
                map(client, 0x55667788);
                other = [device newBufferWithBytesNoCopy:client length:bytes options:MTLResourceStorageModeShared deallocator:nil];
                otherImage = [(id)other newLinearTextureWithDescriptor:d offset:0 bytesPerRow:row bytesPerImage:bytes];
            }
            event.signaledValue = reuse + 1;
            [cb waitUntilCompleted];
            const uint32_t last = pixel(seed, 5);
            uint32_t *a = copied.contents, *b = sampled.contents, *c = again.contents;
            check(a[5] == 0xabcdef01 && b[5] == 0xabcdef01 && c[5] == 0xabcdef01, "last write before the unmap");
            check(!memcmp(blocks.contents, a, block_bytes), "compressed upload keeps its pages");
            a[5] = b[5] = c[5] = last;
            check(holds(copied, seed), reuse ? "buffer keeps its pages when the address is reused" : "buffer keeps its pages");
            check(holds(sampled, seed), reuse ? "texture keeps its pages when the address is reused" : "texture keeps its pages");
            check(holds(again, seed), "upload then read in one command buffer");
            if (reuse) {
                cb = [queue commandBuffer];
                e = [cb blitCommandEncoder];
                [e copyFromBuffer:other sourceOffset:0 toBuffer:otherCopied destinationOffset:0 size:bytes];
                [e copyFromTexture:otherImage sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(side, side, 1)
                          toBuffer:otherSampled destinationOffset:0 destinationBytesPerRow:row destinationBytesPerImage:bytes];
                [e endEncoding];
                [cb commit];
                [cb waitUntilCompleted];
                check(holds(otherCopied, 0x55667788) && holds(otherSampled, 0x55667788), "new memory at the address is its own");
            }
        }
        // 显卡写进应用已经归还的内存：写到留住的页里，新内容不受影响。
        uint32_t *client = map(NULL, 1);
        id<MTLBuffer> target = [device newBufferWithBytesNoCopy:client length:bytes options:MTLResourceStorageModeShared deallocator:nil];
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [cb encodeWaitForEvent:event value:3];
        id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
        [e fillBuffer:target range:NSMakeRange(0, bytes) value:0x7f];
        [e endEncoding];
        [cb commit];
        [cb waitUntilScheduled];
        munmap(client, bytes);
        map(client, 2);
        event.signaledValue = 3;
        [cb waitUntilCompleted];
        BOOL untouched = YES;
        for (unsigned k = 0; k < side * side; ++k) untouched &= client[k] == pixel(2, k);
        check(cb.status == MTLCommandBufferStatusCompleted && untouched, "GPU write does not reach new memory at the address");
        munmap(client, bytes);
        // 有 deallocator 的：用完才归还，恰好一次。
        __block int freed = 0;
        @autoreleasepool {
            id<MTLBuffer> owned = [device newBufferWithBytesNoCopy:map(NULL, 3) length:bytes options:MTLResourceStorageModeShared
                deallocator:^(void *p, NSUInteger n) { ++freed; munmap(p, n); }];
            id<MTLBuffer> out = fresh();
            id<MTLCommandBuffer> buffer = [queue commandBuffer];
            id<MTLBlitCommandEncoder> blit = [buffer blitCommandEncoder];
            [blit copyFromBuffer:owned sourceOffset:0 toBuffer:out destinationOffset:0 size:bytes];
            [blit endEncoding];
            owned = nil;
            [buffer commit];
            [buffer waitUntilCompleted];
            check(holds(out, 3), "deallocator runs after the GPU");
        }
        for (int k = 0; k < 100 && !freed; ++k) usleep(10000);
        check(freed == 1, "deallocator runs once");
        printf("client memory %s\n", failures ? "FAILED" : "passed");
        return failures != 0;
    }
}
