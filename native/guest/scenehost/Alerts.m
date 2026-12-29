// The alerts of SpringBoard (com.apple.SBUserNotification): what a service of iOS asks the user with CFUserNotification, for
// example whether an App may delete a picture (assetsd). They come up as a dialog on the PC (alert.cpp).
//
// The message is a Mach header whose msgh_id holds the flags of the notification, four bytes, and a property list
// (21D61 _CFUserNotificationSendRequest 0x187f02b28). In the answer msgh_id is the response (CFUserNotificationReceiveResponse
// 0x187f03088). CFUserNotification.h and CF-1153.18 CFUserNotification.c have the flags and the keys.
#include "HostCall.h"
#include <stdio.h>

kern_return_t bootstrap_check_in(mach_port_t bootstrap, const char* name, mach_port_t* service); // servers/bootstrap.h
void* xpc_copy_entitlement_for_token(const char* name, audit_token_t* token);
bool xpc_bool_get_value(void* value);
void xpc_release(void* object);

enum { kAlternate = 1, kOther = 2, kCancelled = 3 };                          // responses; 0 is the default button
enum { kCancelFlag = 1 << 3, kUpdateFlag = 1 << 4, kNoDefaultButton = 1 << 5 }; // of a request

typedef struct {
    mach_msg_header_t head;
    uint32_t zero;
} Answer;

@interface IPANotification : NSObject
@property mach_port_t reply;
@property uint32_t number;
@property(copy) NSString* key;            // the client and its token
@property(copy) NSArray<NSNumber*>* buttons; // the response of each
@end
@implementation IPANotification
@end

static NSMutableArray<IPANotification*>* open_; // on the queue of the service
static mach_port_t answered;
static dispatch_queue_t queue_;

static void respond(mach_port_t reply, uint32_t response) {
    Answer answer = {{MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0), sizeof answer, reply, MACH_PORT_NULL, 0, (mach_msg_id_t)response}, 0};
    if (reply && mach_msg(&answer.head, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof answer, 0, MACH_PORT_NULL, 1000, MACH_PORT_NULL) != KERN_SUCCESS)
        mach_msg_destroy(&answer.head);
}

static void user_answered(void) {
    for (IPANotification* each in open_.copy) {
        const uint64_t button = ipa_host(IPAAlertAnswer, each.number, 0, 0);
        if (button == IPAAlertOpen) continue;
        respond(each.reply, button < each.buttons.count ? each.buttons[button].unsignedIntValue : kCancelled);
        [open_ removeObject:each];
    }
}

static NSString* text(id value) {
    if ([value isKindOfClass:NSArray.class]) value = [value firstObject];
    return [value isKindOfClass:NSString.class] ? value : nil;
}

static BOOL entitled(audit_token_t token) {
    void* value = xpc_copy_entitlement_for_token("com.apple.springboard.CFUserNotification", &token);
    const BOOL yes = value && xpc_bool_get_value(value);
    if (value) xpc_release(value);
    return yes;
}

static void received(mach_msg_header_t* head, audit_token_t token) {
    const mach_port_t reply = head->msgh_remote_port;
    const int pid = (int)token.val[5]; // audit_token_to_pid
    const uint32_t flags = (uint32_t)head->msgh_id;
    NSData* data = head->msgh_size > sizeof(Answer) ? [NSData dataWithBytes:(uint8_t*)head + sizeof(Answer) length:head->msgh_size - sizeof(Answer)] : nil;
    // Up to three bytes of 0 follow the text of the list.
    NSUInteger length = data.length;
    while (length && !((const uint8_t*)data.bytes)[length - 1]) --length;
    NSDictionary* asked = data ? [NSPropertyListSerialization propertyListWithData:[data subdataWithRange:NSMakeRange(0, length)] options:0 format:NULL error:NULL] : nil;
    if (![asked isKindOfClass:NSDictionary.class] || !entitled(token)) {
        fprintf(stderr, "[alert] refused a notification of pid %d\n", pid);
        head->msgh_remote_port = MACH_PORT_NULL; // `reply`, for the answer
        mach_msg_destroy(head);                  // whatever else it carries
        respond(reply, kCancelled);
        return;
    }
    NSString* key = [NSString stringWithFormat:@"%d %@", pid, asked[@"Token"]];
    if (flags & (kCancelFlag | kUpdateFlag)) {
        for (IPANotification* each in open_.copy) {
            if (![each.key isEqual:key]) continue;
            if (flags & kUpdateFlag) {
                fprintf(stderr, "[alert] an open notification keeps its text: updates are not supported\n");
                continue;
            }
            ipa_host(IPAAlertAnswer, each.number, 1, 0);
            respond(each.reply, kCancelled);
            [open_ removeObject:each];
        }
        respond(reply, kCancelled);
        return;
    }
    NSMutableArray<NSString*>* parts = [NSMutableArray arrayWithObjects:text(asked[@"AlertHeader"]) ?: @"", text(asked[@"AlertMessage"]) ?: @"", nil];
    NSMutableArray<NSNumber*>* buttons = [NSMutableArray array];
    const struct { __unsafe_unretained NSString* key; uint32_t response; } kinds[] = {
        {@"DefaultButtonTitle", 0}, {@"AlternateButtonTitle", kAlternate}, {@"OtherButtonTitle", kOther}};
    for (unsigned i = 0; i < 3; ++i) {
        NSString* title = text(asked[kinds[i].key]);
        if (!title && !i && !(flags & kNoDefaultButton)) title = @"OK";
        if (!title) continue;
        [parts addObject:title];
        [buttons addObject:@(kinds[i].response)];
    }
    if (asked[@"TextFieldTitles"] || !buttons.count) {
        fprintf(stderr, "[alert] unsupported, answered as cancelled: %s\n", [asked.allKeys componentsJoinedByString:@" "].UTF8String);
        respond(reply, kCancelled);
        return;
    }
    NSMutableData* all = [NSMutableData data];
    for (NSString* part in parts) {
        [all appendData:[[part stringByReplacingOccurrencesOfString:@"\0" withString:@""] dataUsingEncoding:NSUTF8StringEncoding]];
        [all appendBytes:"" length:1];
    }
    const IPAAlert alert = {(uintptr_t)all.bytes, (uint32_t)all.length, 0};
    IPANotification* notification = [IPANotification new];
    notification.reply = reply;
    notification.key = key;
    notification.buttons = buttons;
    notification.number = (uint32_t)ipa_host(IPAAlertShow, (uintptr_t)&alert, sizeof alert, answered);
    [open_ addObject:notification];
    // CFUserNotificationCreate: after its timeout the notification goes away, which is the answer of a cancelled one.
    const double timeout = [asked[@"Timeout"] isKindOfClass:NSNumber.class] ? [asked[@"Timeout"] doubleValue] : 0;
    if (timeout > 0) dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(MIN(timeout, 1e6) * NSEC_PER_SEC)), queue_, ^{
        if (![open_ containsObject:notification]) return;
        ipa_host(IPAAlertAnswer, notification.number, 1, 0);
        respond(notification.reply, kCancelled);
        [open_ removeObject:notification];
    });
    user_answered(); // perhaps at once
}

void ipa_start_alerts(void) {
    static dispatch_source_t source;
    mach_port_t service = MACH_PORT_NULL;
    if (bootstrap_check_in(bootstrap_port, "com.apple.SBUserNotification", &service) != KERN_SUCCESS) {
        fprintf(stderr, "[alert] the service is not declared\n");
        return;
    }
    queue_ = dispatch_queue_create("alerts", DISPATCH_QUEUE_SERIAL);
    open_ = [NSMutableArray new];
    answered = ipa_host_port(queue_, ^{ user_answered(); });
    source = dispatch_source_create(DISPATCH_SOURCE_TYPE_MACH_RECV, service, 0, queue_);
    dispatch_source_set_event_handler(source, ^{
        const mach_msg_size_t room = 1 << 20;
        mach_msg_header_t* head = calloc(1, room);
        const mach_msg_option_t options = MACH_RCV_MSG | MACH_RCV_TIMEOUT | MACH_RCV_TRAILER_TYPE(MACH_MSG_TRAILER_FORMAT_0) |
            MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_AUDIT);
        while (mach_msg(head, options, 0, room, service, 0, MACH_PORT_NULL) == KERN_SUCCESS) {
            const mach_msg_audit_trailer_t* trailer = (const void*)((uint8_t*)head + ((head->msgh_size + 3) & ~3u));
            received(head, trailer->msgh_audit);
        }
        free(head);
    });
    dispatch_resume(source);
}
