// Two ends of an App that libraries of the system know the reason of: an exception nobody caught, and an object of
// libdispatch let go of while it is suspended. The reason is in the __crash_info of the library, where the crash report
// of a device takes it from.
#import <Foundation/Foundation.h>
#include <string.h>

int main(int argc, char *argv[]) {
    @autoreleasepool {
        if (argc > 1 && !strcmp(argv[1], "suspended")) {
            CFTypeRef queue = CFBridgingRetain(dispatch_queue_create("dev.ipaworkbench.suspended", DISPATCH_QUEUE_SERIAL));
            dispatch_suspend((__bridge dispatch_queue_t)queue);
            CFRelease(queue);
        } else {
            [NSException raise:NSInternalInconsistencyException format:@"nobody catches this"];
        }
    }
    return 0;
}
