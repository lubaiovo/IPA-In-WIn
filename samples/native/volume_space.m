// The space an App may use: NSURLVolumeAvailableCapacityForImportantUsageKey asks the CacheDelete daemon, and Apps look at
// it before a download.
#import <Foundation/Foundation.h>
#include <stdio.h>

int main(void) {
    @autoreleasepool {
        NSURL *home = [NSURL fileURLWithPath:NSHomeDirectory()];
        NSNumber *plain = nil, *important = nil, *opportunistic = nil;
        NSError *error = nil;
        if (![home getResourceValue:&plain forKey:NSURLVolumeAvailableCapacityKey error:&error] ||
            ![home getResourceValue:&important forKey:NSURLVolumeAvailableCapacityForImportantUsageKey error:&error] ||
            ![home getResourceValue:&opportunistic forKey:NSURLVolumeAvailableCapacityForOpportunisticUsageKey error:&error])
            return printf("volume space: %s\n", error.description.UTF8String), 1;
        const double free = plain.doubleValue;
        if (free <= 0 || important.doubleValue < free * .9 || opportunistic.doubleValue <= 0)
            return printf("volume space: %.0f, for important use %.0f, opportunistic %.0f\n", free, important.doubleValue,
                          opportunistic.doubleValue), 2;
        puts("the space for important use is the free space verified");
    }
    return 0;
}
