// The database service of lsd (com.apple.lsd.mapdb) for the hosted App.
//
// 21D61 CoreServices answers UTType, UTTypeCopyPreferredTagWithClass, the
// package and type resource values of NSURL, and NSFileCoordinator's reads
// in the calling process, from the LaunchServices database it gets once from
// lsd: _LSCopyServerStore (0x187bcbb3c) sends -[_LSDReadProtocol
// getServerStoreNonBlockingWithCompletionHandler:] and receives a _CSStore
// (shared memory) with its FSNode. Without an answer every one of those calls
// fails, and with them copy and paste, whose data travels in files.
//
// The database is the one the shipped lsd builds from the system's own
// declarations, once per firmware: ipa-runner --build-launch-services starts
// this program next to lsd (ipa_build_launch_services). For an App's launch
// the runner adds the two files to this bundle. The database lists no user
// App: requests about App records, opening URLs and the write services have
// no provider here.
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <unistd.h>

static NSString* const kService = @"com.apple.lsd.mapdb";
enum { kSeeded = 0x100 }; // _LSDatabaseGetSessionStatus, below
static id g_store, g_node, g_system_store, g_system_node;

static void ls_log(NSString* line) { fprintf(stderr, "[launchservices] %s\n", line.UTF8String); }

@interface NSObject (IPACoreServices)
- (id)initWithContentsOfURL:(NSURL*)url error:(NSError**)error;            // _CSStore
- (id)initWithURL:(NSURL*)url flags:(uint32_t)flags error:(NSError**)error; // FSNode
+ (NSXPCInterface*)XPCInterface;                                           // _LSDReadService
- (void)getServerStatusWithCompletionHandler:(void (^)(uint32_t))reply;    // _LSDReadProtocol
- (void)getServerStoreNonBlockingWithCompletionHandler:(void (^)(id, id, NSXPCListenerEndpoint*, BOOL, NSError*))reply;
- (void)getSystemContentStoreWithCompletionHandler:(void (^)(id, id, NSError*))reply;
@end

@interface IPALaunchServicesReader : NSObject
@end

@implementation IPALaunchServicesReader
// _LSDatabaseGetSessionStatus (0x187bcd920): 0x100 once the database is
// seeded, 0x80 and 0x400 while it is being built, 0x200 when it is stale.
- (void)getServerStatusWithCompletionHandler:(void (^)(uint32_t))reply {
    reply(kSeeded);
}

// -[_LSDReadClient getServerStoreNonBlockingWithCompletionHandler:]
// (0x187bcd47c) with a finished database: no endpoint to wait on.
- (void)getServerStoreNonBlockingWithCompletionHandler:(void (^)(id, id, NSXPCListenerEndpoint*, BOOL, NSError*))reply {
    reply(g_store, g_node, nil, NO, nil);
}

- (void)getSystemContentStoreWithCompletionHandler:(void (^)(id, id, NSError*))reply {
    reply(g_system_store, g_system_node, nil);
}
@end

@interface IPALaunchServicesListener : NSObject <NSXPCListenerDelegate>
@end

@implementation IPALaunchServicesListener
- (BOOL)listener:(NSXPCListener*)listener shouldAcceptNewConnection:(NSXPCConnection*)connection {
    connection.exportedInterface = [objc_getClass("_LSDReadService") XPCInterface];
    connection.exportedObject = [IPALaunchServicesReader new];
    [connection resume];
    return YES;
}
@end

static BOOL open_store(NSString* directory, NSString* name, __strong id* store, __strong id* node) {
    NSString* path = [directory stringByAppendingPathComponent:[name stringByAppendingPathExtension:@"csstore"]];
    if (access(path.fileSystemRepresentation, R_OK)) return NO; // this firmware's database has not been built
    NSURL* url = [NSURL fileURLWithPath:path isDirectory:NO];
    NSError* error = nil;
    *store = [[objc_getClass("_CSStore") alloc] initWithContentsOfURL:url error:&error];
    if (*store) *node = [[objc_getClass("FSNode") alloc] initWithURL:url flags:0 error:&error];
    if (*store && *node) return YES;
    ls_log([NSString stringWithFormat:@"%@: %@", name, error]);
    return NO;
}

// Without a database the name stays unclaimed and clients get the lookup
// error they get today.
void ipa_start_launch_services(void) {
    dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_NOW);
    NSString* bundle = NSBundle.mainBundle.bundlePath;
    if (!open_store(bundle, @"LaunchServices", &g_store, &g_node) ||
        !open_store(bundle, @"SystemContent", &g_system_store, &g_system_node)) return;
    static NSXPCListener* listener;
    static IPALaunchServicesListener* delegate;
    delegate = [IPALaunchServicesListener new];
    listener = ((id (*)(id, SEL, id))objc_msgSend)([NSXPCListener alloc], sel_registerName("initWithMachServiceName:"), kService);
    listener.delegate = delegate;
    [listener resume];
    ls_log([NSString stringWithFormat:@"serving %@", kService]);
}

// CoreServicesStore 0x1a9d79e6c: the attributes of the file, then 2 to write through a temporary file.
typedef BOOL (*WriteStore)(CFTypeRef store, CFURLRef url, CFDictionaryRef attributes, uint32_t options, CFErrorRef* error);

static BOOL write_store(WriteStore write, id store, NSString* name) {
    NSURL* url = [NSURL fileURLWithPath:[@"/private/var/tmp" stringByAppendingPathComponent:[name stringByAppendingPathExtension:@"csstore"]]];
    CFErrorRef error = NULL;
    if (store && write((__bridge CFTypeRef)store, (__bridge CFURLRef)url, NULL, 0, &error)) return YES;
    ls_log([NSString stringWithFormat:@"%@ was not written: %@", name, (__bridge id)error]);
    return NO;
}

// ipa-runner --build-launch-services: waits for the lsd of this boot to build its database and leaves the two stores it
// answers with in /private/var/tmp, where the runner takes them. Returns the exit status.
int ipa_build_launch_services(void) {
    dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_NOW);
    const WriteStore write = (WriteStore)dlsym(RTLD_DEFAULT, "_CSStoreWriteToURL");
    Class service = objc_getClass("_LSDReadService");
    if (!write || !service) { ls_log(@"no _CSStoreWriteToURL or _LSDReadService"); return 70; }
    NSXPCConnection* connection = ((id (*)(id, SEL, id, NSUInteger))objc_msgSend)(
        [NSXPCConnection alloc], sel_registerName("initWithMachServiceName:options:"), kService, 0);
    connection.remoteObjectInterface = [service XPCInterface];
    [connection resume];
    __block NSError* failure = nil;
    id lsd = [connection synchronousRemoteObjectProxyWithErrorHandler:^(NSError* error) { failure = error; }];
    for (uint32_t last = ~0u;;) {
        __block uint32_t status = 0;
        [lsd getServerStatusWithCompletionHandler:^(uint32_t now) { status = now; }];
        if (failure) { ls_log([NSString stringWithFormat:@"lsd: %@", failure]); return 71; }
        if (status != last) ls_log([NSString stringWithFormat:@"database status %#x", last = status]);
        if (status == kSeeded) break;
        usleep(200000);
    }
    __block id store = nil, system = nil;
    [lsd getServerStoreNonBlockingWithCompletionHandler:^(id s, id node, NSXPCListenerEndpoint* e, BOOL b, NSError* error) {
        store = s;
        failure = error;
    }];
    if (!failure) [lsd getSystemContentStoreWithCompletionHandler:^(id s, id node, NSError* error) {
        system = s;
        failure = error;
    }];
    if (failure) { ls_log([NSString stringWithFormat:@"lsd's database: %@", failure]); return 71; }
    if (!write_store(write, system, @"SystemContent") || !write_store(write, store, @"LaunchServices")) return 72;
    id again = nil, node = nil;
    if (!open_store(@"/private/var/tmp", @"SystemContent", &again, &node) || !open_store(@"/private/var/tmp", @"LaunchServices", &again, &node))
        return 72;
    ls_log(@"database written");
    return 0;
}
