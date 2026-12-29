// The service of usernotificationsd for an App whose user does not allow notifications.
//
// Nothing here could show a banner, a badge or a sound of an App in the background, so the answer is the one of Privacy.m: the
// user does not allow it. Without the service every call of UNUserNotificationCenter ended with NSCocoaErrorDomain 4099, also
// for Apps that only plan reminders and never look at the permission.
//
// What 21D61 UserNotificationsServer does for such an App, UNSUserNotificationServerConnectionListener:
// - requestAuthorizationWithOptions: hands over hasEnabledSettings, NO, and no error (0x203fbafe0).
// - addNotificationRequest: does not look at the permission of a request with a trigger (0x203ff53bc). It is saved, listed as
//   pending until its time has come, and then not presented. A request without a trigger is saved without an error too.
// - setBadgeCount: and setNotificationCategories: only save (0x203ffdc54, 0x203ff4c38).
//
// The answers last as long as the process. After the next start the App may ask again, and has to plan its reminders again.
#import <Foundation/Foundation.h>
#import <UserNotifications/UserNotifications.h> // the types only: the framework comes with UIKit
#import <objc/runtime.h>

#include "local_service.h"

@interface NSObject (IPANotifications)
+ (NSXPCInterface *)serverInterface;
+ (UNNotificationSettings *)emptySettings;
@end

@interface IPAPendingNotification : NSObject
@property(nonatomic) UNNotificationRequest *request;
@property(nonatomic) NSDate *end; // when it would have been presented for the last time; nil for never
@end
@implementation IPAPendingNotification
@end

@interface IPANotificationService : NSObject // UNUserNotificationServerProtocol; called on the queue of one connection
@end

@implementation IPANotificationService {
    BOOL _asked;
    NSNumber *_badge;
    NSSet *_categories, *_topics;
    NSMutableArray<IPAPendingNotification *> *_pending;
}

- (UNNotificationSettings *)settings {
    UNNotificationSettings *settings = [[objc_lookUpClass("UNNotificationSettings") emptySettings] mutableCopy]; // UNMutableNotificationSettings
    if (!_asked) return settings; // not determined
    [settings setValue:@(UNAuthorizationStatusDenied) forKey:@"authorizationStatus"];
    for (NSString *each in @[ @"alertSetting", @"soundSetting", @"badgeSetting", @"notificationCenterSetting", @"lockScreenSetting" ])
        [settings setValue:@(UNNotificationSettingDisabled) forKey:each];
    return settings;
}

- (void)requestAuthorizationWithOptions:(NSUInteger)options forBundleIdentifier:(NSString *)app completionHandler:(void (^)(BOOL, NSError *))reply {
    _asked = YES;
    reply(NO, nil);
}
- (void)requestRemoveAuthorizationForBundleIdentifier:(NSString *)app completionHandler:(void (^)(BOOL, NSError *))reply { reply(YES, nil); }
- (void)getNotificationSettingsForBundleIdentifier:(NSString *)app withCompletionHandler:(void (^)(UNNotificationSettings *))reply { reply([self settings]); }
- (void)getNotificationSettingsForTopicsWithBundleIdentifier:(NSString *)app withCompletionHandler:(void (^)(NSDictionary *))reply { reply(@{}); }

// Requests
- (void)drop:(BOOL (^)(IPAPendingNotification *))which {
    [_pending filterUsingPredicate:[NSPredicate predicateWithBlock:^BOOL(IPAPendingNotification *each, NSDictionary *bindings) { return !which(each); }]];
}
- (void)plan:(UNNotificationRequest *)request {
    [self drop:^(IPAPendingNotification *each) { return [each.request.identifier isEqual:request.identifier]; }];
    UNNotificationTrigger *trigger = request.trigger;
    if (!trigger || [trigger isKindOfClass:objc_lookUpClass("UNPushNotificationTrigger")]) return; // its time is now
    IPAPendingNotification *pending = [IPAPendingNotification new];
    pending.request = request;
    if (!trigger.repeats && [trigger respondsToSelector:@selector(nextTriggerDate)]) // not of a place
        pending.end = [(UNCalendarNotificationTrigger *)trigger nextTriggerDate] ?: NSDate.distantPast;
    if (!_pending) _pending = [NSMutableArray new];
    [_pending addObject:pending];
}
- (void)addNotificationRequest:(UNNotificationRequest *)request forBundleIdentifier:(NSString *)app withCompletionHandler:(void (^)(NSError *))reply {
    [self plan:request];
    reply(nil);
}
- (void)setNotificationRequests:(NSArray<UNNotificationRequest *> *)requests forBundleIdentifier:(NSString *)app {
    [_pending removeAllObjects];
    for (UNNotificationRequest *each in requests) [self plan:each];
}
- (void)setNotificationRequests:(NSArray *)requests forBundleIdentifier:(NSString *)app completionHandler:(void (^)(NSError *))reply {
    [self setNotificationRequests:requests forBundleIdentifier:app];
    reply(nil);
}
- (void)replaceContentForRequestWithIdentifier:(NSString *)identifier bundleIdentifier:(NSString *)app replacementContent:(UNNotificationContent *)content
                             completionHandler:(void (^)(NSError *))reply { // of a delivered notification, and there is none
    reply([NSError errorWithDomain:@"UNErrorDomain" code:UNErrorCodeNotificationsNotAllowed userInfo:nil]);
}
- (void)getPendingNotificationRequestsForBundleIdentifier:(NSString *)app withCompletionHandler:(void (^)(NSArray *))reply {
    NSDate *now = [NSDate date];
    [self drop:^(IPAPendingNotification *each) { return (BOOL)(each.end && [each.end compare:now] != NSOrderedDescending); }];
    reply([_pending valueForKey:@"request"] ?: @[]);
}
- (void)removePendingNotificationRequestsWithIdentifiers:(NSArray *)identifiers forBundleIdentifier:(NSString *)app completionHandler:(void (^)(BOOL, NSError *))reply {
    [self drop:^(IPAPendingNotification *each) { return [identifiers containsObject:each.request.identifier]; }];
    reply(YES, nil);
}
- (void)removeSimilarNotificationRequests:(NSArray<UNNotificationRequest *> *)requests forBundleIdentifier:(NSString *)app completionHandler:(void (^)(BOOL, NSError *))reply {
    [self removePendingNotificationRequestsWithIdentifiers:[requests valueForKey:@"identifier"] forBundleIdentifier:app completionHandler:reply];
}
- (void)removeAllPendingNotificationRequestsForBundleIdentifier:(NSString *)app completionHandler:(void (^)(BOOL, NSError *))reply {
    [_pending removeAllObjects];
    reply(YES, nil);
}

// Nothing was delivered.
- (void)getDeliveredNotificationsForBundleIdentifier:(NSString *)app withCompletionHandler:(void (^)(NSArray *))reply { reply(@[]); }
- (void)removeDeliveredNotificationsWithIdentifiers:(NSArray *)identifiers forBundleIdentifier:(NSString *)app completionHandler:(void (^)(BOOL, NSError *))reply { reply(YES, nil); }
- (void)removeAllDeliveredNotificationsForBundleIdentifier:(NSString *)app completionHandler:(void (^)(BOOL, NSError *))reply { reply(YES, nil); }

// What the App says about itself
- (void)setNotificationCategories:(NSSet *)categories forBundleIdentifier:(NSString *)app { _categories = categories; }
- (void)getNotificationCategoriesForBundleIdentifier:(NSString *)app withCompletionHandler:(void (^)(NSSet *))reply { reply(_categories ?: [NSSet set]); }
- (void)setNotificationTopics:(NSSet *)topics forBundleIdentifier:(NSString *)app withCompletionHandler:(void (^)(NSError *))reply {
    _topics = topics;
    reply(nil);
}
- (void)getNotificationTopicsForBundleIdentifier:(NSString *)app withCompletionHandler:(void (^)(NSSet *))reply { reply(_topics ?: [NSSet set]); }
- (void)setBadgeCount:(NSNumber *)count forBundleIdentifier:(NSString *)app withCompletionHandler:(void (^)(NSError *))reply {
    _badge = count;
    reply(nil);
}
- (void)setBadgeNumber:(NSNumber *)number forBundleIdentifier:(NSString *)app withCompletionHandler:(void (^)(NSError *))reply {
    [self setBadgeCount:number forBundleIdentifier:app withCompletionHandler:reply];
}
- (void)setBadgeString:(NSString *)text forBundleIdentifier:(NSString *)app withCompletionHandler:(void (^)(NSError *))reply {
    [self setBadgeCount:nil forBundleIdentifier:app withCompletionHandler:reply];
}
- (void)getBadgeNumberForBundleIdentifier:(NSString *)app withCompletionHandler:(void (^)(NSNumber *))reply { reply(_badge); }

- (void)setObservingUserNotifications:(BOOL)observing forBundleIdentifier:(NSString *)app {}
- (void)setConnectionDetails:(id)details {}
- (void)getClearedInfoForDataProviderMigrationWithBundleIdentifier:(NSString *)app withCompletionHandler:(void (^)(id))reply { reply(nil); }
- (void)isAccessToNotificationCenterAllowedForServiceExtensionWithIdentifier:(NSString *)identifier completionHandler:(void (^)(BOOL, NSError *))reply { reply(NO, nil); }
@end

void ipa_install_notifications(void) {
    static IPANotificationService *service; // what it knows outlives a connection
    service = [IPANotificationService new];
    ipa_provide_local_service(@"com.apple.usernotifications.listener", ^(NSXPCConnection *connection) { // UNUserNotificationDaemonServiceName
        connection.exportedInterface = [objc_lookUpClass("UNUserNotificationService") serverInterface];
        connection.exportedObject = service;
    });
}
