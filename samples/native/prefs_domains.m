#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <stdio.h>
#include <unistd.h>
// The local iOS SDK exports libxpc through libSystem but omits xpc/xpc.h.
typedef struct _xpc_object_s *xpc_object_t;
extern xpc_object_t xpc_dictionary_create(const char *const *, const xpc_object_t *, size_t);
extern void xpc_dictionary_set_uint64(xpc_object_t, const char *, uint64_t);
extern void xpc_dictionary_set_int64(xpc_object_t, const char *, int64_t);
extern void xpc_dictionary_set_string(xpc_object_t, const char *, const char *);
extern void xpc_release(xpc_object_t);

static int signal_job(const char *name, int64_t signal) {
    int (*call)(int, xpc_object_t, xpc_object_t *) = dlsym(RTLD_DEFAULT, "_xpc_domain_routine");
    if (!call) return -1;
    xpc_object_t request = xpc_dictionary_create(NULL, NULL, 0), reply = NULL;
    xpc_dictionary_set_uint64(request, "type", 5);
    xpc_dictionary_set_uint64(request, "handle", getpid());
    xpc_dictionary_set_string(request, "name", name);
    xpc_dictionary_set_int64(request, "signal", signal);
    int result = call(812, request, &reply);
    if (reply) xpc_release(reply);
    xpc_release(request);
    return result;
}

#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <stdlib.h>
#include <string.h>

static CFStringRef domain = CFSTR("dev.ipaworkbench.domaincheck");
static int change(CFStringRef user, CFStringRef value) {
    CFPreferencesSetValue(CFSTR("probe"),value,domain,user,kCFPreferencesAnyHost);
    return CFPreferencesSynchronize(domain,user,kCFPreferencesAnyHost);
}

int main(void) {
    @autoreleasepool {
        setvbuf(stdout,NULL,_IOLBF,0);
        if (getenv("COST")) {
            CFAbsoluteTime began = CFAbsoluteTimeGetCurrent();
            NSUserDefaults *suite = [[NSUserDefaults alloc] initWithSuiteName:@"dev.ipaworkbench.domaincheck"];
            [suite setInteger:13 forKey:@"sample"];
            BOOL ok = [suite synchronize];
            printf("ready first=%.1fms sync=%d value=%ld\n",(CFAbsoluteTimeGetCurrent()-began)*1000,ok,(long)[suite integerForKey:@"sample"]);
            usleep(800000);
            return 0;
        }
        if (!getenv("READ_BACK")) {
            __block int current = 0, system = 0;
            dispatch_apply(2,dispatch_get_global_queue(0,0),^(size_t index) {
                @autoreleasepool {
                    if (index) current = change(kCFPreferencesCurrentUser,CFSTR("user"));
                    else system = change(kCFPreferencesAnyUser,CFSTR("system"));
                }
            });
            printf("write current=%d system=%d\n",current,system);
        }
        for (int i=0;i<2;++i) {
            CFStringRef user = i ? kCFPreferencesAnyUser : kCFPreferencesCurrentUser;
            id item = CFBridgingRelease(CFPreferencesCopyValue(CFSTR("probe"),domain,user,kCFPreferencesAnyHost));
            printf("read %d %s\n",i,item ? [[item description] UTF8String] : "missing");
        }
        if (getenv("RESTART")) {
            int result = signal_job(getenv("RESTART"),9) /* an endpoint of the job */;
            printf("signal %d\n",result);
            usleep(400000);
            domain = CFSTR("dev.ipaworkbench.afterrestart");
            printf("restarted sync=%d\n",change(kCFPreferencesAnyUser,CFSTR("fresh")));
            // The whole search list of a suite, which needs both jobs.
            NSUserDefaults *suite = [[NSUserDefaults alloc] initWithSuiteName:@"dev.ipaworkbench.domaincheck"];
            [suite setInteger:14 forKey:@"sample"];
            printf("suite sync=%d\n",[suite synchronize]);
            printf("user after restart=%d\n",change(kCFPreferencesCurrentUser,CFSTR("fresh user")));
        }
    }
    return 0;
}
