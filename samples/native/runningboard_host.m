// Exercise the 21D61 RBSConnection across a real SceneHost XPC connection.
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <stdio.h>
#include <unistd.h>

@interface NSObject (ProcessQuery)
+ (id)sharedInstance;
+ (id)currentProcess;
+ (id)identifierWithPid:(pid_t)pid;
+ (id)instanceWithIdentifier:(id)identifier identity:(id)identity;
+ (id)identityForDaemonJobLabel:(NSString *)name;
- (id)instance;
- (id)hostProcessForInstance:(id)instance error:(NSError **)error;
@end

static id instance(pid_t pid) {
    id identifier = [NSClassFromString(@"RBSProcessIdentifier") identifierWithPid:pid];
    id identity = [NSClassFromString(@"RBSProcessIdentity") identityForDaemonJobLabel:@"test.unregistered"];
    return [NSClassFromString(@"RBSProcessInstance") instanceWithIdentifier:identifier identity:identity];
}

int main(void) {
    @autoreleasepool {
        if (!dlopen("/System/Library/PrivateFrameworks/RunningBoardServices.framework/RunningBoardServices", RTLD_NOW))
            return 1;
        id connection = [NSClassFromString(@"RBSConnection") sharedInstance];
        id selfInstance = [[NSClassFromString(@"RBSProcessHandle") currentProcess] instance];
        id mismatch = instance(getpid()), other = instance(INT_MAX);
        if (!connection || !selfInstance || !mismatch || !other) return 2;
        // 21D61 RBSProcessInstance isEqual: 0x196e72738..0x196e72810:
        // different identity metadata for the same pid logs a diagnostic
        // but still compares equal. Query an absent pid for error 3.
        const BOOL authorized = getenv("RBS_QUERY_ENTITLED") != NULL;
        int failed = 0;
        unsigned index = 0;
        for (id target in @[selfInstance, mismatch, other, selfInstance]) {
            NSError *error = nil;
            id host = [connection hostProcessForInstance:target error:&error];
            printf("host query %u handle=%d domain=%s code=%ld reason=%s\n", index, host != nil,
                   error.domain.UTF8String ?: "none", (long)error.code, error.localizedFailureReason.UTF8String ?: "none");
            fflush(stdout);
            if (host) failed = 3;
            if (index != 2 && error) failed = 4;
            if (index == 2 && authorized && (![error.domain isEqualToString:@"RBSRequestErrorDomain"] ||
                    error.code != 3 || ![error.localizedFailureReason isEqualToString:@"No process found"])) failed = 5;
            if (index == 2 && !authorized && (![error.domain isEqualToString:@"RBSServiceErrorDomain"] ||
                    error.code != 1 || ![error.localizedFailureReason isEqualToString:@"Client not entitled"])) failed = 6;
            ++index;
        }
        return failed;
    }
}
