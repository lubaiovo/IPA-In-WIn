// The file provider's security scopes for directories chosen in Picker.m.
// Preserve Foundation's implementation for other URLs and other bookmarks.
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <errno.h>
#include <string.h>
#include <sys/stat.h>
#include "picker_bridge.h"

extern uint64_t ipa_bridge(uint64_t, uint64_t, uint64_t, uint64_t);

static const char signature[] = "IPAFolder\1";

static BOOL ours(NSData *data) {
    return data.length > sizeof signature && !memcmp(data.bytes, signature, sizeof signature);
}

static NSData *pickedPath(NSURL *url) {
    if (!url.isFileURL) return nil;
    NSString *path = url.path;
    if ([path hasSuffix:@"/"]) path = [path substringToIndex:path.length - 1];
    // Only the selected directory carries the grant. A bookmark for an
    // ordinary child must not give its recipient access to the whole tree.
    if (![path hasPrefix:@IPA_SCOPE_PREFIX] || path.pathComponents.count != 4) return nil;
    return [path dataUsingEncoding:NSUTF8StringEncoding];
}

static int64_t scope(int op, NSData *input, NSMutableData *output, NSError **error) {
    IPAPickScopeCall call = {op, (uintptr_t)input.bytes, input.length, (uintptr_t)output.mutableBytes, output.length};
    int64_t result = (int64_t)ipa_bridge(IPAPickScope, (uintptr_t)&call, sizeof call, 0);
    if (result >= 0) output.length = (NSUInteger)result;
    else if (error) {
        NSInteger code = result == -ENOENT ? NSFileReadNoSuchFileError :
                         result == -EACCES ? NSFileReadNoPermissionError : NSFileReadCorruptFileError;
        NSError *cause = [NSError errorWithDomain:NSPOSIXErrorDomain code:-result userInfo:nil];
        *error = [NSError errorWithDomain:NSCocoaErrorDomain code:code userInfo:@{NSUnderlyingErrorKey: cause}];
    }
    return result;
}

static NSString *restore(NSData *data, BOOL *stale, NSError **error) {
    if (stale) *stale = NO;
    NSMutableData *path = [NSMutableData dataWithLength:1024];
    NSData *body = [data subdataWithRange:NSMakeRange(sizeof signature, data.length - sizeof signature)];
    if (scope(IPAScopeResolve, body, path, error) < 0) return nil;
    return [[NSString alloc] initWithData:path encoding:NSUTF8StringEncoding];
}

@interface NSURL (IPAPickedFolder)
- (instancetype)ipa_initByResolvingBookmarkData:(NSData *)data options:(NSURLBookmarkResolutionOptions)options
                                 relativeToURL:(NSURL *)base bookmarkDataIsStale:(BOOL *)stale error:(NSError **)error
                                 __attribute__((objc_method_family(init)));
@end

@implementation NSURL (IPAPickedFolder)
- (BOOL)ipa_startAccessingSecurityScopedResource {
    NSData *path = pickedPath(self);
    return path ? scope(IPAScopeStart, path, nil, NULL) == 0 : [self ipa_startAccessingSecurityScopedResource];
}
- (void)ipa_stopAccessingSecurityScopedResource {
    NSData *path = pickedPath(self);
    if (path) scope(IPAScopeStop, path, nil, NULL);
    else [self ipa_stopAccessingSecurityScopedResource];
}
- (NSData *)ipa_bookmarkDataWithOptions:(NSURLBookmarkCreationOptions)options includingResourceValuesForKeys:(NSArray *)keys
                         relativeToURL:(NSURL *)base error:(NSError **)error {
    NSData *path = pickedPath(self);
    if (!path) return [self ipa_bookmarkDataWithOptions:options includingResourceValuesForKeys:keys relativeToURL:base error:error];
    NSMutableData *body = [NSMutableData dataWithLength:32];
    if (scope(IPAScopeBookmark, path, body, error) < 0) return nil;
    NSMutableData *data = [NSMutableData dataWithBytes:signature length:sizeof signature];
    [data appendData:body];
    return data;
}
- (instancetype)ipa_initByResolvingBookmarkData:(NSData *)data options:(NSURLBookmarkResolutionOptions)options
                                 relativeToURL:(NSURL *)base bookmarkDataIsStale:(BOOL *)stale error:(NSError **)error {
    if (!ours(data)) return [self ipa_initByResolvingBookmarkData:data options:options relativeToURL:base bookmarkDataIsStale:stale error:error];
    NSString *path = restore(data, stale, error);
    return path ? [self initFileURLWithPath:path isDirectory:YES] : nil;
}
+ (instancetype)ipa_URLByResolvingBookmarkData:(NSData *)data options:(NSURLBookmarkResolutionOptions)options
                                relativeToURL:(NSURL *)base bookmarkDataIsStale:(BOOL *)stale error:(NSError **)error {
    if (!ours(data)) return [self ipa_URLByResolvingBookmarkData:data options:options relativeToURL:base bookmarkDataIsStale:stale error:error];
    NSString *path = restore(data, stale, error);
    return path ? [self fileURLWithPath:path isDirectory:YES] : nil;
}
@end

// 21D61 filecoordinationd watches the presented item itself. A PC folder
// has no iOS provider to report edits to descendants. Keep Foundation's
// coordination and notify directory presenters after a changed accessor.
@interface IPAPickWriter : NSObject
@property (weak) id<NSFilePresenter> presenter;
@end
@implementation IPAPickWriter
@end
static char writerKey;

@interface NSFileCoordinator (IPAPickWriter)
- (instancetype)ipa_initWithFilePresenter:(id<NSFilePresenter>)presenter __attribute__((objc_method_family(init)));
@end
@implementation NSFileCoordinator (IPAPickWriter)
- (instancetype)ipa_initWithFilePresenter:(id<NSFilePresenter>)presenter {
    self = [self ipa_initWithFilePresenter:presenter];
    if (self && presenter) {
        IPAPickWriter *writer = [IPAPickWriter new];
        writer.presenter = presenter;
        objc_setAssociatedObject(self, &writerKey, writer, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    }
    return self;
}
- (void)ipa_coordinateWritingItemAtURL:(NSURL *)url options:(NSFileCoordinatorWritingOptions)options
                                error:(NSError **)error byAccessor:(void (^)(NSURL *))accessor {
    if (!url.isFileURL || ![url.path hasPrefix:@IPA_SCOPE_PREFIX]) {
        [self ipa_coordinateWritingItemAtURL:url options:options error:error byAccessor:accessor];
        return;
    }
    IPAPickWriter *writer = objc_getAssociatedObject(self, &writerKey);
    __block NSArray *observers;
    __block NSURL *changed;
    __block BOOL appeared = NO;
    [self ipa_coordinateWritingItemAtURL:url options:options error:error byAccessor:^(NSURL *item) {
        NSString *path = item.path.stringByStandardizingPath;
        NSMutableArray *parents = [NSMutableArray array];
        for (id<NSFilePresenter> observer in NSFileCoordinator.filePresenters) {
            if (observer == writer.presenter) continue;
            NSString *parent = observer.presentedItemURL.path.stringByStandardizingPath;
            if ([parent hasPrefix:@IPA_SCOPE_PREFIX] && [path hasPrefix:[parent stringByAppendingString:@"/"]])
                [parents addObject:observer];
        }
        struct stat before = {}, after = {};
        BOOL existed = parents.count && stat(item.fileSystemRepresentation, &before) == 0;
        accessor(item);
        if (!parents.count || stat(item.fileSystemRepresentation, &after) != 0) return;
        if (existed && before.st_ino == after.st_ino && before.st_size == after.st_size &&
            before.st_mtimespec.tv_sec == after.st_mtimespec.tv_sec &&
            before.st_mtimespec.tv_nsec == after.st_mtimespec.tv_nsec) return;
        observers = parents;
        changed = item;
        appeared = !existed;
    }];
    for (id<NSFilePresenter> observer in observers) {
        [observer.presentedItemOperationQueue addOperationWithBlock:^{
            if ([NSFileCoordinator.filePresenters indexOfObjectIdenticalTo:observer] == NSNotFound) return;
            if (appeared && [observer respondsToSelector:@selector(presentedSubitemDidAppearAtURL:)])
                [observer presentedSubitemDidAppearAtURL:changed];
            else if ([observer respondsToSelector:@selector(presentedSubitemDidChangeAtURL:)])
                [observer presentedSubitemDidChangeAtURL:changed];
            else if ([observer respondsToSelector:@selector(presentedItemDidChange)])
                [observer presentedItemDidChange];
        }];
    }
}
@end

static void exchange(Class cls, const char *name) {
    Method method = class_getInstanceMethod(cls, sel_registerName(name + 4));
    Method replacement = class_getInstanceMethod(cls, sel_registerName(name));
    if (method && replacement) method_exchangeImplementations(method, replacement);
}

void ipa_install_picked_folders(void) {
    Class url = objc_lookUpClass("NSURL");
    exchange(url, "ipa_startAccessingSecurityScopedResource");
    exchange(url, "ipa_stopAccessingSecurityScopedResource");
    exchange(url, "ipa_bookmarkDataWithOptions:includingResourceValuesForKeys:relativeToURL:error:");
    exchange(url, "ipa_initByResolvingBookmarkData:options:relativeToURL:bookmarkDataIsStale:error:");
    exchange(object_getClass(url), "ipa_URLByResolvingBookmarkData:options:relativeToURL:bookmarkDataIsStale:error:");
    Class coordinator = objc_lookUpClass("NSFileCoordinator");
    exchange(coordinator, "ipa_initWithFilePresenter:");
    exchange(coordinator, "ipa_coordinateWritingItemAtURL:options:error:byAccessor:");
}
