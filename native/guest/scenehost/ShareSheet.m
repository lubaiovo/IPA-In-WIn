// The share sheet service of sharingd (com.apple.sharing.sharesheet): what a UIActivityViewController offers.
//
// The sheet of an App only knows its own activities. It sends them to sharingd, which adds the extensions of other Apps,
// AirDrop and people, puts everything into the order the user chose and answers with lists of proxies; without an answer
// the sheet stays empty (21D61 ShareSheet -[SHSheetServiceManager _sendConfiguration:] 0x1a3c75250). A tap goes the same
// way: to sharingd with the identifier of the proxy, and back as an order to the App to perform its own activity
// (sharingd -[SDShareSheetSlotManager activityViewControllerWithSessionID:selectedActivityWithIdentifier:] 0x10015e358).
//
// Here no other App is installed and there are no AirDrop, contacts or shortcuts, so the activities of the App itself are
// all there is: copying, saving to the photo library, printing, and those it brings along.
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <stdlib.h>

static NSString* const kShareService = @"com.apple.sharing.sharesheet";
typedef NS_ENUM(NSInteger, Kind) { kActions = 0, kShares = 1 }; // UIActivityCategory

@interface NSObject (IPAShareSheet)
// SFShareSheetSlotManager, the side of the App
- (NSXPCInterface*)exportedInterface;
- (NSXPCInterface*)remoteObjectInterface;
- (void)dataSourceUpdatedWithSessionConfiguration:(id)configuration;
- (void)performActivityInHostWithUUID:(NSUUID*)activity;
- (void)performUserDefaultsWithFavoritesProxies:(NSArray*)favorites suggestionProxies:(NSArray*)others
                                   orderedUUIDs:(NSArray*)order activityCategory:(Kind)category;
// SHSheetRemoteConnectionContext
- (id)initWithDictionary:(NSDictionary*)dictionary;
- (NSString*)sessionIdentifier;
// UISUIActivityViewControllerConfiguration and SUIHostActivityProxy, one of its activities on this side
- (NSString*)sessionID;
- (NSArray*)hostActivityConfigurations;
+ (NSArray*)activitiesForConfigurations:(NSArray*)configurations;
+ (Kind)activityCategory;
- (NSUUID*)activityUUID;
- (NSString*)activityType;
- (BOOL)_isDisabled;
- (NSString*)_activityFooterText;
// _UIHostActivityProxy, _UIUserDefaultsActivityProxy, UISDShareSheetSessionConfiguration
- (id)initWithActivity:(id)activity;
- (id)initWithIdentifier:(NSUUID*)activity;
- (void)setIsDisabled:(BOOL)disabled;
- (void)setIsFavorite:(BOOL)favorite;
- (void)setActivityFooter:(NSString*)text;
- (void)setCanEdit:(BOOL)can;
- (void)setCanMove:(BOOL)can;
- (void)setShareProxies:(NSArray*)proxies;
- (void)setActionProxies:(NSArray*)proxies;
- (void)setPeopleProxies:(NSArray*)proxies;
- (void)setRestrictedActivityTypes:(NSArray*)types;
- (void)setNearbyCountBadge:(NSNumber*)count;
- (void)setReloadData:(BOOL)reload;
// _UIActivityUserDefaults
- (id)initWithUnderlyingUserDefaults:(NSUserDefaults*)defaults activityDefaultsKey:(NSString*)key;
- (NSArray*)activitiesOrderedByUserActivityOrderForActivities:(NSArray*)activities;
- (NSArray*)activityIdentifiersInUserOrder;
- (void)updateUserActivityOrderWithOrderedPartialActivities:(NSArray*)activities;
- (void)removeActivityTypeFromDefaults:(NSString*)type;
@end

static void missing(NSString* what) { fprintf(stderr, "[scenehost] unimplemented: share sheet: %s\n", what.UTF8String); }

// What the App offers although it could not be done: AirDrop needs its daemon, the reading list belongs to Safari (the
// activity reports success without looking, ShareSheet 0x1a3c85100) and the pictures of contacts to the Contacts App.
static BOOL possible(id activity) {
    return ![@[ @"com.apple.UIKit.activity.AirDrop", @"com.apple.UIKit.activity.AddToReadingList",
                @"com.apple.UIKit.activity.AssignToContact" ] containsObject:[activity activityType]];
}

// The order and the favorites the user chose under "Edit Actions".
static id user_order(Kind category) {
    return [[objc_getClass("_UIActivityUserDefaults") alloc] initWithUnderlyingUserDefaults:NSUserDefaults.standardUserDefaults
        activityDefaultsKey:category == kShares ? @"UIActivityCategoryShare" : @"UIActivityCategoryAction"];
}

// One connection of an App; it may have several sheets, each with its session.
@interface IPAShareSheet : NSObject
@property(nonatomic, weak) NSXPCConnection* connection;
@property(nonatomic, strong) NSMutableDictionary<NSString*, NSArray*>* sessions; // the activities of each sheet
@end

@implementation IPAShareSheet
- (void)establishConnectionWithCompletionHandler:(void (^)(void))reply { reply(); }

- (void)connectToDaemonWithContext:(NSDictionary*)dictionary completionHandler:(void (^)(void))reply {
    NSString* session = [[[objc_getClass("SHSheetRemoteConnectionContext") alloc] initWithDictionary:dictionary] sessionIdentifier];
    if (session) self.sessions[session] = @[];
    else missing(@"a session without a name");
    reply();
}

- (NSArray*)activitiesOf:(NSString*)session category:(Kind)category {
    NSIndexSet* those = [self.sessions[session] indexesOfObjectsPassingTest:^BOOL(id each, NSUInteger index, BOOL* stop) {
        return [[each class] activityCategory] == category && possible(each);
    }];
    return those.count ? [user_order(category) activitiesOrderedByUserActivityOrderForActivities:[self.sessions[session] objectsAtIndexes:those]] : @[];
}

// -[SDShareSheetSlotManager _createActionProxiesFromActivities:withTintColor:session:] 0x10015c1dc. A proxy without a text
// and without a picture in the render server makes the App use the title and the image of its activity (ShareSheet
// -[UIActivityContentViewController _configureActionCell:itemIdentifier:] 0x1a3c42140).
- (NSArray*)proxiesOf:(NSString*)session category:(Kind)category {
    NSMutableArray* proxies = [NSMutableArray array];
    NSArray* favorites = category == kActions ? [user_order(category) activityIdentifiersInUserOrder] : nil;
    for (id each in [self activitiesOf:session category:category]) {
        id proxy = [[objc_getClass("_UIHostActivityProxy") alloc] initWithActivity:each];
        [proxy setIsDisabled:[each _isDisabled]];
        [proxy setIsFavorite:[favorites containsObject:[each activityType]]];
        NSString* footer = [each _activityFooterText];
        if (footer) [proxy setActivityFooter:footer];
        [proxies addObject:proxy];
    }
    return proxies;
}

// -[SDShareSheetSlotManager configurationForDataSourceUpdateWithSession:] 0x100156244
- (id)answerFor:(NSString*)session {
    id answer = [objc_getClass("UISDShareSheetSessionConfiguration") new];
    [answer setPeopleProxies:@[]];
    [answer setShareProxies:[self proxiesOf:session category:kShares]];
    [answer setActionProxies:[self proxiesOf:session category:kActions]];
    [answer setNearbyCountBadge:@0];
    [answer setRestrictedActivityTypes:@[]];
    return answer;
}

- (void)sendConfiguration:(id)configuration completion:(void (^)(id))reply {
    NSString* session = [configuration sessionID];
    if (session) self.sessions[session] = [objc_getClass("SUIHostActivityProxy") activitiesForConfigurations:[configuration hostActivityConfigurations]] ?: @[];
    id answer = [self answerFor:session];
    [answer setReloadData:YES];
    reply(answer);
}

- (void)requestConfigurationWithSessionID:(NSString*)session completion:(void (^)(id))reply { reply([self answerFor:session]); }

- (id)activity:(NSUUID*)identifier session:(NSString*)session {
    for (id each in self.sessions[session])
        if ([[each activityUUID] isEqual:identifier]) return each;
    missing([NSString stringWithFormat:@"activity %@ was not offered", identifier]);
    return nil;
}

- (void)activityViewControllerWithSessionID:(NSString*)session selectedActivityWithIdentifier:(NSUUID*)identifier {
    if ([self activity:identifier session:session]) [[self.connection remoteObjectProxy] performActivityInHostWithUUID:identifier];
}
- (void)activityViewControllerWithSessionID:(NSString*)session selectedActionWithIdentifier:(NSUUID*)identifier {
    [self activityViewControllerWithSessionID:session selectedActivityWithIdentifier:identifier];
}
- (void)activityViewControllerWithSessionID:(NSString*)session selectedDefaultActivityWithIdentifier:(NSUUID*)identifier
                           activityCategory:(Kind)category {
    [self activityViewControllerWithSessionID:session selectedActivityWithIdentifier:identifier];
}

// "Edit Actions": the App shows the list, -[SDShareSheetSlotManager _instructHostToPerformUserDefaultsActivityForCategory:session:]
// 0x100162614. Only an extension can be switched off (-[_UIActivityUserDefaults canHideActivity:] 0x1a3ca7a50).
- (void)activityViewControllerPerformEditActionsWithSessionID:(NSString*)session {
    NSArray *actions = [self activitiesOf:session category:kActions], *chosen = [user_order(kActions) activityIdentifiersInUserOrder];
    NSMutableArray *favorites = [NSMutableArray array], *others = [NSMutableArray array], *order = [NSMutableArray array];
    for (id each in actions) {
        id proxy = [[objc_getClass("_UIUserDefaultsActivityProxy") alloc] initWithIdentifier:[each activityUUID]];
        [proxy setIsDisabled:[each _isDisabled]];
        [proxy setCanEdit:YES];
        [proxy setCanMove:YES];
        [[chosen containsObject:[each activityType]] ? favorites : others addObject:proxy];
    }
    for (id each in self.sessions[session])
        if ([[each class] activityCategory] == kActions) [order addObject:[each activityUUID]];
    [[self.connection remoteObjectProxy] performUserDefaultsWithFavoritesProxies:favorites suggestionProxies:others
                                                                    orderedUUIDs:order activityCategory:kActions];
}

- (void)changed:(NSString*)session { [[self.connection remoteObjectProxy] dataSourceUpdatedWithSessionConfiguration:[self answerFor:session]]; }

- (NSArray*)favoritesOf:(NSString*)session category:(Kind)category {
    NSArray* chosen = [user_order(category) activityIdentifiersInUserOrder];
    return [[self activitiesOf:session category:category] filteredArrayUsingPredicate:
        [NSPredicate predicateWithBlock:^BOOL(id each, NSDictionary* bindings) { return [chosen containsObject:[each activityType]]; }]];
}

// 0x1001607a4: a favorite is removed, any other activity becomes the last one.
- (void)activityViewControllerWithSessionID:(NSString*)session favoritedActivity:(BOOL)favorite withIdentifier:(NSUUID*)identifier
                           activityCategory:(Kind)category {
    id activity = [self activity:identifier session:session], order = user_order(category);
    if (!activity) return;
    NSArray* favorites = [self favoritesOf:session category:category];
    if ([favorites containsObject:activity]) [order removeActivityTypeFromDefaults:[activity activityType]];
    else [order updateUserActivityOrderWithOrderedPartialActivities:[favorites arrayByAddingObject:activity]];
    [self changed:session];
}

- (void)activityViewControllerWithSessionID:(NSString*)session updatedFavoritesProxies:(NSArray*)proxies activityCategory:(Kind)category {
    NSMutableArray* favorites = [NSMutableArray array];
    for (id proxy in proxies) {
        id activity = [self activity:(NSUUID*)[proxy identifier] session:session];
        if (activity) [favorites addObject:activity];
    }
    [user_order(category) updateUserActivityOrderWithOrderedPartialActivities:favorites];
    [self changed:session];
}

// Whether a document of iCloud is shared as a copy; there is none (-[SHSheetServiceManager saveCollaborativeMode:forContentIdentifier:]).
- (void)saveCollaborativeMode:(NSNumber*)mode forContentIdentifier:(NSString*)content {}
// What the sheet tells about itself; sharingd counts it and picks its suggestions by it.
- (void)activityViewControllerPerformedActivityWithSessionID:(NSString*)session presentationMs:(NSUInteger)shown
    totalShareTimeMs:(NSUInteger)total activityType:(NSString*)type success:(BOOL)success {}
- (void)activityViewControllerDidEnterBackgroundWithSessionID:(NSString*)session {}
- (void)activityViewControllerWillEnterForegroundWithSessionID:(NSString*)session {}
- (void)activityViewControllerWithSessionID:(NSString*)session didLongPressShareActivityWithIdentifier:(NSUUID*)activity {}

// Everything else belongs to people, extensions and shared documents of iCloud. It is named in the log and not answered.
- (NSMethodSignature*)methodSignatureForSelector:(SEL)selector {
    NSMethodSignature* known = [super methodSignatureForSelector:selector];
    if (known) return known;
    const struct objc_method_description method = protocol_getMethodDescription(self.connection.exportedInterface.protocol, selector, YES, YES);
    return method.types ? [NSMethodSignature signatureWithObjCTypes:method.types] : nil;
}
- (void)forwardInvocation:(NSInvocation*)invocation { missing(NSStringFromSelector(invocation.selector)); }
@end

@interface IPAShareListener : NSObject <NSXPCListenerDelegate>
@end
@implementation IPAShareListener
- (BOOL)listener:(NSXPCListener*)listener shouldAcceptNewConnection:(NSXPCConnection*)connection {
    static dispatch_once_t once;
    dispatch_once(&once, ^{ // only for an App that shares something: this brings the activities of UIKit along
        if (!dlopen("/System/Library/PrivateFrameworks/ShareSheet.framework/ShareSheet", RTLD_NOW)) missing(@(dlerror()));
    });
    // The interfaces of the App's side, turned around. sharingd's own (0x1001671c4, 0x10016752c) name the same classes and
    // one more, for the addresses that are shared.
    id client = [objc_getClass("SFShareSheetSlotManager") new];
    if (!client) return NO;
    IPAShareSheet* sheet = [IPAShareSheet new];
    sheet.sessions = [NSMutableDictionary dictionary];
    sheet.connection = connection;
    NSXPCInterface* interface = [client remoteObjectInterface];
    [interface setClasses:[NSSet setWithObjects:NSURL.class, NSDictionary.class, NSString.class, NSNumber.class, NSArray.class,
                                                objc_getClass("_UIActivityDiscoveryContext"), NSData.class, nil]
              forSelector:@selector(connectToDaemonWithContext:completionHandler:) argumentIndex:0 ofReply:NO];
    connection.exportedInterface = interface;
    connection.remoteObjectInterface = [client exportedInterface];
    connection.exportedObject = sheet;
    [connection resume];
    return YES;
}
@end

void ipa_start_share_sheet(void) {
    static NSXPCListener* listener;
    static IPAShareListener* sheets;
    sheets = [IPAShareListener new];
    listener = ((id (*)(id, SEL, id))objc_msgSend)([NSXPCListener alloc], sel_registerName("initWithMachServiceName:"), kShareService);
    listener.delegate = sheets;
    [listener resume];
}
