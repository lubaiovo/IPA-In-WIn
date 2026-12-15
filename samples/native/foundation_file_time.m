#import <Foundation/Foundation.h>
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc != 3) return 2;
        const long long seconds = strtoll(argv[1], 0, 10);
        const long nanos = strtol(argv[2], 0, 10);
        NSString *path = @"/private/var/tmp/foundation-file-time";
        if (![[NSFileManager defaultManager] createFileAtPath:path contents:[NSData data] attributes:nil]) return 3;
        NSDate *date = [NSDate dateWithTimeIntervalSince1970:(double)seconds + (double)nanos / 1e9];
        printf("seconds=%lld nanos=%ld date=%.17g\n", seconds, nanos, date.timeIntervalSince1970); fflush(stdout);
        NSError *error = nil;
        BOOL ok = [[NSFileManager defaultManager] setAttributes:@{NSFileModificationDate:date} ofItemAtPath:path error:&error];
        struct stat st;
        int sr = stat(path.UTF8String, &st);
        printf("ok=%d error=%s stat=%d at=%lld,%ld mt=%lld,%ld\n", ok,
               error ? error.description.UTF8String : "none", sr,
               (long long)st.st_atimespec.tv_sec, st.st_atimespec.tv_nsec,
               (long long)st.st_mtimespec.tv_sec, st.st_mtimespec.tv_nsec);
        return ok && !sr ? 0 : 4;
    }
}
