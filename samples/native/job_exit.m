// Leave the write to cfprefsd; the next launch must read it from disk.
#import <Foundation/Foundation.h>
#include <stdio.h>

int main(void) {
    @autoreleasepool {
        NSUserDefaults *defaults = NSUserDefaults.standardUserDefaults;
        NSInteger value = [defaults integerForKey:@"launchCount"];
        [defaults setInteger:value + 1 forKey:@"launchCount"];
        printf("previous launches: %ld\n", (long)value);
    }
    return 0;
}
