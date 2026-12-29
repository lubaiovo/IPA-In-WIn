// The container manager's records of the App's own bundle and data
// containers (.com.apple.mobile_container_manager.metadata.plist), in the
// form 21D61 containermanagerd writes them. Prints both container UUIDs so
// two launches on one device state can be compared.
#import <Foundation/Foundation.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

static NSString *const kMetadata = @".com.apple.mobile_container_manager.metadata.plist";

static NSDictionary *load(NSString *container, BOOL *binary, struct stat *st) {
    NSString *path = [container stringByAppendingPathComponent:kMetadata];
    NSData *data = [NSData dataWithContentsOfFile:path];
    *binary = data.length > 8 && !memcmp(data.bytes, "bplist00", 8);
    if (stat(path.fileSystemRepresentation, st)) memset(st, 0, sizeof *st);
    if (!data) return nil;
    return [NSPropertyListSerialization propertyListWithData:data options:0 format:NULL error:NULL];
}

static BOOL common(NSDictionary *m, NSString *identifier, long contentClass) {
    NSUUID *uuid = [[NSUUID alloc] initWithUUIDString:m[@"MCMMetadataUUID"]];
    return [m[@"MCMMetadataIdentifier"] isEqual:identifier] && [m[@"MCMMetadataContentClass"] longValue] == contentClass &&
        [m[@"MCMMetadataVersion"] longValue] == 7 && [m[@"MCMMetadataSchemaVersion"] longValue] == 1 &&
        [m[@"MCMMetadataActiveDPClass"] longValue] == -1 &&
        [m[@"MCMMetadataInfo"][@"com.apple.MobileInstallation.ContentProtectionClass"] longValue] == -1 &&
        uuid && [uuid.UUIDString isEqual:m[@"MCMMetadataUUID"]];
}

int main(void) {
    @autoreleasepool {
        NSString *identifier = NSBundle.mainBundle.bundleIdentifier;
        BOOL bundleBinary = NO, dataBinary = NO;
        struct stat bundleStat, dataStat;
        NSDictionary *bundle = load(NSBundle.mainBundle.bundlePath.stringByDeletingLastPathComponent, &bundleBinary, &bundleStat);
        NSDictionary *data = load(NSHomeDirectory(), &dataBinary, &dataStat);
        NSDictionary *identity = data[@"MCMMetadataUserIdentity"];
        BOOL bundleOK = bundle && bundleBinary && common(bundle, identifier, 1) && !bundle[@"MCMMetadataUserIdentity"];
        BOOL dataOK = data && dataBinary && common(data, identifier, 2) && [identity[@"posixUID"] intValue] == 501 &&
            [identity[@"posixGID"] intValue] == 501 && [identity[@"type"] intValue] == 2 &&
            [identity[@"version"] isEqual:@"2"] && dataStat.st_uid == 0 && dataStat.st_gid == 0 &&
            (dataStat.st_mode & 07777) == 0644;
        printf("container metadata bundle=%d data=%d\n", bundleOK, dataOK);
        printf("bundle uuid %s\n", [bundle[@"MCMMetadataUUID"] UTF8String] ?: "-");
        printf("data uuid %s\n", [data[@"MCMMetadataUUID"] UTF8String] ?: "-");
        return bundleOK && dataOK ? 0 : 1;
    }
}
