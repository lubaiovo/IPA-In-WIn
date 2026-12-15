// com.apple.SystemConfiguration.NetworkInformation: the network information
// half of configd (IPMonitor), which libsystem_configuration's nwi_state_copy
// asks for the interfaces that carry a default route. AssistantServices'
// AFNetworkAvailability, among others, decides from it whether the device is
// online. The service is a listener in this process, under a name that the
// host declares; the state itself is built by the host from its interfaces
// and routes (network_information_state in network_interfaces.cpp).
// Requests, as 21D61 libsystem_configuration sends them: a dictionary with
// "request_op" 0x20001 (copy; the reply carries the state as the data
// "configuration") or 0x20002 (acknowledge "generation"; no reply).
#import <Foundation/Foundation.h>
#include <dispatch/dispatch.h>

#include "service_bridge.h"

extern uint64_t ipa_bridge(uint64_t op, uint64_t a0, uint64_t a1, uint64_t a2);

// The iOS SDK has no xpc headers.
typedef NSObject *Object;
typedef void (^Handler)(Object);
extern Object xpc_connection_create_mach_service(const char *name, dispatch_queue_t queue, uint64_t flags) NS_RETURNS_RETAINED;
extern void xpc_connection_set_event_handler(Object connection, Handler handler);
extern void xpc_connection_set_target_queue(Object connection, dispatch_queue_t queue);
extern void xpc_connection_resume(Object connection);
extern void xpc_connection_send_message(Object connection, Object message);
extern const void *xpc_get_type(Object object);
extern Object xpc_dictionary_create_reply(Object message) NS_RETURNS_RETAINED;
extern int64_t xpc_dictionary_get_int64(Object dictionary, const char *key);
extern void xpc_dictionary_set_data(Object dictionary, const char *key, const void *bytes, size_t size);
extern const char _xpc_type_dictionary, _xpc_type_connection;

enum { kCopyState = 0x20001, kAcknowledge = 0x20002 };

static void unsupported(const char *what) {
    ipa_bridge(2, (uintptr_t)[@"com.apple.SystemConfiguration.NetworkInformation " stringByAppendingString:@(what)].UTF8String, 0, 0);
}

static NSData *current_state(void) {
    NSMutableData *state = [NSMutableData dataWithLength:4096];
    for (;;) {
        const uint64_t size = ipa_bridge(IPANetworkInformation, (uintptr_t)state.mutableBytes, state.length, 0);
        if (size <= state.length) {
            state.length = size;
            return state;
        }
        state.length = size;
    }
}

static void accept_peer(Object peer, dispatch_queue_t queue) {
    Object __weak weak = peer;
    xpc_connection_set_target_queue(peer, queue);
    xpc_connection_set_event_handler(peer, ^(Object message) {
        Object strong = weak;
        if (xpc_get_type(message) != &_xpc_type_dictionary || !strong) return;  // the client went away
        const int64_t op = xpc_dictionary_get_int64(message, "request_op");
        if (op == kAcknowledge) return;
        if (op != kCopyState) {
            unsupported([NSString stringWithFormat:@"request_op %#llx", (unsigned long long)op].UTF8String);
            return;
        }
        Object reply = xpc_dictionary_create_reply(message);
        if (!reply) return;
        NSData *state = current_state();
        xpc_dictionary_set_data(reply, "configuration", state.bytes, state.length);
        xpc_connection_send_message(strong, reply);
    });
    xpc_connection_resume(peer);
}

void ipa_install_network_information(void) {
    static Object listener;
    static const char name[] = "com.apple.SystemConfiguration.NetworkInformation";
    if (listener || !ipa_bridge(IPAServiceDeclare, (uintptr_t)name, 0, 0)) return; // no network: the service does not exist
    dispatch_queue_t queue = dispatch_queue_create(name, DISPATCH_QUEUE_SERIAL);
    listener = xpc_connection_create_mach_service(name, queue, 1); // XPC_CONNECTION_MACH_SERVICE_LISTENER
    xpc_connection_set_event_handler(listener, ^(Object peer) {
        if (xpc_get_type(peer) == &_xpc_type_connection) accept_peer(peer, queue);
    });
    xpc_connection_resume(listener);
}
