// The photo library of this device and one folder of the PC, kept alike. It runs beside assetsd while the App uses the
// library, as a client of PhotoKit with the signature of a system App (build_scene_host.py):
//
//   a picture or video that is put into the folder          comes into the library
//   one that is taken out of the folder                     leaves the library
//   one that the App saves                                  appears in the folder
//   one that the App deletes                                stays in the folder, and does not come back
//
// Nothing on the PC is ever deleted or changed from here. A file with other content comes in before the old picture leaves.
//
// What belongs together is in a file beside the library, which is in the data volume of the App: each App has its own. It
// knows the folder by its number, not by its path: another folder that turns up at the same path (the first one was moved
// away, a drive got the letter of another one) takes nothing out of the library.
#import <AVFoundation/AVFoundation.h>
#import <ImageIO/ImageIO.h>
#import <Photos/Photos.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/time.h>
#include "../scenehost/HostCall.h"

// The newest ones that fit. An App has copies of them, as on a device.
static const NSUInteger kMostFiles = 500;
static const uint64_t kMostBytes = 4ull << 30, kLargestFile = 2ull << 30, kKeepFree = 5ull << 30;
static const NSUInteger kBatchFiles = 10;
static const uint64_t kBatchBytes = 64ull << 20;
static const uint32_t kMostTries = 3; // for a file that the library does not take, one in each run

static NSString* const kPlace = @"/var/mobile/Media/PhotoFolder"; // not for the App: KernelFiles::resolve
static NSString* const kName = @"com.apple.ipaworkbench.photofolder"; // PHOTO_FOLDER of build_scene_host.py: assetsd keeps it with what comes from here

// Of PhotoKit in 21D61, not in its headers.
@interface PHAssetDeleteOptions : NSObject
@property int64_t expungeSource;
@end
@interface PHAssetChangeRequest (IPA)
+ (void)expungeAssets:(NSArray<PHAsset*>*)assets deleteOptions:(PHAssetDeleteOptions*)options;
@end
@interface PHAssetCurationProperties : NSObject
@property(readonly) NSString* importedByBundleIdentifier;
@end
@interface PHAsset (IPA)
@property(readonly) BOOL isTrashed;
@property(readonly) NSDate* trashedDate;
@property(readonly) PHAssetCurationProperties* curationProperties;
@end
@interface PHFetchOptions (IPA)
@property BOOL includeTrashedAssets;
@end

@interface IPAFile : NSObject
@property(copy) NSString* name; // below the folder
@property uint64_t size;
@property int64_t modified; // nanoseconds since 1970
@property BOOL video;
@property(copy) NSString* asset; // localIdentifier, nil when the library did not take it
@property(copy) NSArray<NSString*>* older; // what had its name before and is to leave once this one is in the library
@property(copy) NSArray<NSString*>* coming; // what assetsd was asked to make of it, without an answer: see begin_again
@property BOOL saved;                      // by the App
@property BOOL trying;                     // it was on its way into the library when this was written down
@property uint32_t tries;                  // that failed
@end
@implementation IPAFile
- (instancetype)init {
    if ((self = [super init])) _older = _coming = @[];
    return self;
}
- (NSArray<NSString*>*)assets {
    NSArray<NSString*>* others = [self.older arrayByAddingObjectsFromArray:self.coming];
    return self.asset ? [others arrayByAddingObject:self.asset] : others;
}
- (BOOL)sameAs:(IPAFile*)other { return self.size == other.size && self.modified == other.modified; }
// Drives with FAT keep the time of day of the PC, in steps of two seconds: it moves when the clocks change, by hours or
// quarters of them.
- (BOOL)aboutSameAs:(IPAFile*)other {
    const int64_t second = 1000000000, apart = llabs(self.modified - other.modified), rest = apart % (900 * second);
    return self.size == other.size && apart <= 26 * 3600 * second && (rest <= 2 * second || rest >= 898 * second);
}
@end

// A folder of the PC and what of it is in the library.
@interface IPAFolder : NSObject
@property uint64_t place;
@property(readonly) NSMutableDictionary<NSString*, IPAFile*>* files; // by name
@end
@implementation IPAFolder
- (instancetype)init {
    if ((self = [super init])) _files = [NSMutableDictionary dictionary];
    return self;
}
@end

@interface IPAPhotoFolder : NSObject <PHPhotoLibraryChangeObserver>
@end

@implementation IPAPhotoFolder {
    dispatch_queue_t _queue;
    dispatch_source_t _again;
    mach_port_t _changed;
    NSMutableData* _list;                                 // room for the next one
    NSMutableDictionary<NSString*, IPAFolder*>* _folders; // by number
    NSMutableDictionary<NSString*, IPAFile*>* _known;     // those of the folder that is there now
    NSMutableSet<NSString*>* _tried;                      // files, in this run
    NSMutableSet<NSString*>* _notSaved;                   // assets that could not be written to the PC, in this run
    NSMutableSet<NSString*>* _notRemoved;                 // and those that the library did not let go
    BOOL _looked;                                         // the whole folder, in this run
    BOOL _busy;                                           // somebody else has a file open
    BOOL _waiting;                                        // to look at it again
    unsigned _waits;
}

// --- Of the PC ---------------------------------------------------------------------------------------------------
static NSMutableArray<IPAFile*>* records(const uint8_t* at, const uint8_t* end) {
    NSMutableArray<IPAFile*>* files = [NSMutableArray array];
    while (at + sizeof(IPAPhotoFile) <= end) {
        IPAPhotoFile head;
        memcpy(&head, at, sizeof head);
        at += sizeof head;
        IPAFile* file = [IPAFile new];
        file.name = [[NSString alloc] initWithBytes:at length:head.name_bytes encoding:NSUTF8StringEncoding];
        file.size = head.size;
        file.modified = head.modified;
        file.video = head.kind == IPAPhotoVideo;
        if (file.name) [files addObject:file];
        at += (head.name_bytes + 7) & ~7u;
    }
    return files;
}

// Nil when the folder is not there. The newest file is the first one.
- (NSArray<IPAFile*>*)files:(IPAPhotoList*)head {
    if (!_list) _list = [NSMutableData dataWithLength:1 << 20];
    for (;;) {
        const uint64_t size = ipa_host(IPAPhotoFiles, (uintptr_t)_list.mutableBytes, _list.length, _changed);
        if (!size) return nil;
        if (size <= _list.length) {
            memcpy(head, _list.bytes, sizeof *head);
            return records((const uint8_t*)_list.bytes + sizeof *head, (const uint8_t*)_list.bytes + size);
        }
        _list.length = size + (size >> 2);
    }
}

static BOOL gone(NSString* name) {
    NSData* text = [name dataUsingEncoding:NSUTF8StringEncoding];
    return ipa_host(IPAPhotoGone, (uintptr_t)text.bytes, text.length, 0) == 1;
}

// Gives every piece of a file to `take` until that says no. ESTALE when it is another one than in the list by now.
static int64_t read_file(IPAFile* file, BOOL (^take)(const void* bytes, size_t count, uint64_t offset)) {
    NSData* name = [file.name dataUsingEncoding:NSUTF8StringEncoding];
    NSMutableData* piece = [NSMutableData dataWithLength:(NSUInteger)MIN(MAX(file.size, 1ull), 4ull << 20)];
    IPAPhotoBlock block = {(uintptr_t)name.bytes, (uint32_t)name.length, 0, file.size, file.modified, 0, (uintptr_t)piece.mutableBytes, piece.length};
    int64_t got;
    while ((got = (int64_t)ipa_host(IPAPhotoRead, (uintptr_t)&block, sizeof block, 0)) > 0) {
        if (!take(piece.bytes, (size_t)got, block.offset)) {
            block.offset = file.size; // its end: the PC closes it, and others may write it again
            ipa_host(IPAPhotoRead, (uintptr_t)&block, sizeof block, 0);
            return -ECANCELED;
        }
        block.offset += (uint64_t)got;
        if (block.offset == file.size) return 0;
    }
    return got ?: -EIO;
}

- (BOOL)copy:(IPAFile*)file to:(NSURL*)place {
    FILE* out = fopen(place.fileSystemRepresentation, "wb");
    if (!out) return NO;
    const int64_t error = read_file(file, ^(const void* bytes, size_t count, uint64_t offset) { return (BOOL)(fwrite(bytes, 1, count, out) == count); });
    if (error == -EACCES) _busy = YES;
    const BOOL whole = !fclose(out) && !error;
    const struct timeval time = {file.modified / 1000000000, (suseconds_t)(file.modified % 1000000000 / 1000)}, both[2] = {time, time};
    if (whole) utimes(place.fileSystemRepresentation, both);
    else unlink(place.fileSystemRepresentation);
    return whole;
}

// assetsd takes a file by its name. A file that is no picture would be an empty place in the App.
static BOOL sound(NSURL* place, BOOL video) {
    if (video) return [AVURLAsset URLAssetWithURL:place options:nil].playable;
    CGImageSourceRef source = CGImageSourceCreateWithURL((__bridge CFURLRef)place, NULL);
    NSDictionary* about = source ? CFBridgingRelease(CGImageSourceCopyPropertiesAtIndex(source, 0, NULL)) : nil; // the source itself goes by the name
    if (source) CFRelease(source);
    return [about[(id)kCGImagePropertyPixelWidth] intValue] > 0;
}

// --- What belongs together ---------------------------------------------------------------------------------------
static const char kClosed[] = "/var/mobile/Media/PhotoFolder/closed"; // the last run was told to end

static void end(int signal) {
    close(open(kClosed, O_CREAT | O_WRONLY, 0644));
    _exit(0);
}

- (NSString*)store { return [kPlace stringByAppendingPathComponent:@"files.plist"]; }

- (void)load {
    _folders = [NSMutableDictionary dictionary];
    const BOOL closed = !unlink(kClosed);
    NSDictionary* saved = [NSDictionary dictionaryWithContentsOfFile:self.store];
    [saved enumerateKeysAndObjectsUsingBlock:^(NSString* number, NSDictionary* each, BOOL* stop) {
        NSDictionary* files = [each isKindOfClass:NSDictionary.class] ? each[@"files"] : nil;
        if (![files isKindOfClass:NSDictionary.class]) return;
        NSDictionary* coming = [each[@"coming"] isKindOfClass:NSDictionary.class] ? each[@"coming"] : nil;
        IPAFolder* folder = [IPAFolder new];
        folder.place = [each[@"place"] unsignedLongLongValue];
        [files enumerateKeysAndObjectsUsingBlock:^(NSString* name, NSArray* values, BOOL* end) {
            if (![values isKindOfClass:NSArray.class] || values.count != 8 || ![values[6] isKindOfClass:NSArray.class]) return;
            IPAFile* file = [IPAFile new];
            file.name = name;
            file.size = [values[0] unsignedLongLongValue];
            file.modified = [values[1] longLongValue];
            file.video = [values[2] boolValue];
            file.asset = [values[3] length] ? values[3] : nil;
            file.saved = [values[4] boolValue];
            file.tries = [values[5] unsignedIntValue];
            file.older = values[6];
            if ([coming[name] isKindOfClass:NSArray.class]) file.coming = coming[name];
            // A service that did not survive it counts as a try. An App that was closed meanwhile does not.
            if ([values[7] boolValue] && !closed) ++file.tries;
            folder.files[name] = file;
        }];
        self->_folders[number] = folder;
    }];
}

- (void)save {
    NSMutableDictionary* all = [NSMutableDictionary dictionary];
    [_folders enumerateKeysAndObjectsUsingBlock:^(NSString* number, IPAFolder* folder, BOOL* stop) {
        NSMutableDictionary *files = [NSMutableDictionary dictionaryWithCapacity:folder.files.count], *coming = [NSMutableDictionary dictionary];
        [folder.files enumerateKeysAndObjectsUsingBlock:^(NSString* name, IPAFile* file, BOOL* end) {
            files[name] = @[ @(file.size), @(file.modified), @(file.video), file.asset ?: @"", @(file.saved), @(file.tries), file.older, @(file.trying) ];
            if (file.coming.count) coming[name] = file.coming;
        }];
        if (files.count) all[number] = @{@"place" : @(folder.place), @"files" : files, @"coming" : coming};
    }];
    NSData* data = [NSPropertyListSerialization dataWithPropertyList:all format:NSPropertyListBinaryFormat_v1_0 options:0 error:NULL];
    if (![data writeToFile:self.store atomically:YES]) fprintf(stderr, "[photos] what is in the library cannot be written down\n");
}

// --- Of the library ----------------------------------------------------------------------------------------------
static PHAssetResource* original(PHAsset* asset) {
    const PHAssetResourceType wanted = asset.mediaType == PHAssetMediaTypeVideo ? PHAssetResourceTypeVideo : PHAssetResourceTypePhoto;
    for (PHAssetResource* resource in [PHAssetResource assetResourcesForAsset:asset])
        if (resource.type == wanted) return resource;
    return nil;
}

static NSURL* file_of(PHAsset* asset) { return [original(asset) valueForKey:@"privateFileURL"]; }

// An asset that assetsd made while it could not ask what kind of file it has (begin_again): there is little but its date.
static BOOL hollow(PHAsset* asset) { return asset.mediaType == PHAssetMediaTypeUnknown && ![PHAssetResource assetResourcesForAsset:asset].count; }

static int64_t size_of(PHAsset* asset) {
    struct stat about;
    NSURL* place = file_of(asset);
    return place && !stat(place.fileSystemRepresentation, &about) ? about.st_size : -1;
}

// Whether the library has the very bytes of a file.
typedef enum { IPAOther, IPASame, IPAUnreadable } IPAContent;
- (IPAContent)content:(IPAFile*)file in:(PHAsset*)asset {
    NSURL* place = file_of(asset);
    NSData* data = place ? [NSData dataWithContentsOfURL:place options:NSDataReadingMappedAlways error:NULL] : nil;
    if (data.length != file.size) return IPAOther;
    const int64_t error = read_file(file, ^(const void* bytes, size_t count, uint64_t offset) { return (BOOL)!memcmp((const uint8_t*)data.bytes + offset, bytes, count); });
    if (error == -EACCES) _busy = YES;
    return !error ? IPASame : error == -ECANCELED ? IPAOther : IPAUnreadable;
}

// For good: the library is what the user sees of the folder, and iOS has no Photos App here to look into the trash with.
// assetsd lets only a client do it that is entitled and named com.apple.*, and that gives a source (0x19f032ff4 and
// 0x19efb6d98 in 21D61); build_scene_host.py signs this one so, because it is in the place of the Photos App.
static BOOL remove_assets(NSArray<PHAsset*>* assets) {
    if (!assets.count) return YES;
    PHAssetDeleteOptions* options = [NSClassFromString(@"PHAssetDeleteOptions") new];
    options.expungeSource = 1;
    NSError* error = nil;
    if ([PHPhotoLibrary.sharedPhotoLibrary performChangesAndWait:^{ [PHAssetChangeRequest expungeAssets:assets deleteOptions:options]; } error:&error]) return YES;
    fprintf(stderr, "[photos] %lu files that are gone stay in the library: %s %ld %s\n", (unsigned long)assets.count, error.domain.UTF8String, (long)error.code,
            error.userInfo.description.UTF8String ?: "");
    return NO;
}

// Makes assets of files. NO when there are none.
- (BOOL)add:(NSArray<IPAFile*>*)files from:(NSArray<NSURL*>*)places error:(NSError**)error {
    NSMutableArray<NSString*>* names = [NSMutableArray array];
    [PHPhotoLibrary.sharedPhotoLibrary performChangesAndWait:^{
        [files enumerateObjectsUsingBlock:^(IPAFile* file, NSUInteger i, BOOL* stop) {
            PHAssetCreationRequest* request = [PHAssetCreationRequest creationRequestForAsset];
            PHAssetResourceCreationOptions* options = [PHAssetResourceCreationOptions new];
            options.originalFilename = file.name.lastPathComponent;
            options.shouldMoveFile = YES;
            [request addResourceWithType:file.video ? PHAssetResourceTypeVideo : PHAssetResourceTypePhoto fileURL:places[i] options:options];
            [names addObject:request.placeholderForCreatedAsset.localIdentifier ?: @""];
            file.coming = [file.coming arrayByAddingObject:names[i]];
        }];
        [self save]; // assetsd gets them after this block, and may be the last one that knows of them
    } error:error];
    // What counts is what is there: assetsd may have ended after it had taken them, and before it said so.
    NSMutableDictionary<NSString*, PHAsset*>* made = [NSMutableDictionary dictionary];
    for (PHAsset* asset in [PHAsset fetchAssetsWithLocalIdentifiers:names options:nil]) made[asset.localIdentifier] = asset;
    if (!made.count) return NO;
    [files enumerateObjectsUsingBlock:^(IPAFile* file, NSUInteger i, BOOL* stop) {
        PHAsset* asset = made[names[i]];
        file.trying = NO;
        if (!asset || hollow(asset)) {
            ++file.tries;
            fprintf(stderr, "[photos] the library has made nothing of a .%s\n", file.name.pathExtension.UTF8String);
            return;
        }
        file.asset = names[i];
        file.tries = 0;
        file.older = [file.older arrayByAddingObjectsFromArray:[file.coming filteredArrayUsingPredicate:[NSPredicate predicateWithFormat:@"SELF != %@", names[i]]]];
        file.coming = @[];
    }];
    return YES;
}

- (void)import:(NSArray<IPAFile*>*)wanted {
    NSURL* folder = [NSURL fileURLWithPath:[kPlace stringByAppendingPathComponent:@"incoming"] isDirectory:YES];
    NSUInteger done = 0;
    while (done < wanted.count) @autoreleasepool {
        [NSFileManager.defaultManager removeItemAtURL:folder error:NULL];
        [NSFileManager.defaultManager createDirectoryAtURL:folder withIntermediateDirectories:YES attributes:nil error:NULL];
        NSMutableArray<IPAFile*>* files = [NSMutableArray array];
        NSMutableArray<NSURL*>* places = [NSMutableArray array];
        uint64_t bytes = 0;
        BOOL alone = NO; // one that failed before
        for (; done < wanted.count && !alone && files.count < kBatchFiles && (!bytes || bytes + wanted[done].size <= kBatchBytes); ++done) {
            IPAFile* file = wanted[done];
            if (file.tries && files.count) break;
            NSString* name = [NSString stringWithFormat:@"%lu.%@", (unsigned long)files.count, file.name.pathExtension.lowercaseString];
            // The extension that a browser on Windows gives to a JPEG; the type library of iOS does not have it.
            if ([name.pathExtension isEqual:@"jfif"]) name = [name.stringByDeletingPathExtension stringByAppendingPathExtension:@"jpg"];
            NSURL* place = [folder URLByAppendingPathComponent:name];
            if (![self copy:file to:place]) continue; // still being written, or gone
            alone = file.tries != 0;
            [_tried addObject:file.name];
            _known[file.name] = file;
            file.trying = YES;
            [files addObject:file];
            [places addObject:place];
            bytes += file.size;
        }
        if (files.count) [self save]; // from here on a file may end this process, or a service
        for (NSUInteger i = files.count; i--;) {
            IPAFile* file = files[i];
            if (sound(places[i], file.video)) continue;
            fprintf(stderr, "[photos] a .%s is no %s that iOS can read\n", file.name.pathExtension.UTF8String, file.video ? "video" : "picture");
            file.trying = NO;
            file.tries = file.video ? file.tries + 1 : kMostTries; // not again until it changes
            [NSFileManager.defaultManager removeItemAtURL:places[i] error:NULL];
            [files removeObjectAtIndex:i];
            [places removeObjectAtIndex:i];
        }
        NSError* error = nil;
        if (files.count && ![self add:files from:places error:&error]) {
            // One of them is not what its name says. Then each on its own.
            [files enumerateObjectsUsingBlock:^(IPAFile* file, NSUInteger i, BOOL* stop) {
                NSError* why = nil;
                if (![NSFileManager.defaultManager fileExistsAtPath:places[i].path]) [self copy:file to:places[i]];
                if ([self add:@[ file ] from:@[ places[i] ] error:&why]) return;
                file.trying = NO;
                ++file.tries;
                fprintf(stderr, "[photos] the library did not take a .%s: %s %ld\n", file.name.pathExtension.UTF8String, why.domain.UTF8String, (long)why.code);
            }];
        }
        [self save];
        ipa_host(IPAPhotoProgress, done, wanted.count, 0);
    }
    [NSFileManager.defaultManager removeItemAtURL:folder error:NULL];
}

- (BOOL)export:(PHAsset*)asset {
    PHAssetResource* resource = original(asset);
    if (!resource) return NO;
    // An App may give any name, or one without an extension.
    NSString* proper = resource.originalFilename.length ? resource.originalFilename : @"Photo";
    NSString* extension = [UTType typeWithIdentifier:resource.uniformTypeIdentifier].preferredFilenameExtension;
    int64_t number = -EFTYPE;
    for (NSString* each in @[ proper, extension ? [proper stringByAppendingPathExtension:extension] : proper ]) {
        if (number != -EFTYPE) break;
        NSData* name = [each dataUsingEncoding:NSUTF8StringEncoding];
        const IPAPhotoNew file = {.step = IPAPhotoBegin, .name = (uintptr_t)name.bytes, .name_bytes = (uint32_t)name.length};
        number = (int64_t)ipa_host(IPAPhotoSave, (uintptr_t)&file, sizeof file, 0);
    }
    if (number < 0) {
        fprintf(stderr, "[photos] a .%s of the App cannot be written to the PC: %lld\n", (extension ?: proper.pathExtension).UTF8String, number);
        return NO;
    }
    __block int64_t failed = 0;
    __block uint64_t moved = 0;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    const PHAssetResourceDataRequestID request = [PHAssetResourceManager.defaultManager requestDataForAssetResource:resource options:nil dataReceivedHandler:^(NSData* data) {
        [data enumerateByteRangesUsingBlock:^(const void* bytes, NSRange range, BOOL* stop) {
            for (NSUInteger at = 0; at < range.length && !failed;) {
                const NSUInteger count = MIN(range.length - at, (NSUInteger)4 << 20);
                const IPAPhotoNew piece = {.step = IPAPhotoWrite, .file = (uint32_t)number, .bytes = (uintptr_t)bytes + at, .count = count};
                const int64_t put = (int64_t)ipa_host(IPAPhotoSave, (uintptr_t)&piece, sizeof piece, 0);
                if (put < 0) failed = put;
                at += count;
                moved += count;
            }
        }];
    } completionHandler:^(NSError* error) {
        if (error && !failed) failed = -EIO;
        dispatch_semaphore_signal(done);
    }];
    for (uint64_t before = UINT64_MAX; dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 60 * (int64_t)NSEC_PER_SEC));) {
        if (moved != before) { before = moved; continue; }
        failed = -ETIMEDOUT; // the service is gone
        [PHAssetResourceManager.defaultManager cancelDataRequest:request];
        break;
    }
    uint8_t record[2048];
    const NSTimeInterval when = (asset.creationDate ?: NSDate.date).timeIntervalSince1970;
    IPAPhotoNew end = {.step = failed ? IPAPhotoDrop : IPAPhotoKeep, .file = (uint32_t)number, .bytes = (uintptr_t)record, .count = sizeof record,
                       .modified = (int64_t)(when * 1e6) * 1000};
    const int64_t size = (int64_t)ipa_host(IPAPhotoSave, (uintptr_t)&end, sizeof end, 0);
    IPAFile* saved = failed || size <= 0 ? nil : records(record, record + size).firstObject;
    if (!saved) {
        fprintf(stderr, "[photos] a picture of the App cannot be written to the PC: %lld\n", failed ?: size);
        return NO;
    }
    saved.asset = asset.localIdentifier;
    saved.saved = YES;
    _known[saved.name] = saved;
    [self save];
    return YES;
}

// --- Both together -----------------------------------------------------------------------------------------------
// "IMG_0001 (2).JPG" is what IMG_0001.JPG becomes beside another one of that name (host_names.cpp).
static NSString* proper_name(NSString* name) {
    NSString* stem = name.lastPathComponent.stringByDeletingPathExtension;
    NSRange number = [stem rangeOfString:@" \\([0-9]+\\)$" options:NSRegularExpressionSearch];
    if (number.length) stem = [stem substringToIndex:number.location];
    return [stem stringByAppendingPathExtension:name.pathExtension].lowercaseString;
}

// For good, those that are in the library and may leave it. `assets` is what is there, by its identifier.
- (NSUInteger)remove:(NSArray<NSString*>*)names from:(NSMutableDictionary<NSString*, PHAsset*>*)assets {
    NSMutableArray<PHAsset*>* leaving = [NSMutableArray array];
    for (NSString* name in names)
        if (assets[name] && ![_notRemoved containsObject:name]) [leaving addObject:assets[name]];
    NSArray<NSString*>* gone = [leaving valueForKey:@"localIdentifier"];
    if (!remove_assets(leaving)) {
        [_notRemoved addObjectsFromArray:gone]; // to ask again would not help
        return 0;
    }
    [assets removeObjectsForKeys:gone];
    return gone.count;
}

// Files that were on their way into the library when the last run ended come in again, whatever became of them. When the
// App has left, the services get SIGTERM and three seconds, as from launchd. assetsd ends what it is doing in that time, but
// the scene host is gone, and with it com.apple.lsd.mapdb: for the files that are left it finds no uniform type, takes them
// for something unknown (-[PLManagedAsset updateAssetKindFromUniformTypeIdentifier] 0x19f395f20 in 21D61), without a size
// or a resource, and commits that. It stays so when assetsd runs again. This job has ended by then, but it has written down
// which ones it had asked for: only those leave, and hollow ones that assetsd has from this job. Never what an App has saved,
// not even when that is hollow. NO when nothing had been written down.
- (BOOL)begin_again:(NSMutableDictionary<NSString*, PHAsset*>*)assets {
    NSMutableArray<IPAFile*>* files = [NSMutableArray array];
    NSMutableDictionary<NSString*, PHAsset*>* own = [assets mutableCopy];
    for (IPAFolder* each in _folders.allValues)
        for (IPAFile* file in each.files.allValues) {
            if (file.coming.count) [files addObject:file];
            [own removeObjectsForKeys:file.assets];
        }
    NSMutableArray<NSString*>* leaving = [[files valueForKeyPath:@"@unionOfArrays.coming"] mutableCopy];
    // Those of versions that did not write it down.
    for (PHAsset* asset in own.allValues)
        if (hollow(asset) && [asset.curationProperties.importedByBundleIdentifier isEqual:kName]) [leaving addObject:asset.localIdentifier];
    const NSUInteger away = [self remove:leaving from:assets];
    if (away) fprintf(stderr, "[photos] %lu that were not finished begin again\n", (unsigned long)away);
    for (IPAFile* file in files) {
        file.older = [file.older arrayByAddingObjectsFromArray:[file.coming filteredArrayUsingPredicate:[NSPredicate predicateWithBlock:^BOOL(NSString* name, NSDictionary* bindings) {
            return assets[name] != nil; // the library did not let it go
        }]]];
        file.coming = @[];
    }
    return files.count != 0;
}

- (void)compare {
    _busy = NO;
    IPAPhotoList head;
    NSArray<IPAFile*>* files = [self files:&head];
    if (!files || PHPhotoLibrary.sharedPhotoLibrary.unavailabilityReason) return; // a drive that is not connected takes nothing away
    NSMutableString* number = [NSMutableString string];
    for (unsigned i = 0; i < sizeof head.folder; ++i) [number appendFormat:@"%02x", head.folder[i]];
    IPAFolder* folder = _folders[number];
    if (!folder) _folders[number] = folder = [IPAFolder new];
    __block BOOL changed = folder.place != head.place;
    folder.place = head.place;
    _known = folder.files;
    NSMutableDictionary<NSString*, PHAsset*>* assets = [NSMutableDictionary dictionary];
    for (PHAsset* asset in [PHAsset fetchAssetsWithOptions:nil]) assets[asset.localIdentifier] = asset;
    if (head.import && [self begin_again:assets]) changed = YES; // an App that may only add would not get them back

    // `fresh` are the files that are not known, or not with this content; `was` what is known of files that are not as
    // they were: no file has the name any more, or one that is in `fresh`.
    NSMutableDictionary<NSString*, IPAFile*>* was = [_known mutableCopy];
    NSMutableDictionary<NSString*, IPAFile*>* fresh = [NSMutableDictionary dictionary];
    NSCountedSet<NSNumber*>* sizes = [NSCountedSet setWithArray:[_known.allValues valueForKey:@"size"]];
    for (IPAFile* file in files) {
        IPAFile* known = _known[file.name];
        BOOL same = known && [known sameAs:file];
        if (known && !same) {
            PHAsset* asset = known.asset ? assets[known.asset] : nil;
            // Of several with one size, made one after the other, another one may have this name by now.
            IPAContent content = [known aboutSameAs:file] && [sizes countForObject:@(file.size)] == 1 ? IPASame : IPAOther;
            if (content != IPASame && known.asset && known.size == file.size) content = asset ? [self content:file in:asset] : IPASame;
            same = content != IPAOther;
            if (content == IPASame) {
                known.modified = file.modified;
                changed = YES;
            }
        }
        if (same) [was removeObjectForKey:file.name];
        else fresh[file.name] = file;
    }
    // The list leaves out what cannot be read now. A file is gone only when it is looked for and not found, or when the
    // list has its name in other letters: Windows finds a.jpg when it is A.JPG.
    NSSet<NSString*>* letters = [NSSet setWithArray:[files valueForKeyPath:@"name.lowercaseString"]];
    for (IPAFile* old in was.allValues)
        if (!fresh[old.name] && ![letters containsObject:old.name.lowercaseString] && !gone(old.name)) [was removeObjectForKey:old.name];

    // What no file belongs to.
    NSMutableDictionary<NSString*, PHAsset*>* own = [assets mutableCopy];
    for (IPAFolder* each in _folders.allValues)
        for (IPAFile* file in each.files.allValues) [own removeObjectsForKeys:file.assets];
    // Another name for a file, or another place in the folder; and the same file in another folder, which is a copy of it.
    NSMutableDictionary<NSNumber*, NSMutableArray<IPAFile*>*>* by_size = [NSMutableDictionary dictionary];
    for (IPAFile* file in fresh.allValues) {
        if (!by_size[@(file.size)]) by_size[@(file.size)] = [NSMutableArray array];
        [by_size[@(file.size)] addObject:file];
    }
    void (^become)(IPAFile*, IPAFile*) = ^(IPAFile* old, IPAFile* file) {
        file.asset = old.asset;
        file.older = old.older;
        file.coming = old.coming;
        file.saved = old.saved;
        file.tries = [file.name.pathExtension caseInsensitiveCompare:old.name.pathExtension] ? 0 : old.tries;
        self->_known[file.name] = file;
        [fresh removeObjectForKey:file.name];
        [by_size[@(file.size)] removeObject:file];
        changed = YES;
    };
    for (IPAFile* old in was.allValues) {
        NSMutableArray<IPAFile*>* alike = [NSMutableArray array];
        for (IPAFile* file in by_size[@(old.size)])
            if ([old sameAs:file]) [alike addObject:file];
        IPAFile* found = alike.firstObject;
        PHAsset* asset = old.asset ? assets[old.asset] : nil;
        if (alike.count > 1 && asset) {
            found = nil;
            BOOL unreadable = NO;
            for (IPAFile* file in alike) {
                const IPAContent content = [self content:file in:asset];
                unreadable |= content == IPAUnreadable;
                if (content != IPASame) continue;
                found = file;
                break;
            }
            if (!found && unreadable) [was removeObjectForKey:old.name]; // until somebody can tell
        }
        if (!found) continue;
        if (_known[old.name] == old) [_known removeObjectForKey:old.name];
        [was removeObjectForKey:old.name];
        become(old, found);
    }
    NSMutableArray<IPAFile*>* leaving = [NSMutableArray array];
    for (IPAFolder* each in _folders.allValues) {
        if (each == folder) continue;
        for (IPAFile* old in each.files.allValues) {
            BOOL copied = NO;
            for (IPAFile* file in by_size[@(old.size)].copy) {
                if (![old aboutSameAs:file] || ![old.name.lastPathComponent isEqual:file.name.lastPathComponent]) continue;
                become(old, file);
                copied = YES;
                break;
            }
            if (copied) [each.files removeObjectForKey:old.name];
            // The user has chosen another folder: the App sees that one. What it saved itself stays with it.
            else if (each.place != folder.place && !old.saved && [old.assets firstObjectCommonWithArray:assets.allKeys]) [leaving addObject:old];
        }
    }
    for (IPAFile* old in was.allValues) {
        IPAFile* now = fresh[old.name] ?: _known[old.name];
        if (now == old) [leaving addObject:old]; // no file has its name
        else if (fresh[old.name] && !head.import) [fresh removeObjectForKey:old.name]; // nothing would come in its place
        else now.older = [now.older arrayByAddingObjectsFromArray:old.assets];
    }

    // What is not on the PC any more. An App that may only add would not get it back: then all of it stays.
    if (!head.import) [leaving removeAllObjects];
    // Written down before: this may end between the two, and an asset that is missing is one that the App has deleted.
    for (IPAFile* old in leaving) {
        old.older = old.assets;
        old.asset = nil;
    }
    if (leaving.count) [self save];
    NSUInteger away = [self remove:[leaving valueForKeyPath:@"@unionOfArrays.older"] from:assets];
    for (IPAFile* old in leaving) {
        NSMutableArray<NSString*>* left = [old.older mutableCopy];
        for (NSString* name in old.older)
            if (!assets[name]) [left removeObject:name];
        old.asset = left.lastObject; // the library did not let it go
        if (left.count) [left removeLastObject];
        old.older = left;
        changed = YES;
        if (old.asset) continue;
        for (IPAFolder* each in _folders.allValues)
            if (each.files[old.name] == old) [each.files removeObjectForKey:old.name];
    }

    // The last run may have ended between the two: the file is there, and the asset, but not that they are the same.
    NSMutableSet<NSString*>* later = [NSMutableSet set];
    NSMutableArray<IPAFile*>* loose = [fresh.allValues mutableCopy];
    for (IPAFile* file in _known.allValues)
        if (!file.asset && !fresh[file.name]) [loose addObject:file];
    if (loose.count)
        for (PHAsset* asset in own.allValues) {
            const int64_t size = size_of(asset);
            if (size < 0) continue;
            NSString* name = proper_name(original(asset).originalFilename);
            NSArray<IPAFile*>* alike = [loose filteredArrayUsingPredicate:[NSPredicate predicateWithBlock:^BOOL(IPAFile* file, NSDictionary* bindings) {
                return file.size == (uint64_t)size;
            }]];
            // The PC may have given it another name (IPAPhotoSave), but look first at the one that has the same.
            alike = [alike sortedArrayUsingComparator:^(IPAFile* a, IPAFile* b) {
                return [@([proper_name(b.name) isEqual:name]) compare:@([proper_name(a.name) isEqual:name])];
            }];
            for (IPAFile* file in alike) {
                const IPAContent content = [self content:file in:asset];
                if (content == IPAOther) continue;
                [own removeObjectForKey:asset.localIdentifier];
                [loose removeObject:file];
                if (content == IPASame) {
                    file.asset = asset.localIdentifier;
                    file.tries = 0;
                    file.saved |= fresh[file.name] != nil; // what comes from the folder is known before it is in the library
                    _known[file.name] = file;
                    changed = YES;
                } else [later addObject:file.name]; // neither of them until somebody can tell
                [fresh removeObjectForKey:file.name];
                break;
            }
        }
    if (changed) [self save];

    // assetsd moves a file to DCIM before it commits. When everything was stopped in between, its next run finds a file that
    // it does not know and makes an asset of it, a while after begin_again has looked for that and the file has come in once
    // more. What it has written on the file says that it came from here, or nothing at all: then it has only the name that
    // it got in DCIM, and counts when it has the very bytes of a file that is in the library. An App has its name on what
    // it saves.
    NSMutableArray<NSString*>* twice = [NSMutableArray array];
    for (PHAsset* asset in own.allValues) {
        NSString* by = asset.curationProperties.importedByBundleIdentifier;
        IPAContent content = [by isEqual:kName] ? IPASame : IPAOther;
        if (!by.length && [original(asset).originalFilename isEqual:[asset valueForKey:@"filename"]]) {
            const int64_t size = size_of(asset);
            for (IPAFile* file in _known.allValues) {
                if (size < 0 || file.size != (uint64_t)size || !file.asset || !assets[file.asset]) continue;
                if ((content = [self content:file in:asset]) != IPAOther) break;
            }
        }
        if (content == IPAOther) continue;
        [own removeObjectForKey:asset.localIdentifier];
        if (content == IPASame) [twice addObject:asset.localIdentifier];
    }
    if (head.import) away += [self remove:twice from:assets];

    NSUInteger saved = 0;
    for (PHAsset* asset in own.allValues) {
        if ([_notSaved containsObject:asset.localIdentifier]) continue;
        if ([self export:asset]) ++saved;
        else [_notSaved addObject:asset.localIdentifier]; // in this run: to write it again and again would not help
    }

    struct statfs disk = {0};
    const uint64_t available = statfs("/private/var/mobile", &disk) ? 0 : disk.f_bavail * (uint64_t)disk.f_bsize;
    uint64_t room = available > kKeepFree ? available - kKeepFree : 0, bytes = 0;
    NSUInteger count = 0, left = 0;
    NSMutableArray<IPAFile*>* wanted = [NSMutableArray array];
    for (IPAFile* file in files) { // the ones that are there count too
        if (!head.import || count == kMostFiles) break;
        if ([later containsObject:file.name]) continue;
        IPAFile* known = fresh[file.name] ? nil : _known[file.name];
        const BOOL again = known && !known.asset && known.tries < kMostTries && ![_tried containsObject:file.name];
        const BOOL here = known && !again;
        if (file.size > kLargestFile || bytes + file.size > kMostBytes || (!here && file.size > room)) {
            left += !here;
            continue;
        }
        ++count;
        bytes += file.size;
        if (here || (!known && !fresh[file.name])) continue;
        room -= file.size;
        [wanted addObject:again ? known : file];
    }
    if (left) fprintf(stderr, "[photos] %lu files are too large for the library\n", (unsigned long)left);
    if (wanted.count) ipa_host(IPAPhotoProgress, 0, wanted.count, 0);
    [self import:wanted];

    // The new content of a file is there; now the old one may leave.
    NSMutableArray<NSString*>* replaced = [NSMutableArray array];
    for (IPAFile* file in _known.allValues)
        if (file.asset) [replaced addObjectsFromArray:file.older];
    if (head.import && replaced.count) {
        away += [self remove:replaced from:assets];
        for (IPAFile* file in _known.allValues)
            if (file.asset) file.older = [file.older filteredArrayUsingPredicate:[NSPredicate predicateWithBlock:^BOOL(NSString* old, NSDictionary* bindings) { return assets[old] != nil; }]];
        [self save];
    }
    if (!_looked || away || saved || wanted.count)
        fprintf(stderr, "[photos] from the folder %lu, to the folder %lu, taken away %lu\n", (unsigned long)wanted.count, (unsigned long)saved, (unsigned long)away);
    _looked = YES;
    // Nothing tells when somebody closes a file.
    if (!_busy) _waits = 0;
    else if (!_waiting) {
        _waiting = YES;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(3 << MIN(_waits++, 5u)) * (int64_t)NSEC_PER_SEC), _queue, ^{
            self->_waiting = NO;
            dispatch_source_merge_data(self->_again, 1);
        });
    }
}

// Then the user is not to wait any longer, whatever came of it.
- (void)look {
    @autoreleasepool { [self compare]; }
    ipa_host(IPAPhotoProgress, 0, 0, 0);
}

// iOS empties its trash of what was deleted 30 days ago; the jobs that do it are not run here.
static void empty_trash(void) {
    PHFetchOptions* options = [PHFetchOptions new];
    options.includeTrashedAssets = YES;
    NSMutableArray<PHAsset*>* old = [NSMutableArray array];
    for (PHAsset* asset in [PHAsset fetchAssetsWithOptions:options])
        if (asset.isTrashed && asset.trashedDate && asset.trashedDate.timeIntervalSinceNow < -30 * 86400) [old addObject:asset];
    remove_assets(old);
}

- (void)start {
    _queue = dispatch_queue_create("photo folder", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INITIATED, 0));
    _again = dispatch_source_create(DISPATCH_SOURCE_TYPE_DATA_OR, 0, 0, _queue);
    dispatch_source_set_event_handler(_again, ^{ [self look]; });
    dispatch_async(_queue, ^{
        self->_changed = ipa_host_port(self->_queue, ^{ dispatch_source_merge_data(self->_again, 1); });
        self->_tried = [NSMutableSet set];
        self->_notSaved = [NSMutableSet set];
        self->_notRemoved = [NSMutableSet set];
        [NSFileManager.defaultManager createDirectoryAtPath:kPlace withIntermediateDirectories:YES attributes:nil error:NULL];
        [self load];
        [self look];
        // The first comparison is what a user may be waiting for. The ones that follow a change are not.
        dispatch_set_target_queue(self->_queue, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
        dispatch_resume(self->_again);
        [PHPhotoLibrary.sharedPhotoLibrary registerChangeObserver:self];
        dispatch_source_merge_data(self->_again, 1); // whatever changed meanwhile
        @autoreleasepool { empty_trash(); }
    });
}

- (void)photoLibraryDidChange:(PHChange*)change { dispatch_source_merge_data(_again, 1); }
@end

int main(void) {
    static IPAPhotoFolder* folder;
    signal(SIGTERM, end);
    @autoreleasepool {
        folder = [IPAPhotoFolder new];
        [folder start];
    }
    dispatch_main();
}
