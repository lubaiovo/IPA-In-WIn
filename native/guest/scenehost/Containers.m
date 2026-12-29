// The service of containermanagerd (com.apple.containermanagerd and, for the containers of the system,
// com.apple.containermanagerd.system): which directory holds the files of an App, a service or a group of them.
//
// 21D61 libsystem_containermanager sends an XPC dictionary with the number of a "Command" (+[MCMCommand... command]) and
// reads the containers of the answer or "ReplyErrorExtended". The original decides in ContainerManagerCommon.framework who
// may ask for what (-[MCMEntitlements isAllowedToLookupContainerIdentity:] 0x1d24f3000) and where a container is
// (MCMContainerClassPath 0x1d25198b4). It runs here only while the database of file types is built (kernel.cpp
// startable_daemon): at its start it removes every directory that has no plist of a container.
//
// A container is a directory with a plist of its identity, which the original reads too. This service finds the containers
// by these plists and makes the ones that are missing, so a group keeps its directory for as long as the device exists.
// They are on the volume of the device, which this process reaches only through the runner (IPADeviceFile).
#import <Foundation/Foundation.h>
#include "HostCall.h"

typedef void* xpc_object_t;
typedef void* xpc_connection_t;
typedef const struct _xpc_type_s* xpc_type_t;
extern const struct _xpc_type_s _xpc_type_connection, _xpc_type_dictionary;
extern const struct _xpc_dictionary_s _xpc_error_connection_invalid;
typedef void (^xpc_handler_t)(xpc_object_t);
xpc_connection_t xpc_connection_create_mach_service(const char* name, dispatch_queue_t queue, uint64_t flags);
void xpc_connection_set_event_handler(xpc_connection_t connection, xpc_handler_t handler);
void xpc_connection_set_target_queue(xpc_connection_t connection, dispatch_queue_t queue);
void xpc_connection_resume(xpc_connection_t connection);
void xpc_connection_send_message(xpc_connection_t connection, xpc_object_t message);
void xpc_connection_get_audit_token(xpc_connection_t connection, audit_token_t* token);
xpc_type_t xpc_get_type(xpc_object_t object);
xpc_object_t xpc_retain(xpc_object_t object);
void xpc_release(xpc_object_t object);
char* xpc_copy_description(xpc_object_t object);
xpc_object_t xpc_copy_entitlement_for_token(const char* name, audit_token_t* token);
xpc_object_t xpc_null_create(void);
xpc_object_t xpc_array_create(const xpc_object_t* objects, size_t count);
void xpc_array_append_value(xpc_object_t array, xpc_object_t value);
xpc_object_t xpc_dictionary_create(const char* const* keys, const xpc_object_t* values, size_t count);
xpc_object_t xpc_dictionary_create_reply(xpc_object_t original);
xpc_object_t xpc_dictionary_get_value(xpc_object_t dictionary, const char* key);
const char* xpc_dictionary_get_string(xpc_object_t dictionary, const char* key);
uint64_t xpc_dictionary_get_uint64(xpc_object_t dictionary, const char* key);
bool xpc_dictionary_get_bool(xpc_object_t dictionary, const char* key);
void xpc_dictionary_set_uint64(xpc_object_t dictionary, const char* key, uint64_t value);
void xpc_dictionary_set_value(xpc_object_t dictionary, const char* key, xpc_object_t value);
void xpc_dictionary_set_data(xpc_object_t dictionary, const char* key, const void* bytes, size_t size);
CFTypeRef _CFXPCCreateCFObjectFromXPCObject(xpc_object_t object);
xpc_object_t _CFXPCCreateXPCObjectFromCFObject(CFTypeRef object);

// libsystem_containermanager: how the original writes its answers.
typedef struct container_object_s* container_object_t;
container_object_t container_object_create(const uuid_t uuid, const char* identifier, uint64_t kind, uid_t uid, const char* path,
    const char* component, const char* persona, xpc_object_t info, const char* token, bool created, bool transient,
    const char* assets, uint64_t* error);
void container_free_object(container_object_t object);
void* container_frozenset_create(uint32_t kind, const container_object_t* objects, uint32_t count, bool paths, bool assets, void* (^allocate)(size_t));
void container_xpc_encode_container_metadata_as_object(xpc_object_t metadata, bool existed, const char* path, const char* token,
    xpc_object_t info, bool transient, const char* assets);
void container_xpc_encode_container_as_object(xpc_object_t reply, const char* identifier, uint64_t kind, uid_t uid, const uuid_t uuid,
    const char* component, const char* persona, xpc_object_t metadata);

enum { // container_get_error_description 0x1d24553c8
    kSuccess = 1, kCannotCreate = 7, kNoIdentifier = 18, kUnknownClass = 20, kNotFound = 21,
    kInvalidParameters = 38, kNotEntitled = 55, kUnsupported = 72, kAmbiguous = 114,
};
enum { // the numbers that the commands of ContainerManagerCommon return
    kCreateOrLookupAppGroup = 0x26, kQuery = 0x27,
};
enum { kApp = 1, kAppData = 2, kAppGroup = 7, kSystem = 12, kSystemGroup = 13, kClasses = 15 };
static const char* const places[kClasses] = { // 0x1e1ecc000, 0x1e1ecc070
    NULL, "Bundle/Application", "Data/Application", "Bundle/PluginKitPlugin", "Data/PluginKitPlugin", "Bundle/VPNPlugin",
    "Data/VPNPlugin", "Shared/AppGroup", "Bundle/Framework", "Data/XPCService", "Data/InternalDaemon", "Data/TempDir",
    "Data/System", "Shared/SystemGroup", "Bundle/Application",
};
static bool holds_program(uint64_t kind) { return places[kind][0] == 'B'; }
static bool of_the_system(uint64_t kind) { return holds_program(kind) || kind == kSystem || kind == kSystemGroup; }
static NSString* place_of(uint64_t kind) {
    return [NSString stringWithFormat:@"%s/%s", of_the_system(kind) ? "/private/var/containers" : "/private/var/mobile/Containers", places[kind]];
}

// The files of the device.
enum { kMobile = 501 };
static int64_t device(uint32_t step, NSString* path, const void* bytes, uint64_t count, uint32_t mode) {
    const char* name = path.UTF8String;
    const IPADeviceFile file = {step, (uint32_t)strlen(name), (uintptr_t)name, (uintptr_t)bytes, count, mode, kMobile};
    return (int64_t)ipa_host(IPADeviceFiles, (uintptr_t)&file, sizeof file, 0);
}
static NSData* contents(uint32_t step, NSString* path) {
    NSMutableData* all = [NSMutableData dataWithLength:4096];
    for (;;) {
        const int64_t size = device(step, path, all.mutableBytes, all.length, 0);
        if (size < 0) return nil;
        const bool fits = (uint64_t)size <= all.length;
        all.length = (NSUInteger)size;
        if (fits) return all;
    }
}
static NSArray<NSString*>* names_in(NSString* directory) {
    NSData* all = contents(IPADeviceList, directory);
    if (!all.length) return @[];
    return [[[NSString alloc] initWithBytes:all.bytes length:all.length - 1 encoding:NSUTF8StringEncoding] componentsSeparatedByString:@"\0"];
}
static bool save(NSString* path, NSData* data, uint32_t mode) { return device(IPADeviceWrite, path, data.bytes, data.length, mode) == 0; }

static NSString* const kPlist = @".com.apple.mobile_container_manager.metadata.plist";

@interface IPAContainer : NSObject
@property(copy) NSString *identifier, *path;
@property NSUUID* uuid;
@property uint64_t kind;
@property NSDictionary* info;
@property BOOL existed;
@end
@implementation IPAContainer
@end

// Every container of one class by its identifier, read once: only this service makes them while the device runs.
static NSMutableDictionary<NSString*, IPAContainer*>* containers_of(uint64_t kind) {
    static NSMutableDictionary<NSString*, IPAContainer*>* all[kClasses];
    if (all[kind]) return all[kind];
    all[kind] = [NSMutableDictionary new];
    for (NSString* name in names_in(place_of(kind))) {
        IPAContainer* found = [IPAContainer new];
        found.path = [place_of(kind) stringByAppendingPathComponent:name];
        NSData* plist = contents(IPADeviceRead, [found.path stringByAppendingPathComponent:kPlist]);
        NSDictionary* identity = plist ? [NSPropertyListSerialization propertyListWithData:plist options:0 format:NULL error:NULL] : nil;
        if (![identity isKindOfClass:NSDictionary.class] || ![identity[@"MCMMetadataIdentifier"] isKindOfClass:NSString.class] ||
            ![identity[@"MCMMetadataUUID"] isKindOfClass:NSString.class] || ![identity[@"MCMMetadataContentClass"] isEqual:@(kind)]) continue;
        found.identifier = identity[@"MCMMetadataIdentifier"];
        found.uuid = [[NSUUID alloc] initWithUUIDString:identity[@"MCMMetadataUUID"]];
        found.info = [identity[@"MCMMetadataInfo"] isKindOfClass:NSDictionary.class] ? identity[@"MCMMetadataInfo"] : @{};
        found.kind = kind;
        found.existed = YES;
        if (found.uuid) all[kind][found.identifier] = found;
    }
    return all[kind];
}

// 0x1e1ee9580, 0x1e1ee95a8: these containers of the system are open to every process and are named by their identifier.
static bool well_known(uint64_t kind, NSString* identifier) {
    static NSSet<NSString*>* system;
    static NSSet<NSString*>* groups;
    if (!system) {
        system = [NSSet setWithObjects:@"com.apple.geod", @"com.apple.ondemandd", nil];
        groups = [NSSet setWithObjects:@"systemgroup.com.apple.ContainerManagerTest.fixed", @"systemgroup.com.apple.configurationprofiles",
            @"systemgroup.com.apple.icloud.findmydevice.managed", @"systemgroup.com.apple.installcoordinationd",
            @"systemgroup.com.apple.lsd.iconscache", @"systemgroup.com.apple.mobilegestaltcache", @"systemgroup.com.apple.nsurlstoragedresources",
            @"systemgroup.com.apple.ondemandresources", @"systemgroup.com.apple.osanalytics", @"systemgroup.com.apple.pisco.suinfo", nil];
    }
    return [kind == kSystem ? system : kind == kSystemGroup ? groups : nil containsObject:identifier];
}

// The settings of a group were in the user's own directory while there was no container: cfprefsd asks this service where
// the ones of the group are (_CFPrefsCopyFixedUpContainerForMessage 0x187e3a820). A device that has them keeps its values,
// and the old files too, for a version of this program that knows no containers.
static bool bring_settings(NSString* identifier, NSString* container) {
    static NSString* const old = @"/private/var/mobile/Library/Preferences";
    NSMutableArray<NSString*>* files = [NSMutableArray arrayWithObject:[identifier stringByAppendingString:@".plist"]];
    NSString* host = [NSString stringWithFormat:@"%@.%@.plist", identifier, @"00000000-0000-0000-0000-000000000000"];
    for (NSString* name in names_in([old stringByAppendingString:@"/ByHost"])) // kCFPreferencesCurrentHost: its UUID is in the name
        if (name.length == host.length && [name hasPrefix:[identifier stringByAppendingString:@"."]])
            [files addObject:[@"ByHost" stringByAppendingPathComponent:name]];
    for (NSString* name in files) {
        NSData* settings = contents(IPADeviceRead, [old stringByAppendingPathComponent:name]);
        if (!settings.length) continue;
        NSString* target = [container stringByAppendingPathComponent:[@"Library/Preferences" stringByAppendingPathComponent:name]];
        if (device(IPADeviceMake, target.stringByDeletingLastPathComponent, NULL, 0, 0755) || !save(target, settings, 0600)) return false;
        fprintf(stderr, "[containers] %s keeps its settings\n", identifier.UTF8String);
    }
    return true;
}

// -[MCMContainerFactory _createContainerForContainerIdentity:error:] 0x1d250c43c. The original gives the directory its name
// once it is complete; here the plist, without which it is no container, comes last.
static IPAContainer* make_container(uint64_t kind, NSString* identifier) {
    IPAContainer* made = [IPAContainer new];
    made.identifier = identifier;
    made.kind = kind;
    made.uuid = [NSUUID UUID];
    made.info = @{};
    // One of a fixed name may be there already, for a file of the firmware (device_settings.cpp).
    made.path = [place_of(kind) stringByAppendingPathComponent:well_known(kind, identifier) ? identifier : [NSUUID UUID].UUIDString];
    // MCMContainerSchemaDefinitionForClass 0x1d24dabd0. The original leaves the ones of the system to root and lets
    // everybody in by an ACL; the volume here has none, and most of its daemons are the user "mobile".
    const bool group = kind == kAppGroup || kind == kSystemGroup;
    for (NSString* directory in group ? @[@"Library/Caches"]
             : kind == kSystem ? @[@"Library/Preferences", @"Library/Caches", @"Documents", @"tmp"]
                               : @[@"Library/Preferences", @"Library/Caches", @"Documents", @"SystemData", @"tmp"])
        if (device(IPADeviceMake, [made.path stringByAppendingPathComponent:directory], NULL, 0, 0755)) return nil;
    if (group && !bring_settings(identifier, made.path)) return nil;
    NSMutableDictionary* identity = [@{ // MCMMetadata, as in data_volume.cpp container_metadata
        @"MCMMetadataIdentifier" : identifier, @"MCMMetadataContentClass" : @(kind), @"MCMMetadataUUID" : made.uuid.UUIDString,
        @"MCMMetadataInfo" : made.info, @"MCMMetadataVersion" : @7, @"MCMMetadataSchemaVersion" : @1, @"MCMMetadataActiveDPClass" : @(-1),
    } mutableCopy];
    if (!of_the_system(kind))
        identity[@"MCMMetadataUserIdentity"] = @{@"posixUID" : @(kMobile), @"posixGID" : @(kMobile), @"type" : @2, @"version" : @"2"};
    NSData* plist = [NSPropertyListSerialization dataWithPropertyList:identity format:NSPropertyListBinaryFormat_v1_0 options:0 error:NULL];
    if (!save([made.path stringByAppendingPathComponent:kPlist], plist, 0644)) return nil;
    return containers_of(kind)[identifier] = made;
}

static IPAContainer* container(uint64_t kind, NSString* identifier, bool create, uint64_t* error) {
    IPAContainer* found = containers_of(kind)[identifier];
    // Somebody may have removed it since then.
    if (found && device(IPADeviceRead, [found.path stringByAppendingPathComponent:kPlist], NULL, 0, 0) >= 0) return found;
    if (!create || holds_program(kind)) {
        *error = kNotFound;
        return nil;
    }
    *error = kCannotCreate;
    return make_container(kind, identifier);
}

// What the signature of a client says about containers.
static id entitlement(audit_token_t* client, const char* name) {
    xpc_object_t value = xpc_copy_entitlement_for_token(name, client);
    if (!value) return nil;
    id result = CFBridgingRelease(_CFXPCCreateCFObjectFromXPCObject(value));
    xpc_release(value);
    return result;
}

static bool is_true(id value) { return [value isKindOfClass:NSNumber.class] && [value boolValue]; }

static NSArray<NSString*>* strings(id value) { // a list, or one name
    return [value isKindOfClass:NSArray.class] ? value : [value isKindOfClass:NSString.class] ? @[value] : @[];
}

static NSArray<NSString*>* groups_of(audit_token_t* client, uint64_t kind) {
    NSMutableArray* groups = [NSMutableArray new];
    static const char* const names[2][2] = {{"com.apple.security.application-groups", "com.apple.private.security.restricted-application-groups"},
        {"com.apple.security.system-groups", "com.apple.security.system-group-containers"}};
    for (unsigned i = 0; i < 2; ++i) [groups addObjectsFromArray:strings(entitlement(client, names[kind == kSystemGroup][i]))];
    return groups;
}

// The App of this device: its identifier, and its audit token once it runs (RunningBoard.m handle_for_pid).
static NSString* app_identifier;
kern_return_t task_name_for_pid(mach_port_name_t target, int pid, mach_port_name_t* name); // mach/mach_traps.h
static bool app_token(audit_token_t* token) {
    mach_port_name_t name = MACH_PORT_NULL;
    if (task_name_for_pid(mach_task_self(), (int)ipa_host(IPADeviceApp, 0, 0, 0), &name)) return false;
    mach_msg_type_number_t count = TASK_AUDIT_TOKEN_COUNT;
    const kern_return_t error = task_info(name, TASK_AUDIT_TOKEN, (task_info_t)token, &count);
    mach_port_deallocate(mach_task_self(), name);
    return !error;
}

int csops_audittoken(pid_t pid, unsigned int ops, void* address, size_t size, audit_token_t* token);
static NSString* name_in_signature(audit_token_t* client) {
    struct { uint32_t type, length; char text[256]; } identity = {0};
    if (csops_audittoken((pid_t)client->val[5], 11 /* CS_OPS_IDENTITY */, &identity, sizeof identity - 1, client)) return nil;
    return @(identity.text);
}

// installd accepts no App whose signature has another identifier than its Info.plist, and the original relies on that.
static NSString* name_of(audit_token_t* client) {
    return app_identifier && client->val[5] == ipa_host(IPADeviceApp, 0, 0, 0) ? app_identifier : name_in_signature(client);
}

// The groups of an App by its identifier. The original has them from installd (MCMCodeSignMapping).
static NSArray<NSString*>* groups_owned_by(NSString* owner, audit_token_t* client, uint64_t kind) {
    if ([owner isEqual:name_of(client)]) return groups_of(client, kind);
    audit_token_t app;
    return app_token(&app) && ([owner isEqual:app_identifier] || [owner isEqual:name_in_signature(&app)]) ? groups_of(&app, kind) : @[];
}

static bool looks_up_others(audit_token_t* client) {
    return is_true(entitlement(client, "com.apple.private.MobileContainerManager.allowed")) ||
        is_true(entitlement(client, "com.apple.private.MobileContainerManager.otherIdLookup"));
}

// com.apple.private.MobileContainerManager.lookup: by class, all of them (true), one, or a list.
static bool looks_up(audit_token_t* client, uint64_t kind, NSString* identifier) {
    static NSString* const classes[kClasses] = {@"", @"app", @"appData", @"plugin", @"pluginData", @"vpn", @"vpnData", @"appGroup",
        @"framework", @"xpcService", @"daemon", @"tempDir", @"systemData", @"systemGroup", @"perUserApp"}; // _gContainerClassNames
    NSDictionary* more = entitlement(client, "com.apple.private.MobileContainerManager.lookup");
    id value = [more isKindOfClass:NSDictionary.class] ? more[classes[kind]] : nil;
    return is_true(value) || (identifier && [strings(value) containsObject:identifier]);
}

static bool may_look_up(audit_token_t* client, uint64_t kind, NSString* identifier) {
    if (well_known(kind, identifier)) return true;
    if (kind == kAppGroup || kind == kSystemGroup) {
        if ([groups_of(client, kind) containsObject:identifier]) return true;
    } else if ([identifier isEqual:name_of(client)]) {
        if (kind != kSystem || is_true(entitlement(client, "com.apple.security.system-container"))) return true;
    }
    return looks_up_others(client) || looks_up(client, kind, identifier);
}

static void fail(xpc_object_t reply, uint64_t type) { // -[MCMResultBase encodeResultOntoReply:] 0x1d24a479c
    xpc_object_t error = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_uint64(error, "ErrorType", type);
    xpc_dictionary_set_uint64(error, "ErrorCategory", 3);
    xpc_dictionary_set_uint64(error, "ErrorPOSIXErrno", 0);
    xpc_dictionary_set_value(reply, "ReplyErrorExtended", error);
    xpc_release(error);
}

static uid_t owner(uint64_t kind) { return of_the_system(kind) ? 0 : 501; }

static void app_group(audit_token_t* client, xpc_object_t message, xpc_object_t reply) {
    const char* identifier = xpc_dictionary_get_string(message, "Identifier");
    if (!identifier || !*identifier) return fail(reply, kNoIdentifier);
    if (!may_look_up(client, kAppGroup, @(identifier))) return fail(reply, kNotEntitled);
    uint64_t error = kNotFound;
    IPAContainer* found = container(kAppGroup, @(identifier), true, &error);
    if (!found) return fail(reply, error);
    uuid_t uuid;
    [found.uuid getUUIDBytes:uuid];
    xpc_object_t metadata = xpc_dictionary_create(NULL, NULL, 0);
    container_xpc_encode_container_metadata_as_object(metadata, found.existed, found.path.fileSystemRepresentation, NULL, NULL, false, NULL);
    container_xpc_encode_container_as_object(reply, identifier, kAppGroup, owner(kAppGroup), uuid, found.path.lastPathComponent.UTF8String, NULL, metadata);
    xpc_release(metadata);
    found.existed = YES;
}

// -[MCMCommandQuery execute] 0x1d24ee1f4
static void query(audit_token_t* client, xpc_object_t message, xpc_object_t reply) {
    enum { kHasIdentifiers = 1 << 0, kHasClass = 1 << 1, kHasGroups = 1 << 2, kUnowned = 1 << 6 };
    const uint64_t has = xpc_dictionary_get_uint64(message, "Explicit"), flags = xpc_dictionary_get_uint64(message, "Flags");
    const bool create = flags & 1, single = flags >> 1 & 1, paths = flags >> 32 & 1, infos = flags >> 33 & 1;
    const uint64_t kind = xpc_dictionary_get_uint64(message, "ContainerClass");
    if (!(has & kHasClass)) return fail(reply, kUnsupported);
    if (!kind || kind >= kClasses) return fail(reply, kUnknownClass);
    const bool group = kind == kAppGroup || kind == kSystemGroup;
    NSArray<NSString*>*(^list)(const char*) = ^NSArray<NSString*>*(const char* key) {
        xpc_object_t value = xpc_dictionary_get_value(message, key);
        NSArray* all = strings(value ? CFBridgingRelease(_CFXPCCreateCFObjectFromXPCObject(value)) : nil);
        return [all filteredArrayUsingPredicate:[NSPredicate predicateWithBlock:^BOOL(id each, NSDictionary* _) { return [each isKindOfClass:NSString.class]; }]];
    };
    NSArray<NSString*>* names = nil;
    if (group && has & kHasGroups) names = list("GroupIdentifiers");
    else if (group && has & kHasIdentifiers) { // of these Apps
        NSMutableOrderedSet* all = [NSMutableOrderedSet new];
        for (NSString* owner in list("IdentifiersArray")) {
            // -[MCMEntitlements isAllowedToLookupGroupContainersOfClass:ownedByIdentifiers:]
            if (![owner isEqual:name_of(client)] && !looks_up_others(client) && !looks_up(client, kind, nil)) return fail(reply, kNotEntitled);
            [all addObjectsFromArray:groups_owned_by(owner, client, kind)];
        }
        names = all.array;
    } else if (has & kHasIdentifiers) names = list("IdentifiersArray");
    else if (!(has & kUnowned) || !xpc_dictionary_get_bool(message, "IncludeUnowned")) names = group ? groups_of(client, kind) : name_of(client) ? @[name_of(client)] : @[];
    else {
        if (!looks_up_others(client) && !looks_up(client, kind, nil)) return fail(reply, kNotEntitled);
        names = containers_of(kind).allKeys;
    }
    NSMutableArray<IPAContainer*>* found = [NSMutableArray new];
    for (NSString* name in names) {
        if (!may_look_up(client, kind, name)) return fail(reply, kNotEntitled);
        uint64_t error = kSuccess;
        IPAContainer* each = container(kind, name, create, &error);
        if (each) [found addObject:each];
        else if (error != kNotFound) return fail(reply, error);
    }
    if (single && found.count > 1) return fail(reply, kAmbiguous);

    container_object_t objects[found.count + 1];
    xpc_object_t info = xpc_array_create(NULL, 0), tokens = xpc_array_create(NULL, 0);
    for (NSUInteger i = 0; i < found.count; ++i) {
        IPAContainer* each = found[i];
        uuid_t uuid;
        [each.uuid getUUIDBytes:uuid];
        uint64_t error = kSuccess;
        objects[i] = container_object_create(uuid, each.identifier.UTF8String, kind, owner(kind), each.path.fileSystemRepresentation,
            each.path.lastPathComponent.UTF8String, NULL, NULL, NULL, !each.existed, false, NULL, &error);
        xpc_object_t about = infos ? _CFXPCCreateXPCObjectFromCFObject((__bridge CFTypeRef)each.info) : NULL, none = xpc_null_create();
        xpc_array_append_value(info, about ?: none);
        xpc_array_append_value(tokens, none); // nobody's sandbox keeps them out here
        if (about) xpc_release(about);
        xpc_release(none);
    }
    __block size_t size = 0;
    void* set = container_frozenset_create(0, objects, (uint32_t)found.count, paths, false, ^void*(size_t bytes) { return calloc(1, size = bytes); });
    if (set) xpc_dictionary_set_data(reply, "ReplyContainerSet", set, size);
    free(set);
    if (infos) xpc_dictionary_set_value(reply, "ReplyContainerInfos", info);
    xpc_dictionary_set_value(reply, "ReplyContainerTokens", tokens);
    xpc_dictionary_set_uint64(reply, "ReplyFlags", (paths ? 1 : 0) | (infos ? 2 : 0));
    for (NSUInteger i = 0; i < found.count; ++i) {
        container_free_object(objects[i]);
        found[i].existed = YES;
    }
    xpc_release(info);
    xpc_release(tokens);
}

static void request(xpc_connection_t peer, xpc_object_t message) {
    @autoreleasepool {
        audit_token_t client;
        xpc_connection_get_audit_token(peer, &client);
        const uint64_t command = xpc_dictionary_get_uint64(message, "Command");
        xpc_object_t reply = xpc_dictionary_create_reply(message);
        if (!reply) return; // the client expects none
        switch (command) {
        case kCreateOrLookupAppGroup: app_group(&client, message, reply); break;
        case kQuery: query(&client, message, reply); break;
        // What the installation, the removal and the backup of Apps need is missing. The answer is the one for a command that
        // the original does not know (-[MCMCommandDispatcher _commandClassFromXPCMessage:context:error:] 0x1d24e0460).
        default:
            fprintf(stderr, "[containers] %s: command %llu is not supported\n", name_in_signature(&client).UTF8String, command);
            fail(reply, kUnsupported);
        }
        if (getenv("IPA_TRACE_CONTAINERS")) {
            char *asked = xpc_copy_description(message), *answered = xpc_copy_description(reply);
            fprintf(stderr, "[containers] pid %d %s: %s\n -> %s\n", client.val[5], name_in_signature(&client).UTF8String, asked, answered);
            free(asked);
            free(answered);
        }
        xpc_connection_send_message(peer, reply);
        xpc_release(reply);
    }
}

void ipa_start_containers(NSString* app) {
    app_identifier = [app copy];
    // On a queue of its own: the main thread asks too, and waits for the answer.
    static dispatch_queue_t queue;
    static xpc_connection_t listeners[2];
    static const char* const names[2] = {"com.apple.containermanagerd", "com.apple.containermanagerd.system"};
    queue = dispatch_queue_create("containers", DISPATCH_QUEUE_SERIAL);
    for (unsigned i = 0; i < 2; ++i) {
        listeners[i] = xpc_connection_create_mach_service(names[i], queue, 1); // a listener
        xpc_connection_set_event_handler(listeners[i], ^(xpc_object_t peer) {
            if (xpc_get_type(peer) != &_xpc_type_connection) return;
            xpc_connection_t client = xpc_retain(peer);
            // Without it every client has a queue of its own, and an App and its cfprefsd that ask for a new group at the
            // same time make a container each: the next launch finds only one of the two.
            xpc_connection_set_target_queue(client, queue);
            xpc_connection_set_event_handler(client, ^(xpc_object_t event) {
                if (xpc_get_type(event) == &_xpc_type_dictionary) request(client, event);
                else if (event == &_xpc_error_connection_invalid) xpc_release(client); // the last event
            });
            xpc_connection_resume(client);
        });
        xpc_connection_resume(listeners[i]);
    }
}
