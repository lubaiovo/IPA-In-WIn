// The photo library as an App with its own album page uses it: count, save, read back, watch for changes.
#import <Photos/Photos.h>
#import <UIKit/UIKit.h>
#include <stdio.h>

static CFAbsoluteTime started;
static void say(NSString *text) { printf("%.2f %s\n", CFAbsoluteTimeGetCurrent() - started, text.UTF8String); fflush(stdout); }

// Results come on the main queue.
static BOOL finished(dispatch_semaphore_t done, const char *what) {
    for (int i = 0; i < 600; ++i) {
        if (!dispatch_semaphore_wait(done, DISPATCH_TIME_NOW)) return YES;
        CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, false);
    }
    say([NSString stringWithFormat:@"%s: no answer", what]);
    return NO;
}

@interface Watcher : NSObject <PHPhotoLibraryChangeObserver>
@property(strong) PHFetchResult *assets;
@property(strong) dispatch_semaphore_t done;
@end
@implementation Watcher
- (void)photoLibraryDidChange:(PHChange *)change {
    PHFetchResultChangeDetails *details = [change changeDetailsForFetchResult:self.assets];
    if (!details) return;
    self.assets = details.fetchResultAfterChanges;
    say([NSString stringWithFormat:@"change: %lu inserted, %lu in all", (unsigned long)details.insertedObjects.count, (unsigned long)self.assets.count]);
    dispatch_semaphore_signal(self.done);
}
- (void)image:(UIImage *)image didFinishSavingWithError:(NSError *)error contextInfo:(void *)context {
    say([NSString stringWithFormat:@"UIImageWriteToSavedPhotosAlbum %@", error]);
    dispatch_semaphore_signal(self.done);
}
@end

static UIImage *picture(CGSize size) {
    UIGraphicsImageRendererFormat *format = [UIGraphicsImageRendererFormat preferredFormat];
    format.scale = 1;
    return [[[UIGraphicsImageRenderer alloc] initWithSize:size format:format] imageWithActions:^(UIGraphicsImageRendererContext *context) {
        [UIColor.redColor setFill];
        [context fillRect:CGRectMake(0, 0, size.width / 2, size.height)];
        [UIColor.blueColor setFill];
        [context fillRect:CGRectMake(size.width / 2, 0, size.width / 2, size.height)];
    }];
}

int main(void) {
    @autoreleasepool {
        started = CFAbsoluteTimeGetCurrent();
        say([NSString stringWithFormat:@"status %ld", (long)[PHPhotoLibrary authorizationStatusForAccessLevel:PHAccessLevelReadWrite]]);
        PHPhotoLibrary *library = PHPhotoLibrary.sharedPhotoLibrary;
        say([NSString stringWithFormat:@"library %d, unavailable %@", library != nil, library.unavailabilityReason]);
        PHFetchResult<PHAsset *> *assets = [PHAsset fetchAssetsWithOptions:nil];
        say([NSString stringWithFormat:@"assets %lu", (unsigned long)assets.count]);
        PHFetchResult *albums = [PHAssetCollection fetchAssetCollectionsWithType:PHAssetCollectionTypeSmartAlbum
                                                                        subtype:PHAssetCollectionSubtypeSmartAlbumUserLibrary options:nil];
        say([NSString stringWithFormat:@"camera roll %lu %@", (unsigned long)albums.count, [albums.firstObject localizedTitle]]);

        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        __block NSString *saved = nil;
        [library performChanges:^{
            saved = [PHAssetChangeRequest creationRequestForAssetFromImage:picture(CGSizeMake(640, 480))].placeholderForCreatedAsset.localIdentifier;
        } completionHandler:^(BOOL success, NSError *error) {
            say([NSString stringWithFormat:@"save %d %@", success, error]);
            dispatch_semaphore_signal(done);
        }];
        if (!finished(done, "save")) return 1;
        PHAsset *asset = saved ? [PHAsset fetchAssetsWithLocalIdentifiers:@[ saved ] options:nil].firstObject : nil;
        say([NSString stringWithFormat:@"saved asset %lux%lu type %ld", (unsigned long)asset.pixelWidth, (unsigned long)asset.pixelHeight, (long)asset.mediaType]);
        if (!asset) return 2;
        PHImageRequestOptions *options = [PHImageRequestOptions new];
        options.deliveryMode = PHImageRequestOptionsDeliveryModeHighQualityFormat;
        [PHImageManager.defaultManager requestImageDataAndOrientationForAsset:asset options:options
                                                                resultHandler:^(NSData *data, NSString *type, CGImagePropertyOrientation orientation, NSDictionary *info) {
            say([NSString stringWithFormat:@"data %lu %@ %d %@", (unsigned long)data.length, type, orientation, info[PHImageErrorKey]]);
            dispatch_semaphore_signal(done);
        }];
        if (!finished(done, "data")) return 3;
        [PHImageManager.defaultManager requestImageForAsset:asset targetSize:CGSizeMake(200, 200) contentMode:PHImageContentModeAspectFill options:options
                                              resultHandler:^(UIImage *image, NSDictionary *info) {
            say([NSString stringWithFormat:@"thumbnail %@ %@", NSStringFromCGSize(image.size), info[PHImageErrorKey]]);
            dispatch_semaphore_signal(done);
        }];
        if (!finished(done, "thumbnail")) return 4;
        [PHImageManager.defaultManager requestImageForAsset:asset targetSize:PHImageManagerMaximumSize contentMode:PHImageContentModeDefault options:options
                                              resultHandler:^(UIImage *image, NSDictionary *info) {
            say([NSString stringWithFormat:@"full size %@ %@", NSStringFromCGSize(image.size), info[PHImageErrorKey]]);
            dispatch_semaphore_signal(done);
        }];
        if (!finished(done, "full size")) return 5;

        Watcher *watcher = [Watcher new];
        watcher.done = dispatch_semaphore_create(0);
        watcher.assets = [PHAsset fetchAssetsWithMediaType:PHAssetMediaTypeImage options:nil];
        [library registerChangeObserver:watcher];
        UIImageWriteToSavedPhotosAlbum(picture(CGSizeMake(300, 400)), watcher, @selector(image:didFinishSavingWithError:contextInfo:), NULL);
        if (!finished(watcher.done, "write") || !finished(watcher.done, "change")) return 6;

        NSString *file = [NSTemporaryDirectory() stringByAppendingPathComponent:@"small.png"];
        [UIImagePNGRepresentation(picture(CGSizeMake(64, 32))) writeToFile:file atomically:YES];
        [library performChanges:^{
            PHAssetCreationRequest *request = [PHAssetCreationRequest creationRequestForAsset];
            [request addResourceWithType:PHAssetResourceTypePhoto fileURL:[NSURL fileURLWithPath:file] options:nil];
            PHAssetCollectionChangeRequest *album = [PHAssetCollectionChangeRequest creationRequestForAssetCollectionWithTitle:@"An album"];
            [album addAssets:@[ request.placeholderForCreatedAsset ]];
        } completionHandler:^(BOOL success, NSError *error) {
            say([NSString stringWithFormat:@"file and album %d %@", success, error]);
            dispatch_semaphore_signal(done);
        }];
        if (!finished(done, "file and album")) return 7;
        PHAssetCollection *album = [PHAssetCollection fetchAssetCollectionsWithType:PHAssetCollectionTypeAlbum
                                                                            subtype:PHAssetCollectionSubtypeAlbumRegular options:nil].firstObject;
        say([NSString stringWithFormat:@"album %@ has %lu", album.localizedTitle,
                                       (unsigned long)(album ? [PHAsset fetchAssetsInAssetCollection:album options:nil].count : 0)]);
        // The user is asked before an App deletes anything.
        [library performChanges:^{ [PHAssetChangeRequest deleteAssets:@[ asset ]]; } completionHandler:^(BOOL success, NSError *error) {
            say([NSString stringWithFormat:@"delete %d %@ %ld", success, error.domain, (long)error.code]);
            dispatch_semaphore_signal(done);
        }];
        if (!finished(done, "delete")) return 8;
        say([NSString stringWithFormat:@"left %lu", (unsigned long)[PHAsset fetchAssetsWithOptions:nil].count]);
        say(@"photo library done");
        return 0;
    }
}
