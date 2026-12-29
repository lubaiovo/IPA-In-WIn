// First access across aliases determines whether the guest pixels are an
// input. A later full clear must not discard a read earlier in the list.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <string.h>

static void clear(id<MTLCommandBuffer> commands, id<MTLTexture> target, id<MTLTexture> resolve, BOOL red) {
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    MTLRenderPassColorAttachmentDescriptor *color = pass.colorAttachments[0];
    color.texture = target;
    color.loadAction = MTLLoadActionClear;
    color.clearColor = MTLClearColorMake(red,0,!red,1);
    color.resolveTexture = resolve;
    color.storeAction = resolve ? MTLStoreActionMultisampleResolve : MTLStoreActionStore;
    [[commands renderCommandEncoderWithDescriptor:pass] endEncoding];
}

static void complete(id<MTLCommandBuffer> commands) {
    [commands commit];
    [commands waitUntilCompleted];
    if (commands.status != MTLCommandBufferStatusCompleted) exit(8);
}

static void copy(id<MTLCommandBuffer> commands, id<MTLTexture> source, id<MTLTexture> destination,
                 NSUInteger w, NSUInteger h, NSUInteger x, NSUInteger y) {
    id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
    [blit copyFromTexture:source sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
               sourceSize:MTLSizeMake(w,h,1) toTexture:destination destinationSlice:0 destinationLevel:0
        destinationOrigin:MTLOriginMake(x,y,0)];
    [blit endEncoding];
}

int main(int argc, char **argv) {
    @autoreleasepool {
        BOOL bench = argc > 1 && !strcmp(argv[1],"benchmark");
        const NSUInteger w = bench ? 1170 : 63, h = bench ? 2532 : 31;
        const size_t pitch = IOSurfaceAlignProperty(kIOSurfaceBytesPerRow, (w+1)*4);
        IOSurfaceRef s = IOSurfaceCreate((__bridge CFDictionaryRef)@{
            (id)kIOSurfaceWidth:@(w), (id)kIOSurfaceHeight:@(h), (id)kIOSurfaceBytesPerElement:@4,
            (id)kIOSurfaceBytesPerRow:@(pitch), (id)kIOSurfacePixelFormat:@((unsigned)'RGBA')});
        if (!s || IOSurfaceGetBytesPerRow(s) != pitch) return 1;
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> q = [device newCommandQueue];
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:w height:h mipmapped:NO];
        d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        d.storageMode = MTLStorageModeShared;
        id<MTLTexture> a = [device newTextureWithDescriptor:d iosurface:s plane:0];
        id<MTLTexture> b = [device newTextureWithDescriptor:d iosurface:s plane:0];
        if (!a || !b || !q) return 2;
        if (IOSurfaceLock(s,0,NULL)) return 3;
        uint8_t *base = IOSurfaceGetBaseAddress(s);
        memset(base,0x51,pitch*h);
        if (IOSurfaceUnlock(s,0,NULL)) return 4;
        if (bench) {
            mach_timebase_info_data_t tb;
            mach_timebase_info(&tb);
            for (int n=0; n<44; ++n) @autoreleasepool {
                const uint64_t start = mach_absolute_time();
                id<MTLCommandBuffer> cb = [q commandBuffer];
                clear(cb,a,nil,n&1);
                complete(cb);
                const uint64_t ticks = mach_absolute_time()-start;
                if (IOSurfaceLock(s,kIOSurfaceLockReadOnly,NULL)) return 5;
                for (NSUInteger y=0; y<h; ++y) {
                    uint8_t *row = base + y*pitch;
                    if (row[(n&1)?0:2] != 255 || row[(w-1)*4+((n&1)?2:0)] || row[w*4] != 0x51) return 6;
                }
                if (IOSurfaceUnlock(s,kIOSurfaceLockReadOnly,NULL)) return 7;
                printf("clear %d %.3f us\n",n,(double)ticks*tb.numer/tb.denom/1000);
            }
        } else {
            id<MTLTexture> saved = [device newTextureWithDescriptor:d];
            id<MTLCommandBuffer> cb = [q commandBuffer];
            copy(cb,b,saved,w,h,0,0);
            clear(cb,a,nil,YES);
            complete(cb);
            uint8_t data[63*31*4];
            [saved getBytes:data bytesPerRow:w*4 fromRegion:MTLRegionMake2D(0,0,w,h) mipmapLevel:0];
            for (size_t i=0; i<sizeof data; ++i) if (data[i]!=0x51) return 9;
            if (IOSurfaceLock(s,0,NULL)) return 10;
            for (size_t y=0; y<h; ++y) for (size_t x=0; x<pitch; ++x)
                if (base[y*pitch+x]!=(x>=w*4 ? 0x51 : x%4==0 || x%4==3 ? 255 : 0)) return 11;
            memset(base,0x6b,pitch*h);
            if (IOSurfaceUnlock(s,0,NULL)) return 12;
            cb = [q commandBuffer];
            copy(cb,saved,b,5,7,3,8);
            complete(cb);
            if (IOSurfaceLock(s,kIOSurfaceLockReadOnly,NULL)) return 13;
            for (size_t y=0; y<h; ++y) for (size_t x=0; x<pitch; ++x)
                if (base[y*pitch+x]!=(x>=12 && x<32 && y>=8 && y<15 ? 0x51 : 0x6b)) return 14;
            if (IOSurfaceUnlock(s,kIOSurfaceLockReadOnly,NULL)) return 15;
            d.storageMode = MTLStorageModePrivate;
            d.textureType = MTLTextureType2DMultisample;
            d.sampleCount = 4;
            d.usage = MTLTextureUsageRenderTarget;
            id<MTLTexture> msaa = [device newTextureWithDescriptor:d];
            if (!msaa) return 16;
            cb = [q commandBuffer];
            clear(cb,msaa,b,NO);
            complete(cb);
            if (IOSurfaceLock(s,kIOSurfaceLockReadOnly,NULL)) return 17;
            for (size_t y=0; y<h; ++y) for (size_t x=0; x<pitch; ++x)
                if (base[y*pitch+x]!=(x>=w*4 ? 0x6b : x%4>=2 ? 255 : 0)) return 18;
            if (IOSurfaceUnlock(s,kIOSurfaceLockReadOnly,NULL)) return 19;
            puts("IOSurface read-before-clear, partial write, resolve and padding verified");
        }
        CFRelease(s);
    }
    return 0;
}
