// 21D61 NanoRegistry: a synchronous, read-only device enumeration.
// No pairing, identity inspection or external network access is needed.
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

@interface NRPairedDeviceRegistry : NSObject
+ (instancetype)sharedInstance;
- (NSArray *)getPairedDevices;
@end

int main(int argc, char** argv) {
    @autoreleasepool {
        if (!dlopen("/System/Library/PrivateFrameworks/NanoRegistry.framework/NanoRegistry", RTLD_NOW)) {
            puts("registry unavailable");
            return 1;
        }
        Class cls = NSClassFromString(@"NRPairedDeviceRegistry");
        if (![cls respondsToSelector:@selector(sharedInstance)]) return 2;
        NRPairedDeviceRegistry *registry = [cls sharedInstance];
        if (![registry respondsToSelector:@selector(getPairedDevices)]) return 3;
        puts("registry ready");
        fflush(stdout);
        for (int i = 0; i < 2; ++i) {
            NSArray *devices = [registry getPairedDevices];
            if (![devices isKindOfClass:NSArray.class]) return 4;
            printf("registry read %d count %lu\n", i, (unsigned long)devices.count);
            fflush(stdout);
        }
        if (argc == 2 && !strcmp(argv[1], "settle")) sleep(5);
    }
    return 0;
}
