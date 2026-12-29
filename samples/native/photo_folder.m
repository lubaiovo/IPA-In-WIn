// Steps with the photo library, for tests/verify_photos.py: PHOTO_STEPS names them, with , between them.
//   status  ask  ask-add      what the App may do, and what the user answers
//   list                      every asset: name, kind, size and date
//   count:N                   waits until the library has N assets, then lists them
//   more:N                    waits until N assets have come in during this step
//   save  save:N              adds a picture, always the same one or one of its own
//   save-video:PATH           adds a video of the bundle
//   save-as:NAME              adds a picture that is to have this name, with a color of its own
//   peek  peek:PATH           tries to open the folder of the library itself, or another one
//   delete:NAME               asks to delete an asset
//   ids                       the names with their identifiers, for assets that stay the same
//   read:NAME                 a digest of the original bytes
//   thumb:NAME  image:NAME    what an App shows of it, small and whole: size and the color in the middle
//   wait:SECONDS
#import <AVFoundation/AVFoundation.h>
#import <CommonCrypto/CommonDigest.h>
#import <Photos/Photos.h>
#import <UIKit/UIKit.h>
#include <dirent.h>
#include <errno.h>
#include <stdio.h>

static void say(NSString *text) {
    printf("%s\n", text.UTF8String);
    fflush(stdout);
}

static BOOL until(NSTimeInterval seconds, BOOL (^done)(void)) {
    NSDate *end = [NSDate dateWithTimeIntervalSinceNow:seconds];
    while (!done()) {
        if (end.timeIntervalSinceNow < 0) return NO;
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, false);
    }
    return YES;
}

static NSString *nameOf(PHAsset *asset) { return [PHAssetResource assetResourcesForAsset:asset].firstObject.originalFilename; }

static NSArray<PHAsset *> *all(void) {
    NSMutableArray *assets = [NSMutableArray array];
    for (PHAsset *asset in [PHAsset fetchAssetsWithOptions:nil]) [assets addObject:asset];
    return [assets sortedArrayUsingComparator:^(PHAsset *a, PHAsset *b) { return [nameOf(a) compare:nameOf(b)]; }];
}

static void list(void) {
    NSDateFormatter *format = [NSDateFormatter new];
    format.locale = [NSLocale localeWithLocaleIdentifier:@"en_US_POSIX"];
    format.timeZone = [NSTimeZone timeZoneWithAbbreviation:@"UTC"];
    format.dateFormat = @"yyyy-MM-dd HH:mm:ss";
    NSArray<PHAsset *> *assets = all();
    say([NSString stringWithFormat:@"library %lu", (unsigned long)assets.count]);
    for (PHAsset *asset in assets)
        say([NSString stringWithFormat:@"  %@ | %ld | %lux%lu | %.1f | %@", nameOf(asset), (long)asset.mediaType, (unsigned long)asset.pixelWidth,
             (unsigned long)asset.pixelHeight, asset.duration, [format stringFromDate:asset.creationDate]]);
}

static PHAsset *named(NSString *name) {
    for (PHAsset *asset in all())
        if ([nameOf(asset) isEqual:name]) return asset;
    return nil;
}

static void change(NSString *what, dispatch_block_t changes) {
    __block NSString *result = nil;
    [PHPhotoLibrary.sharedPhotoLibrary performChanges:changes completionHandler:^(BOOL success, NSError *error) {
        dispatch_async(dispatch_get_main_queue(), ^{ result = success ? @"done" : [NSString stringWithFormat:@"%@ %ld", error.domain, (long)error.code]; });
    }];
    until(30, ^BOOL { return result != nil; });
    say([NSString stringWithFormat:@"%@: %@", what, result ?: @"no answer"]);
}

static void step(NSString *step) {
    NSRange colon = [step rangeOfString:@":"];
    NSString *name = colon.length ? [step substringToIndex:colon.location] : step, *value = colon.length ? [step substringFromIndex:colon.location + 1] : nil;
    say([NSString stringWithFormat:@"> %@", step]);
    if ([name isEqual:@"status"]) {
        say([NSString stringWithFormat:@"status %ld, adding %ld", (long)[PHPhotoLibrary authorizationStatusForAccessLevel:PHAccessLevelReadWrite],
             (long)[PHPhotoLibrary authorizationStatusForAccessLevel:PHAccessLevelAddOnly]]);
    } else if ([name isEqual:@"ask"] || [name isEqual:@"ask-add"]) {
        __block NSInteger answer = -1;
        [PHPhotoLibrary requestAuthorizationForAccessLevel:[name isEqual:@"ask"] ? PHAccessLevelReadWrite : PHAccessLevelAddOnly
                                                   handler:^(PHAuthorizationStatus status) { dispatch_async(dispatch_get_main_queue(), ^{ answer = status; }); }];
        until(60, ^BOOL { return answer >= 0; });
        say([NSString stringWithFormat:@"%@ed %ld", [name isEqual:@"ask"] ? @"ask" : @"add-ask", (long)answer]);
    } else if ([name isEqual:@"list"]) {
        list();
    } else if ([name isEqual:@"count"]) {
        if (!until(40, ^BOOL { return [PHAsset fetchAssetsWithOptions:nil].count == (NSUInteger)value.integerValue; })) say(@"another count");
        list();
    } else if ([name isEqual:@"more"]) {
        __block NSUInteger last = [PHAsset fetchAssetsWithOptions:nil].count, came = 0;
        const BOOL enough = until(40, ^BOOL {
            const NSUInteger now = [PHAsset fetchAssetsWithOptions:nil].count;
            if (now > last) came += now - last; // some may leave meanwhile
            last = now;
            return came >= (NSUInteger)value.integerValue;
        });
        say([NSString stringWithFormat:@"%@ %lu", enough ? @"more" : @"no more than", (unsigned long)came]);
    } else if ([name isEqual:@"save"]) {
        UIGraphicsImageRendererFormat *format = [UIGraphicsImageRendererFormat new];
        format.scale = 1;
        UIImage *image = [[[UIGraphicsImageRenderer alloc] initWithSize:CGSizeMake(320, 240) format:format] imageWithActions:^(UIGraphicsImageRendererContext *context) {
            [UIColor.orangeColor setFill];
            [context fillRect:CGRectMake(0, 0, 320, 240)];
            [UIColor.blueColor setFill];
            [context fillRect:CGRectMake(0, 0, 8 * value.integerValue, 8)];
        }];
        change(@"save", ^{ [PHAssetChangeRequest creationRequestForAssetFromImage:image]; });
    } else if ([name isEqual:@"save-video"]) {
        NSURL *file = [NSBundle.mainBundle URLForResource:value withExtension:nil];
        change(@"save-video", ^{ [PHAssetChangeRequest creationRequestForAssetFromVideoAtFileURL:file]; });
    } else if ([name isEqual:@"save-as"]) {
        UIGraphicsImageRenderer *renderer = [[UIGraphicsImageRenderer alloc] initWithSize:CGSizeMake(16, 12)];
        uint32_t hash = 2166136261; // FNV-1a
        for (const char *c = value.UTF8String; *c; ++c) hash = (hash ^ (uint8_t)*c) * 16777619;
        NSData *data = [renderer PNGDataWithActions:^(UIGraphicsImageRendererContext *context) {
            [[UIColor colorWithRed:(hash & 255) / 255. green:(hash >> 8 & 255) / 255. blue:(hash >> 16 & 255) / 255. alpha:1] setFill];
            [context fillRect:CGRectMake(0, 0, 8, 8)];
        }];
        change(@"save-as", ^{
            PHAssetResourceCreationOptions *options = [PHAssetResourceCreationOptions new];
            options.originalFilename = value;
            [[PHAssetCreationRequest creationRequestForAsset] addResourceWithType:PHAssetResourceTypePhoto data:data options:options];
        });
    } else if ([name isEqual:@"peek"]) {
        DIR *folder = opendir(value ? value.fileSystemRepresentation : "/var/mobile/Media/DCIM");
        say([NSString stringWithFormat:@"peek: %s", folder ? "open" : strerror(errno)]);
        if (folder) closedir(folder);
    } else if ([name isEqual:@"delete"]) {
        PHAsset *asset = named(value);
        if (asset) change(@"delete", ^{ [PHAssetChangeRequest deleteAssets:@[ asset ]]; });
        else say(@"delete: not there");
    } else if ([name isEqual:@"ids"]) {
        for (PHAsset *asset in all()) say([NSString stringWithFormat:@"id %@ %@", asset.localIdentifier, nameOf(asset)]);
    } else if ([name isEqual:@"read"]) {
        PHAsset *asset = named(value);
        NSMutableData *data = [NSMutableData data];
        __block BOOL done = NO;
        if (asset) [PHAssetResourceManager.defaultManager requestDataForAssetResource:[PHAssetResource assetResourcesForAsset:asset].firstObject options:nil
                                                                  dataReceivedHandler:^(NSData *piece) { @synchronized(data) { [data appendData:piece]; } }
                                                                    completionHandler:^(NSError *error) { dispatch_async(dispatch_get_main_queue(), ^{ done = YES; }); }];
        until(asset ? 30 : 0, ^BOOL { return done; });
        unsigned char digest[CC_SHA256_DIGEST_LENGTH];
        CC_SHA256(data.bytes, (CC_LONG)data.length, digest);
        say([NSString stringWithFormat:@"read %lu %02x%02x%02x%02x", (unsigned long)data.length, digest[0], digest[1], digest[2], digest[3]]);
    } else if ([name isEqual:@"thumb"] || [name isEqual:@"image"]) {
        const BOOL small = [name isEqual:@"thumb"];
        PHAsset *asset = named(value);
        PHImageRequestOptions *options = [PHImageRequestOptions new];
        options.deliveryMode = PHImageRequestOptionsDeliveryModeHighQualityFormat;
        __block UIImage *image = nil;
        __block BOOL done = NO;
        NSDate *began = NSDate.date;
        if (asset) [PHImageManager.defaultManager requestImageForAsset:asset targetSize:small ? CGSizeMake(200, 200) : PHImageManagerMaximumSize
                                                           contentMode:small ? PHImageContentModeAspectFill : PHImageContentModeDefault options:options
                                                         resultHandler:^(UIImage *result, NSDictionary *info) { image = result; done = YES; }];
        until(asset ? 30 : 0, ^BOOL { return done; });
        uint8_t pixel[4] = {0};
        CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CGContextRef context = CGBitmapContextCreate(pixel, 1, 1, 8, 4, space, kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
        const CGFloat width = image.size.width, height = image.size.height;
        CGContextDrawImage(context, CGRectMake(-floor(width / 2), -floor(height / 2), width, height), image.CGImage);
        CGContextRelease(context);
        CGColorSpaceRelease(space);
        fprintf(stderr, "%s took %.2f s\n", step.UTF8String, -began.timeIntervalSinceNow);
        say([NSString stringWithFormat:@"%@ %@ %gx%g %02x%02x%02x", name, value, width, height, pixel[0], pixel[1], pixel[2]]);
    } else if ([name isEqual:@"wait"]) {
        until(value.doubleValue, ^BOOL { return NO; });
    }
}

int main(void) {
    @autoreleasepool {
        for (NSString *each in [NSProcessInfo.processInfo.environment[@"PHOTO_STEPS"] componentsSeparatedByString:@","]) @autoreleasepool { step(each); }
        say(@"steps done");
        return 0;
    }
}
