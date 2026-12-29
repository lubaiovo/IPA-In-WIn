// Services that iOS runs in a daemon, for daemons that do not run here.
//
// A client opens such a service by its Mach name. launchd does not know the name here, so the connection is invalid from
// the start and every call ends with NSCocoaErrorDomain 4099. For the names in the table below the client is connected
// to a listener in its own process instead. Apple's client code, the interface and the messages stay as they are; only
// the other end is ours. A name costs nothing until somebody asks for it.
#import <Foundation/Foundation.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <os/lock.h>

#include "local_service.h"

extern uint64_t ipa_bridge(uint64_t, uint64_t, uint64_t, uint64_t);

@interface IPALocalService : NSObject <NSXPCListenerDelegate>
@property(nonatomic, copy) IPAAcceptConnection accept;
@property(nonatomic) NSXPCListener *listener;
@end

@implementation IPALocalService
- (BOOL)listener:(NSXPCListener *)listener shouldAcceptNewConnection:(NSXPCConnection *)connection {
    self.accept(connection);
    [connection resume];
    return YES;
}
@end

static os_unfair_lock lock = OS_UNFAIR_LOCK_INIT;
static NSMutableDictionary<NSString *, IPALocalService *> *services;

static NSXPCListenerEndpoint *endpoint(NSString *name) {
    os_unfair_lock_lock(&lock);
    IPALocalService *service = name ? services[name] : nil;
    if (service && !service.listener) {
        service.listener = [NSXPCListener anonymousListener];
        service.listener.delegate = service;
        [service.listener resume];
    }
    NSXPCListenerEndpoint *result = service.listener.endpoint;
    os_unfair_lock_unlock(&lock);
    return result;
}

// Both are init methods: they take over the reference to the receiver and return one.
typedef __attribute__((ns_returns_retained)) id (*InitWithName)(__attribute__((ns_consumed)) id, SEL, NSString *, NSUInteger);
typedef __attribute__((ns_returns_retained)) id (*InitWithEndpoint)(__attribute__((ns_consumed)) id, SEL, NSXPCListenerEndpoint *);
static InitWithName initWithName;

__attribute__((ns_returns_retained)) static id connect(__attribute__((ns_consumed)) id connection, SEL command, NSString *name, NSUInteger options) {
    NSXPCListenerEndpoint *local = endpoint(name);
    if (!local) return initWithName(connection, command, name, options);
    return ((InitWithEndpoint)objc_msgSend)(connection, @selector(initWithListenerEndpoint:), local);
}

NSXPCConnection *ipa_connect_local_service(NSString *name) { return [[NSXPCConnection alloc] initWithListenerEndpoint:endpoint(name)]; }

void ipa_provide_local_service(NSString *name, IPAAcceptConnection accept) {
    IPALocalService *service = [IPALocalService new];
    service.accept = accept;
    os_unfair_lock_lock(&lock);
    const bool first = !services;
    if (first) services = [NSMutableDictionary new];
    services[name] = service;
    os_unfair_lock_unlock(&lock);
    if (!first) return;
    Method method = class_getInstanceMethod(NSXPCConnection.class, sel_registerName("initWithMachServiceName:options:"));
    if (!method) {
        ipa_bridge(2, (uintptr_t)"-[NSXPCConnection initWithMachServiceName:options:]", 0, 0);
        return;
    }
    initWithName = (InitWithName)method_getImplementation(method);
    method_setImplementation(method, (IMP)connect);
}
