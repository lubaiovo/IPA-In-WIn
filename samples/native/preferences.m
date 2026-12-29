// Two instances in the same bootstrap domain share cfprefsd. Use notifyd
// only to order registration and writing. The value must arrive by KVO.
#import <Foundation/Foundation.h>
#include <notify.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static NSString *const key = @"sample-value";

@interface Observer : NSObject
@property(atomic) BOOL received;
@end
@implementation Observer
- (void)observeValueForKeyPath:(NSString *)path ofObject:(id)object change:(NSDictionary *)change context:(void *)context {
    if ([path isEqualToString:key] && [change[NSKeyValueChangeNewKey] isEqual:@"checked"])
        self.received = YES;
}
@end

static int writeValue(NSUserDefaults *prefs) {
    [prefs setObject:@"checked" forKey:key];
    if (![prefs synchronize]) return 1;
    if (![[prefs stringForKey:key] isEqual:@"checked"]) return 2;
    puts("checked");
    return 0;
}

static int peer(NSUserDefaults *prefs, BOOL writer, int token) {
    if (writer) {
        for (int i=0; i<1500; ++i) {
            uint64_t state;
            if (notify_get_state(token,&state)) return 3;
            if (state == 1) {
                int result = writeValue(prefs);
                return result ? result : notify_set_state(token,2);
            }
            usleep(10000);
        }
        return 4;
    }
    if ([prefs objectForKey:key]) return 5;
    Observer *observer = [Observer new];
    [prefs addObserver:observer forKeyPath:key options:NSKeyValueObservingOptionNew context:NULL];
    int error = notify_set_state(token,1);
    // The runner stops the other job when this client exits.
    uint64_t state = 0;
    for (NSDate *end = [NSDate dateWithTimeIntervalSinceNow:15]; !error && end.timeIntervalSinceNow>0;) {
        error = notify_get_state(token,&state);
        if (state == 2 && observer.received) break;
        [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:.05]];
    }
    [prefs removeObserver:observer forKeyPath:key];
    if (error || state != 2 || !observer.received || ![[prefs stringForKey:key] isEqual:@"checked"]) return 6;
    puts("notified");
    return 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        setvbuf(stdout,NULL,_IOLBF,0);
        NSUserDefaults *prefs = [[NSUserDefaults alloc] initWithSuiteName:@"dev.ipaworkbench.preferences"];
        if (getenv("PREFS_READ")) {
            if (![[prefs stringForKey:key] isEqual:@"checked"]) return 7;
            puts("reopened");
            return 0;
        }
        BOOL writer = argc > 1 && !strcmp(argv[1],"writer");
        if (!writer && !getenv("PREFS_OBSERVE")) return writeValue(prefs);
        int token;
        if (notify_register_check("dev.ipaworkbench.preferences.ready",&token)) return 8;
        int result = peer(prefs,writer,token);
        notify_cancel(token);
        return result;
    }
}
