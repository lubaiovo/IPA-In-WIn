#pragma once
#import <Foundation/Foundation.h>

// Services of iOS that are provided inside the process that asks for them (LocalService.m). The connection is not
// resumed yet when `accept` gets it: it sets what the service exports.
NS_ASSUME_NONNULL_BEGIN
@class NSXPCConnection;
typedef void (^IPAAcceptConnection)(NSXPCConnection *connection);
FOUNDATION_EXTERN void ipa_provide_local_service(NSString *name, IPAAcceptConnection accept);
// The client's end, for a client that does more to its connection than libxpc allows without a Mach name.
FOUNDATION_EXTERN NSXPCConnection *ipa_connect_local_service(NSString *name);
NS_ASSUME_NONNULL_END
