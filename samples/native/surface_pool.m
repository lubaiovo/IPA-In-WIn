// IOSurfaceMemoryPool selectors 46..48 and the lifetime of a checked-out surface.
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurface.h>

@protocol Pool
- (id)initWithProperties:(NSDictionary *)properties;
- (uint64_t)poolId;
- (int)ensureMemory:(NSDictionary *)properties;
- (int)flush:(NSDictionary *)properties;
@end

int main(void) {
    @autoreleasepool {
        IOSurfaceRef surface = NULL;
        @autoreleasepool {
            Class type = NSClassFromString(@"IOSurfaceMemoryPool");
            id<Pool> first = [(id<Pool>)[type alloc] initWithProperties:@{@"IOSurfaceMemoryPoolZerofillEnabled": @YES}];
            id<Pool> second = [(id<Pool>)[type alloc] initWithProperties:@{}];
            uint64_t a = [first poolId], b = [second poolId];
            if (!a || !b || a == b) return 1;
            NSDictionary *request = @{@"IOSurfaceMemoryPoolSize": @[
                @{@"IOSurfaceCacheMode": @0, @"IOSurfaceAllocSize": @(2 << 20)}]};
            if ([first ensureMemory:request] || [first ensureMemory:request]) return 2;
            NSDictionary *properties = @{@"IOSurfaceAllocateFromSuperbuffer": @(a), @"IOSurfaceWidth": @128,
                @"IOSurfaceHeight": @64, @"IOSurfaceBytesPerElement": @4, @"IOSurfaceBytesPerRow": @512};
            surface = IOSurfaceCreate((__bridge CFDictionaryRef)properties);
            if (!surface || IOSurfaceLock(surface, 0, NULL)) return 3;
            uint8_t *bytes = IOSurfaceGetBaseAddress(surface);
            if (!bytes || bytes[32767]) return 4;
            bytes[32767] = 73;
            if (IOSurfaceUnlock(surface, 0, NULL) || [first flush:@{}] || [second flush:@{}]) return 5;
        }
        if (IOSurfaceLock(surface, 0, NULL)) return 6;
        if (((uint8_t *)IOSurfaceGetBaseAddress(surface))[32767] != 73) return 7;
        if (IOSurfaceUnlock(surface, 0, NULL)) return 8;
        CFRelease(surface);
        puts("pool create, ensure, flush and surviving surface OK");
    }
    return 0;
}
