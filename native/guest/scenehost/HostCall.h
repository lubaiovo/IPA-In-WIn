#pragma once
#import <Foundation/Foundation.h>
#include <mach/mach.h>
#include "../shim/photo_bridge.h"

// A call to the runner (bridge.cpp).
static inline uint64_t ipa_host(uint64_t call, uint64_t a0, uint64_t a1, uint64_t a2) {
    register uint64_t x0 __asm__("x0") = a0;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    register uint64_t x16 __asm__("x16") = call;
    __asm__ volatile("svc #0x1338" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x16) : "memory");
    return x0;
}

// A port for the messages of the runner. They carry nothing: `woken` asks for the news.
static inline mach_port_t ipa_host_port(dispatch_queue_t queue, void (^woken)(void)) {
    static NSMutableArray* sources;
    mach_port_t port = MACH_PORT_NULL;
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port) != KERN_SUCCESS) return MACH_PORT_NULL;
    dispatch_source_t source = dispatch_source_create(DISPATCH_SOURCE_TYPE_MACH_RECV, port, 0, queue);
    dispatch_source_set_event_handler(source, ^{
        struct { mach_msg_header_t head; uint8_t rest[256]; } message;
        while (mach_msg(&message.head, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof message, port, 0, MACH_PORT_NULL) == KERN_SUCCESS) {}
        woken();
    });
    dispatch_resume(source);
    if (!sources) sources = [NSMutableArray new];
    [sources addObject:source];
    return port;
}
