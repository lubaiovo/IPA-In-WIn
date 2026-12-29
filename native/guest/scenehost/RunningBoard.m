// RunningBoard service (com.apple.runningboard) of the scene host.
//
// On a device runningboardd owns this name (/System/Library/LaunchDaemons/
// com.apple.runningboardd.plist). Every process links RunningBoardServices;
// its RBSConnection sends RBSXPCMessage requests: an XPC dictionary with
// "rbs_selector" and "rbs_argument_N", values encoded by RBSXPCCoder. A reply
// carries "return-value" or "__RBSXPCError__" (21D61 RunningBoardServices
// 0x196e6effc). "void_" requests get an empty reply, "async_" ones none
// (-[RBSConnection invalidateAssertionWithIdentifier:error:] 0x196e765a8).
// Requests are decoded and replies encoded by the real RunningBoardServices
// classes, the way RunningBoard.framework's RBConnectionClient does.
//
// What this service models, and what it does not:
// - Process handles for the processes that connect, built like
//   runningboardd's RBProcess (0x208118528..0x208118810): instance (pid and
//   identity), audit token of the connection, identity's default manage flags.
//   The identity comes from the executable (an App bundle, an XPC service
//   bundle, otherwise a daemon). Processes that never connected are unknown.
// - Process state: running. The App this host gave a foreground scene holds
//   the FrontBoard visibility and LaunchServices user-facing endowments, which
//   SpringBoard grants through RunningBoard on a device (WebKit's
//   EndowmentStateTracker, 0x19cb72c6c, reads them).
// - Assertions are granted and recorded; their attributes take no effect on
//   scheduling, which the host does not model (no jetsam or suspension).
// - Process name (proc_pidinfo) and Info.plist values, and the client check
//   runningboardd applies to them and to death subscriptions: the process-state
//   entitlement domain, or a request about the client itself.
// Other requests are answered with an error naming the request.
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <sys/event.h>
#include <sys/wait.h>
#include <unistd.h>

// The public libxpc interface (macOS SDK xpc/xpc.h, xpc/connection.h); the
// iOS SDK ships the library (re-exported by libSystem) without the headers.
typedef void* xpc_object_t;
typedef void* xpc_connection_t;
typedef const struct _xpc_type_s* xpc_type_t;
extern const struct _xpc_type_s _xpc_type_connection, _xpc_type_dictionary, _xpc_type_error;
extern const struct _xpc_dictionary_s _xpc_error_connection_invalid;
#define XPC_TYPE_CONNECTION (&_xpc_type_connection)
#define XPC_TYPE_DICTIONARY (&_xpc_type_dictionary)
#define XPC_TYPE_ERROR (&_xpc_type_error)
#define XPC_CONNECTION_MACH_SERVICE_LISTENER (1 << 0)
typedef void (^xpc_handler_t)(xpc_object_t);
xpc_connection_t xpc_connection_create_mach_service(const char* name, dispatch_queue_t queue, uint64_t flags);
void xpc_connection_set_event_handler(xpc_connection_t connection, xpc_handler_t handler);
void xpc_connection_set_target_queue(xpc_connection_t connection, dispatch_queue_t queue);
void xpc_connection_resume(xpc_connection_t connection);
pid_t xpc_connection_get_pid(xpc_connection_t connection);
xpc_type_t xpc_get_type(xpc_object_t object);
xpc_object_t xpc_retain(xpc_object_t object);
void xpc_release(xpc_object_t object);
typedef struct { unsigned int val[8]; } ipa_audit_token_t;
void xpc_connection_get_audit_token(xpc_connection_t connection, ipa_audit_token_t* token); // libxpc SPI
int proc_pidpath(int pid, void* buffer, uint32_t size); // libproc (macOS SDK libproc.h)

@interface NSObject (RunningBoardPrivate)
+ (id)messageForXPCMessage:(xpc_object_t)message;
+ (id)messageForMethod:(SEL)method varguments:(id)first, ...;
- (void)sendToConnection:(xpc_connection_t)connection;
+ (id)exitContextForNamespace:(unsigned)ns code:(uint64_t)code wait4Status:(int)status;
- (SEL)method;
- (id)decodeArgumentWithClass:(Class)cls atIndex:(NSUInteger)index allowNil:(BOOL)allowNil error:(NSError**)error;
- (id)reply;
- (id)payload;
- (void)encodeObject:(id)object forKey:(NSString*)key;
- (void)send;
+ (id)identityForEmbeddedApplicationIdentifier:(NSString*)identifier;
+ (id)identityForXPCServiceIdentifier:(NSString*)identifier;
+ (id)identityForDaemonJobLabel:(NSString*)label;
- (unsigned char)defaultManageFlags;
+ (id)identifierWithPid:(int)pid;
+ (id)instanceWithIdentifier:(id)identifier identity:(id)identity;
- (id)initWithInstance:(id)instance auditToken:(id)token bundleData:(id)data manageFlags:(unsigned char)flags
    beforeTranslocationBundlePath:(NSString*)before executablePath:(NSString*)path cache:(BOOL)cache;
+ (id)stateWithProcess:(id)handle;
- (void)setTaskState:(unsigned char)state;
- (void)setEndowmentNamespaces:(NSSet*)namespaces;
- (BOOL)matchesProcess:(id)process;
- (void)setHandle:(id)handle;
- (void)setAssertionIdentifiersByOldIdentifier:(NSDictionary*)map;
- (void)setAssertionErrorsByOldIdentifier:(NSDictionary*)map;
- (NSArray*)assertionDescriptors;
- (id)identifier;
- (id)identity;
- (int)rbs_pid;
@end

static void rb_log(NSString* text) {
    fprintf(stderr, "[runningboard] %s\n", text.UTF8String);
    fflush(stderr);
}

static Class rb_class(const char* name) {
    Class cls = objc_getClass(name);
    if (!cls) {
        rb_log([NSString stringWithFormat:@"missing class %s", name]);
        exit(70);
    }
    return cls;
}

static NSString* g_foreground_bundle;                  // the App given a foreground scene
static NSMutableDictionary<NSNumber*, id>* g_handles;  // pid -> RBSProcessHandle
static NSMutableDictionary<NSNumber*, NSString*>* g_executables; // pid -> executable path
static NSMutableDictionary* g_assertions;              // RBSAssertionIdentifier -> RBSAssertionDescriptor
static dispatch_queue_t g_service_queue;
static int g_exit_queue = -1;
static dispatch_source_t g_exit_source;
static NSMutableDictionary<NSNumber*, NSMutableSet<NSValue*>*>* g_subscribers;

// RBSProcessState.taskState of a process that runs (RBSTaskStateRunningScheduled;
// WebKit endowmentsForHandle 0x19cb72b68 requires it).
static const unsigned char kTaskStateRunning = 4;

static NSString* bundle_identifier(NSString* bundle) {
    NSDictionary* info = [NSDictionary dictionaryWithContentsOfFile:[bundle stringByAppendingPathComponent:@"Info.plist"]];
    id value = info[@"CFBundleIdentifier"];
    return [value isKindOfClass:NSString.class] ? value : nil;
}

// runningboardd identifies a process by its launchd job; here by what the
// job runs: the executable of an App bundle, of an XPC service bundle, or
// another program (a daemon of this runner).
static id identity_for_executable(NSString* path) {
    NSString* bundle = path.stringByDeletingLastPathComponent;
    if ([bundle.pathExtension isEqualToString:@"app"]) {
        NSString* identifier = bundle_identifier(bundle);
        if (identifier) return [rb_class("RBSProcessIdentity") identityForEmbeddedApplicationIdentifier:identifier];
        rb_log([NSString stringWithFormat:@"%@ has no readable bundle identifier", bundle]);
    }
    // An XPC service bundle: Name.xpc/Name (iOS bundles are flat).
    if ([bundle.pathExtension isEqualToString:@"xpc"]) {
        NSString* identifier = bundle_identifier(bundle);
        if (identifier) return [rb_class("RBSProcessIdentity") identityForXPCServiceIdentifier:identifier];
    }
    return [rb_class("RBSProcessIdentity") identityForDaemonJobLabel:path.lastPathComponent];
}

kern_return_t task_name_for_pid(mach_port_name_t target, int pid, mach_port_name_t* name); // mach/mach_traps.h

// The process handle runningboardd keeps for a process. A process that
// connected brings the audit token of its connection; any other is looked up
// by pid through its task name port (TASK_AUDIT_TOKEN), as runningboardd knows
// every process launchd started, not only its clients.
static id handle_for_pid(pid_t pid, const ipa_audit_token_t* connection_token) {
    id cached = g_handles[@(pid)];
    if (cached) return cached;
    ipa_audit_token_t raw;
    if (connection_token) raw = *connection_token;
    else {
        mach_port_name_t name = MACH_PORT_NULL;
        mach_msg_type_number_t count = TASK_AUDIT_TOKEN_COUNT;
        const kern_return_t looked_up = task_name_for_pid(mach_task_self(), pid, &name);
        const kern_return_t read = looked_up == KERN_SUCCESS
            ? task_info(name, TASK_AUDIT_TOKEN, (task_info_t)&raw, &count) : looked_up;
        if (name != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), name);
        if (read != KERN_SUCCESS) return nil; // no such process
    }
    char path[4 * 1024];
    if (proc_pidpath(pid, path, sizeof path) <= 0) {
        rb_log([NSString stringWithFormat:@"pid %d: no executable path", pid]);
        return nil;
    }
    NSString* executable = [NSString stringWithUTF8String:path];
    id identity = identity_for_executable(executable);
    id token = ((id (*)(id, SEL, ipa_audit_token_t))objc_msgSend)(rb_class("BSAuditToken"),
                                                                   sel_registerName("tokenFromAuditToken:"), raw);
    id instance = [rb_class("RBSProcessInstance") instanceWithIdentifier:[rb_class("RBSProcessIdentifier") identifierWithPid:pid]
                                                                identity:identity];
    id handle = [[rb_class("RBSProcessHandle") alloc] initWithInstance:instance auditToken:token bundleData:nil
                                                           manageFlags:[identity defaultManageFlags]
                                         beforeTranslocationBundlePath:nil executablePath:executable cache:YES];
    if (!handle) {
        rb_log([NSString stringWithFormat:@"pid %d: cannot create a process handle", pid]);
        return nil;
    }
    g_handles[@(pid)] = handle;
    g_executables[@(pid)] = executable;
    rb_log([NSString stringWithFormat:@"pid %d is %@", pid, handle]);
    return handle;
}

static id handle_for_connection(xpc_connection_t peer) {
    ipa_audit_token_t token;
    xpc_connection_get_audit_token(peer, &token);
    return handle_for_pid(xpc_connection_get_pid(peer), &token);
}

// A predicate naming one process by pid (RBSProcessIdentifierPredicate) may
// name a process that never connected; make its handle known first.
static void learn_predicate_process(id predicate) {
    id inner = ((id (*)(id, SEL))objc_msgSend)(predicate, sel_registerName("predicate"));
    if (![inner respondsToSelector:sel_registerName("identifier")]) return;
    id identifier = [inner identifier];
    if ([identifier respondsToSelector:sel_registerName("rbs_pid")]) handle_for_pid([identifier rbs_pid], NULL);
}

static id state_for_handle(id handle) {
    id state = [rb_class("RBSProcessState") stateWithProcess:handle];
    [state setTaskState:kTaskStateRunning];
    // The handle keeps no executable path of its own (-executablePath is nil
    // for a handle built here); the path is the one learned with the handle.
    NSString* bundle = g_executables[@([handle rbs_pid])].stringByDeletingLastPathComponent;
    if (g_foreground_bundle && [bundle.pathExtension isEqualToString:@"app"] &&
        [bundle_identifier(bundle) isEqualToString:g_foreground_bundle])
        [state setEndowmentNamespaces:[NSSet setWithObjects:@"com.apple.frontboard.visibility",
                                                             @"com.apple.launchservices.userfacing", nil]];
    return state;
}

static NSError* request_error(NSString* reason) {
    return [NSError errorWithDomain:@"RBSRequestErrorDomain" code:1 userInfo:@{NSLocalizedFailureReasonErrorKey: reason}];
}

static NSError* request_error_code(NSInteger code, NSString* reason) {
    return [NSError errorWithDomain:@"RBSRequestErrorDomain" code:code userInfo:@{NSLocalizedFailureReasonErrorKey: reason}];
}

xpc_object_t xpc_connection_copy_entitlement_value(xpc_connection_t connection, const char* entitlement); // libxpc SPI
extern const struct _xpc_type_s _xpc_type_bool;
bool xpc_bool_get_value(xpc_object_t value);
int csops_audittoken(pid_t, unsigned, void*, size_t, ipa_audit_token_t*);

static BOOL peer_has_flag(xpc_connection_t peer, const char* key) {
    xpc_object_t value = xpc_connection_copy_entitlement_value(peer, key);
    const BOOL granted = value && xpc_get_type(value) == &_xpc_type_bool && xpc_bool_get_value(value);
    if (value) xpc_release(value);
    return granted;
}

// 21D61 RunningBoard 0x20810ec80..0x20810ece8 adds the app-state-monitor
// entitlement for a CS_VALID | CS_PLATFORM_BINARY client (not CS_PLATFORM_PATH),
// except test binaries. Security SecTaskGetCodeSignStatus uses CS_OPS_STATUS
// with the peer's audit token, including its pidversion, not just its pid.
static BOOL platform_state_monitor(xpc_connection_t peer) {
    ipa_audit_token_t token;
    xpc_connection_get_audit_token(peer, &token);
    uint32_t flags = 0;
    const pid_t pid = xpc_connection_get_pid(peer);
    if (pid <= 0 || csops_audittoken(pid, 0, &flags, sizeof flags, &token) ||
        (flags & 0x0c000001) != 0x04000001 || peer_has_flag(peer, "com.apple.runningboard.testbinary"))
        return NO;
    // RBProcess.isTestApp, 0x20810f0bc..0x20810f130.
    bool (*internal)(const char*) = dlsym(RTLD_DEFAULT, "os_variant_has_internal_content");
    if (!internal) return NO;
    if (internal("runningboard")) {
        char path[4096];
        if (proc_pidpath(pid, path, sizeof path) <= 0 ||
            [[NSString stringWithUTF8String:path] hasPrefix:@"/AppleInternal/Tests/RunningBoard/"]) return NO;
    }
    return YES;
}

// -[RBConnectionClient hasEntitlementDomain:] for domain 1 (RunningBoard
// 0xe4c8: any of these three entitlements, true-valued), or, failing that, a
// request about the client itself (RunningBoard 0x491c0 also admits the
// client's host processes; this host runs no extensions).
static BOOL may_query_process(xpc_connection_t peer, pid_t target) {
    static const char* const entitlements[] = {"com.apple.runningboard.process-state",
                                               "com.apple.assertiond.app-state-monitor",
                                               "com.apple.multitasking.termination"};
    for (size_t i = 0; i < sizeof entitlements / sizeof *entitlements; ++i)
        if (peer_has_flag(peer, entitlements[i])) return YES;
    // This process is also the system App (SpringBoard's role), which holds
    // these entitlements on a device.
    if (xpc_connection_get_pid(peer) == getpid()) return YES;
    return target == xpc_connection_get_pid(peer) || platform_state_monitor(peer);
}

static NSError* not_entitled(void) {
    return ((NSError* (*)(id, SEL, NSString*, BOOL))objc_msgSend)(NSError.class, sel_registerName("rbs_errorClientNotEntitled:permanent:"),
                                                                @"com.apple.runningboard.process-state", NO);
}

int proc_pidinfo(int pid, int flavor, uint64_t arg, void* buffer, int size); // libproc (macOS SDK libproc.h)

static void reply_with(id message, id value, NSError* error) {
    id reply = [message reply];
    if (!reply) return; // the request expects no reply
    // A handle encodes as a key into the receiver's handle cache unless the
    // encoding thread asks for its full form (-[RBSProcessHandle
    // encodeWithRBSXPCCoder:] 0x196e6b184); a client cannot resolve a key of
    // a process it has not seen, so replies carry handles in full.
    NSMutableDictionary* thread = NSThread.currentThread.threadDictionary;
    thread[@"RBSProcessHandleFullEncode"] = @YES;
    if (error) [[reply payload] encodeObject:error forKey:@"__RBSXPCError__"];
    else if (value) [[reply payload] encodeObject:value forKey:@"return-value"];
    [thread removeObjectForKey:@"RBSProcessHandleFullEncode"];
    [reply send];
}

static id argument(id message, const char* cls, NSUInteger index, NSError** error) {
    return [message decodeArgumentWithClass:rb_class(cls) atIndex:index allowNil:NO error:error];
}

static id grant(id descriptor, pid_t client) {
    // runningboardd numbers assertions per server: +identifierWithClientPid:.
    id identifier = ((id (*)(id, SEL, int))objc_msgSend)(rb_class("RBSAssertionIdentifier"),
                                                         sel_registerName("identifierWithClientPid:"), client);
    g_assertions[identifier] = descriptor;
    return identifier;
}

// 21D61 RBSConnection 0x196e7d19c keeps an array of handlers per process
// identifier and 0x196e9359c consumes all of them on one notification.
// A connection may disappear before its target. Use EVFILT_PROC rather
// than treating XPC invalidation as an exit, and deliver on the same
// serial queue as registration so an immediate death can't lose a handler.
static void deliver_exit(pid_t target, int status) {
    NSNumber* key = @(target);
    NSSet* clients = g_subscribers[key];
    [g_subscribers removeObjectForKey:key];
    [g_handles removeObjectForKey:key];
    [g_executables removeObjectForKey:key];
    if (!clients.count) return;
    // RBSProcessExitContext 0x196e87c14. kern_sig.c OS_REASON_SIGNAL
    // (sys/reason.h 2) for signals, no reason for an ordinary exit.
    unsigned signal = WIFSIGNALED(status) ? WTERMSIG(status) : 0;
    id context = [rb_class("RBSProcessExitContext") exitContextForNamespace:signal ? 2 : 0
                                                                       code:signal wait4Status:status];
    id identifier = [rb_class("RBSProcessIdentifier") identifierWithPid:target];
    for (NSValue* client in clients) {
        id message = [rb_class("RBSXPCMessage") messageForMethod:sel_registerName("async_processDidExit:withContext:")
                                                     varguments:identifier, context, nil];
        [message sendToConnection:client.pointerValue];
    }
}

static NSError* watch_exit(pid_t target, xpc_connection_t peer) {
    if (g_exit_queue < 0) {
        g_exit_queue = kqueue();
        if (g_exit_queue < 0) return [NSError errorWithDomain:NSPOSIXErrorDomain code:errno userInfo:nil];
        g_exit_source = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, g_exit_queue, 0, g_service_queue);
        if (!g_exit_source) {
            close(g_exit_queue);
            g_exit_queue = -1;
            return request_error(@"Cannot monitor process exits");
        }
        g_subscribers = [NSMutableDictionary dictionary];
        dispatch_source_set_event_handler(g_exit_source, ^{
            @autoreleasepool {
                struct timespec now = {0};
                struct kevent events[16];
                int n;
                do {
                    n = kevent(g_exit_queue, NULL, 0, events, 16, &now);
                    for (int i=0; i<n; ++i) {
                        if (events[i].flags & EV_ERROR) {
                            rb_log([NSString stringWithFormat:@"process event error %ld", (long)events[i].data]);
                            continue;
                        }
                        deliver_exit((pid_t)events[i].ident, (int)events[i].data);
                    }
                } while (n > 0 || (n < 0 && errno == EINTR));
                if (n < 0) rb_log([NSString stringWithFormat:@"exit event queue failed (%d)", errno]);
            }
        });
        dispatch_resume(g_exit_source);
    }
    NSNumber* key = @(target);
    if (!g_subscribers[key]) {
        struct kevent change;
        EV_SET(&change, target, EVFILT_PROC, EV_ADD, NOTE_EXIT | NOTE_EXITSTATUS, 0, NULL);
        if (kevent(g_exit_queue, &change, 1, NULL, 0, NULL) < 0)
            return errno == ESRCH ? request_error_code(3, @"No such process") :
                [NSError errorWithDomain:NSPOSIXErrorDomain code:errno userInfo:nil];
        g_subscribers[key] = [NSMutableSet set];
    }
    [g_subscribers[key] addObject:[NSValue valueWithPointer:peer]];
    return nil;
}

static void rb_handle(xpc_connection_t peer, xpc_object_t event) {
    id message = [rb_class("RBSXPCMessage") messageForXPCMessage:event];
    SEL method = message ? [message method] : NULL;
    const pid_t pid = xpc_connection_get_pid(peer);
    if (!method) {
        // RBSConnection's connection test sends a message without a selector.
        reply_with(message, nil, nil);
        return;
    }
    NSString* name = NSStringFromSelector(method);
    NSError* error = nil;
    if ([name isEqualToString:@"handshakeWithRequest:"]) {
        id request = argument(message, "RBSHandshakeRequest", 0, &error);
        id handle = request ? handle_for_connection(peer) : nil;
        if (!handle) return reply_with(message, nil, error ?: request_error(@"unknown process"));
        // Assertions a reconnecting client still holds are granted again.
        NSMutableDictionary* identifiers = [NSMutableDictionary dictionary];
        for (id descriptor in [request assertionDescriptors]) identifiers[[descriptor identifier]] = grant(descriptor, pid);
        id response = [rb_class("RBSHandshakeResponse") new];
        [response setHandle:handle];
        [response setAssertionIdentifiersByOldIdentifier:identifiers];
        [response setAssertionErrorsByOldIdentifier:@{}];
        return reply_with(message, response, nil);
    }
    if ([name isEqualToString:@"acquireAssertionWithDescriptor:error:"]) {
        id descriptor = argument(message, "RBSAssertionDescriptor", 0, &error);
        if (!descriptor) return reply_with(message, nil, error);
        id identifier = grant(descriptor, pid);
        return reply_with(message, identifier, nil);
    }
    if ([name isEqualToString:@"async_invalidateAssertionWithIdentifier:"] ||
        [name isEqualToString:@"void_invalidateAssertionWithIdentifier:error:"]) {
        id identifier = argument(message, "RBSAssertionIdentifier", 0, &error);
        if (identifier) [g_assertions removeObjectForKey:identifier];
        return reply_with(message, nil, error);
    }
    if ([name isEqualToString:@"statesForPredicate:descriptor:error:"]) {
        id predicate = argument(message, "RBSProcessPredicate", 0, &error);
        if (!predicate) return reply_with(message, nil, error);
        learn_predicate_process(predicate);
        NSMutableArray* states = [NSMutableArray array];
        for (id handle in g_handles.allValues)
            if ([predicate matchesProcess:handle]) [states addObject:state_for_handle(handle)];
        return reply_with(message, states, nil);
    }
    if ([name isEqualToString:@"lookupHandleForPredicate:error:"]) {
        id predicate = argument(message, "RBSProcessPredicate", 0, &error);
        if (!predicate) return reply_with(message, nil, error);
        learn_predicate_process(predicate);
        for (id handle in g_handles.allValues)
            if ([predicate matchesProcess:handle]) return reply_with(message, handle, nil);
        rb_log([NSString stringWithFormat:@"pid %d: no process matches %@", pid, predicate]);
        return reply_with(message, nil, request_error([NSString stringWithFormat:@"no process matches %@", predicate]));
    }
    if ([name isEqualToString:@"lookupHandleForKey:error:"]) {
        // Handles travel as keys into the process-wide handle cache, which
        // this process shares with the service (handles are made with cache:YES).
        id key = argument(message, "NSNumber", 0, &error);
        if (!key) return reply_with(message, nil, error);
        id handle = ((id (*)(id, SEL, id))objc_msgSend)(rb_class("RBSProcessHandle"), sel_registerName("_cachedHandleForKey:"), key);
        if (handle) return reply_with(message, handle, nil);
        rb_log([NSString stringWithFormat:@"pid %d: no process has key %@", pid, key]);
        return reply_with(message, nil, request_error([NSString stringWithFormat:@"no process has key %@", key]));
    }
    if ([name isEqualToString:@"lookupProcessName:error:"]) {
        // -[RBConnectionClient lookupProcessName:error:] (RunningBoard 0x33c30):
        // proc_pidinfo PROC_PIDTBSDINFO, the name is pbi_comm.
        NSNumber* target = argument(message, "NSNumber", 0, &error);
        if (!target) return reply_with(message, nil, error);
        if (!may_query_process(peer, target.intValue)) {
            rb_log([NSString stringWithFormat:@"pid %d: not entitled to the name of %d", pid, target.intValue]);
            return reply_with(message, nil, not_entitled());
        }
        struct { uint32_t words[12]; char comm[16]; char name[32]; uint32_t rest[10]; } info; // struct proc_bsdinfo, 0x88 bytes
        _Static_assert(sizeof info == 0x88, "proc_bsdinfo");
        if (proc_pidinfo(target.intValue, 3, 0, &info, sizeof info) != sizeof info)
            return rb_log([NSString stringWithFormat:@"pid %d: proc_pidinfo of %d failed (%d)", pid, target.intValue, errno]),
                   reply_with(message, nil, request_error_code(5, @"Could not get proc_pidinfo for pid"));
        info.comm[sizeof info.comm - 1] = 0;
        rb_log([NSString stringWithFormat:@"pid %d: process %d is named %s", pid, target.intValue, info.comm]);
        return reply_with(message, [NSString stringWithUTF8String:info.comm], nil);
    }
    if ([name isEqualToString:@"hostProcessForInstance:error:"]) {
        // 21D61 RunningBoard 0x33768..0x339a0: domain 1 or a permitted
        // identifier predicate, processForInstance:, then hostProcess.handle.
        // A missing process is error 3; a live, unhosted process has no
        // handle and no error. This service has no extension launches.
        // Neither the scene server nor a daemon's launching task is its host.
        id instance = argument(message, "RBSProcessInstance", 0, &error);
        if (!instance) return reply_with(message, nil, error);
        const pid_t target = [[instance identifier] rbs_pid];
        if (!may_query_process(peer, target)) {
            rb_log([NSString stringWithFormat:@"pid %d: not entitled to the host of %d", pid, target]);
            return reply_with(message, nil, not_entitled());
        }
        id handle = handle_for_pid(target, NULL);
        id known = handle ? ((id (*)(id, SEL))objc_msgSend)(handle, sel_registerName("instance")) : nil;
        char path[4096];
        if (![known isEqual:instance] || proc_pidpath(target, path, sizeof path) <= 0)
            return reply_with(message, nil, request_error_code(3, @"No process found"));
        return reply_with(message, nil, nil);
    }
    if ([name isEqualToString:@"infoPlistResultForInstance:forKeys:error:"]) {
        // -[RBConnectionClient infoPlistResultForInstance:forKeys:error:]
        // (RunningBoard 0x225a8): the values the process's bundle has for the
        // keys, none when it has none of them.
        id instance = argument(message, "RBSProcessInstance", 0, &error);
        NSArray* keys = instance ? argument(message, "NSArray", 1, &error) : nil;
        if (!instance || !keys) return reply_with(message, nil, error);
        if (!keys.count) return reply_with(message, nil, request_error_code(1, @"Invalid instance or keys"));
        const pid_t target = [[instance identifier] rbs_pid];
        if (!may_query_process(peer, target)) {
            rb_log([NSString stringWithFormat:@"pid %d: not entitled to the Info.plist of %d", pid, target]);
            return reply_with(message, nil, not_entitled());
        }
        id handle = handle_for_pid(target, NULL);
        id known = handle ? ((id (*)(id, SEL))objc_msgSend)(handle, sel_registerName("instance")) : nil;
        if (![known isEqual:instance]) return reply_with(message, nil, request_error_code(3, @"No process found"));
        NSString* path = g_executables[@(target)];
        NSString* bundle_path = path.stringByDeletingLastPathComponent;
        NSBundle* bundle = [bundle_path.pathExtension isEqualToString:@"app"] || [bundle_path.pathExtension isEqualToString:@"xpc"]
            ? [NSBundle bundleWithPath:bundle_path] : nil;
        if (!bundle) return reply_with(message, nil, request_error_code(3, @"No bundle found"));
        NSMutableDictionary* values = [NSMutableDictionary dictionary];
        for (id key in keys)
            if ([key isKindOfClass:NSString.class] && bundle.infoDictionary[key]) values[key] = bundle.infoDictionary[key];
        rb_log([NSString stringWithFormat:@"pid %d: Info.plist of %d has %lu of %@", pid, target,
                (unsigned long)values.count, [keys componentsJoinedByString:@", "]]);
        if (!values.count) return reply_with(message, nil, nil);
        id result = [rb_class("RBSProcessInfoPlistResult") new];
        ((void (*)(id, SEL, id))objc_msgSend)(result, sel_registerName("setValue:"), values);
        return reply_with(message, result, nil);
    }
    if ([name isEqualToString:@"subscribeToProcessDeath:error:"]) {
        // -[RBConnectionClient subscribeToProcessDeath:error:] (RunningBoard
        // 0x30df8) checks the client, then adds the identifier to the
        // client's set for an active target (0x208125ef8).
        id identifier = argument(message, "RBSProcessIdentifier", 0, &error);
        if (!identifier) return reply_with(message, nil, error);
        const pid_t target = [identifier rbs_pid];
        if (!may_query_process(peer, target)) {
            rb_log([NSString stringWithFormat:@"pid %d: not entitled to the death of %d", pid, target]);
            return reply_with(message, nil, not_entitled());
        }
        if (!handle_for_pid(target, NULL)) return reply_with(message, nil, request_error_code(3, @"No such process"));
        return reply_with(message, nil, watch_exit(target, peer));
    }
    if ([name isEqualToString:@"limitationsForInstance:error:"]) {
        // No time limit: the host never suspends a process.
        return reply_with(message, [rb_class("RBSProcessLimitations") new], nil);
    }
    if ([name isEqualToString:@"void_subscribeToProcessStateChangesWithConfiguration:error:"]) {
        // RunningBoard 0x13bd8: the process-state entitlement domain, or every
        // predicate of the configuration naming a process the client may
        // query (0x491c0), as for the name and Info.plist requests. A
        // permitted monitor receives no updates: process states here never
        // change while a process runs.
        id configuration = argument(message, "RBSProcessMonitorConfiguration", 0, &error);
        if (error) return reply_with(message, nil, error);
        NSArray* predicates = configuration ? ((NSArray* (*)(id, SEL))objc_msgSend)(configuration, sel_registerName("predicates")) : nil;
        BOOL allowed = may_query_process(peer, -1); // the entitlement alone
        if (!allowed) {
            allowed = YES;
            for (id predicate in predicates) {
                id identifier = ((id (*)(id, SEL))objc_msgSend)(predicate, sel_registerName("processIdentifier"));
                if (!identifier || !may_query_process(peer, [identifier rbs_pid])) { allowed = NO; break; }
            }
        }
        if (!allowed) {
            rb_log([NSString stringWithFormat:@"pid %d: not entitled to monitor %@", pid, predicates]);
            return reply_with(message, nil, not_entitled());
        }
        if (!configuration) return reply_with(message, nil, request_error_code(1, @"Invalid configuration"));
        return reply_with(message, nil, nil);
    }
    if ([name isEqualToString:@"async_unsubscribeFromProcessStateChangesWithIdentifier:"]) return reply_with(message, nil, nil);
    rb_log([NSString stringWithFormat:@"pid %d: %@ is not implemented", pid, name]);
    reply_with(message, nil, request_error([NSString stringWithFormat:@"IPA Workbench RunningBoard does not implement %@", name]));
}

void ipa_start_runningboard(dispatch_queue_t queue, NSString* foreground_bundle) {
    if (!dlopen("/System/Library/PrivateFrameworks/RunningBoardServices.framework/RunningBoardServices", RTLD_NOW)) {
        rb_log([NSString stringWithFormat:@"dlopen RunningBoardServices: %s", dlerror()]);
        exit(70);
    }
    g_foreground_bundle = foreground_bundle;
    g_service_queue = queue;
    g_handles = [NSMutableDictionary dictionary];
    g_executables = [NSMutableDictionary dictionary];
    g_assertions = [NSMutableDictionary dictionary];
    static xpc_connection_t listener;
    listener = xpc_connection_create_mach_service("com.apple.runningboard", queue, XPC_CONNECTION_MACH_SERVICE_LISTENER);
    xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
        if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) return;
        xpc_connection_t connection = xpc_retain(peer); // kept for the life of the client
        xpc_connection_set_target_queue(connection, queue);
        xpc_connection_set_event_handler(connection, ^(xpc_object_t event) {
            if (xpc_get_type(event) == XPC_TYPE_DICTIONARY) {
                @autoreleasepool { rb_handle(connection, event); }
            } else if (xpc_get_type(event) == XPC_TYPE_ERROR) {
                // The client went away: its handle and assertions end with it.
                const pid_t pid = xpc_connection_get_pid(connection);
                [g_handles removeObjectForKey:@(pid)];
                [g_executables removeObjectForKey:@(pid)];
                NSValue* subscriber = [NSValue valueWithPointer:connection];
                for (NSNumber* target in g_subscribers.allKeys) {
                    NSMutableSet* clients = g_subscribers[target];
                    [clients removeObject:subscriber];
                    if (clients.count) continue;
                    struct kevent change;
                    EV_SET(&change, target.intValue, EVFILT_PROC, EV_DELETE, 0, 0, NULL);
                    if (kevent(g_exit_queue, &change, 1, NULL, 0, NULL) < 0 && errno != ENOENT)
                        rb_log([NSString stringWithFormat:@"remove exit subscription failed (%d)", errno]);
                    [g_subscribers removeObjectForKey:target];
                }
                for (id identifier in g_assertions.allKeys)
                    if (((int (*)(id, SEL))objc_msgSend)(identifier, sel_registerName("clientPid")) == pid)
                        [g_assertions removeObjectForKey:identifier];
                // The subscriptions above hold raw pointers on this serial
                // queue. Drop our retain only after the final event.
                if (event == &_xpc_error_connection_invalid) xpc_release(connection);
            }
        });
        xpc_connection_resume(connection);
    });
    xpc_connection_resume(listener);
    rb_log(@"listening on com.apple.runningboard");
}
