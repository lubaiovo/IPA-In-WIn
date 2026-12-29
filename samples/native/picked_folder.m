// A single picked directory, used across launches. See tests/verify_picked_folder.py.
#import <UIKit/UIKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "folder failed line %d: %s errno %d\n", __LINE__, #x, errno); exit(2); } } while (0)
#define SAY(x) do { puts(x); fflush(stdout); } while (0)

static NSString *step(void) { return @(getenv("PICK") ?: "pick"); }
static NSString *saved(void) { return [NSHomeDirectory() stringByAppendingPathComponent:@"Documents/Folder.bookmark"]; }
static BOOL readable(NSURL *url) { return access(url.fileSystemRepresentation, R_OK) == 0; }

@interface FolderPresenter : NSObject <NSFilePresenter>
@property (copy) NSURL *presentedItemURL;
@property (strong) NSOperationQueue *presentedItemOperationQueue;
@property (strong) dispatch_semaphore_t changed;
@end
@implementation FolderPresenter
- (void)presentedSubitemDidChangeAtURL:(NSURL *)url {
    if ([url.lastPathComponent isEqual:@"result.txt"]) dispatch_semaphore_signal(self.changed);
}
@end

@interface FilePresenter : FolderPresenter
@end
@implementation FilePresenter
- (void)presentedItemDidChange { dispatch_semaphore_signal(self.changed); }
@end

static void exercise(NSURL *folder) {
    NSFileManager *fm = NSFileManager.defaultManager;
    CHECK(!readable(folder));
    CHECK([folder startAccessingSecurityScopedResource]);
    CHECK([folder startAccessingSecurityScopedResource]);
    [folder stopAccessingSecurityScopedResource];
    CHECK(readable(folder));
    NSArray *names = [fm contentsOfDirectoryAtPath:folder.path error:NULL];
    CHECK([names containsObject:@"源.txt"] && [names containsObject:@"nested"]);
    CHECK(![names containsObject:@"jump"] && ![names containsObject:@"linked.txt"]);
    NSURL *child = [folder URLByAppendingPathComponent:@"nested/input.txt"];
    CHECK([[NSString stringWithContentsOfURL:child encoding:NSUTF8StringEncoding error:NULL] isEqual:@"input"]);
    SAY("directory read");
    for (NSString *bad in @[@"../private.txt", @"jump/private.txt", @"linked.txt", @"nested/INPUT.TXT"]) {
        CHECK(!readable([folder URLByAppendingPathComponent:bad]));
    }
    NSArray *invalid = @[@"CON", @"nUl.txt", @"LPT1", @"aux .txt", @"file.", @"last ", @"bad:name", @"a\\b",
                         @"a?b", @"a*b", @"nested/INPUT.TXT", [@"x" stringByPaddingToLength:256 withString:@"x" startingAtIndex:0]];
    for (NSString *bad in invalid) {
        NSString *path = [folder.path stringByAppendingPathComponent:bad];
        CHECK(open(path.fileSystemRepresentation, O_CREAT | O_WRONLY | O_EXCL, 0644) < 0);
    }
    NSString *longPart = [@"a" stringByPaddingToLength:130 withString:@"a" startingAtIndex:0];
    NSString *deep = [[folder.path stringByAppendingPathComponent:longPart] stringByAppendingPathComponent:longPart];
    CHECK([fm createDirectoryAtPath:deep withIntermediateDirectories:YES attributes:nil error:NULL]);
    CHECK([@"long" writeToFile:[deep stringByAppendingPathComponent:@"end"] atomically:NO encoding:NSUTF8StringEncoding error:NULL]);
    NSString *tooLong = folder.path;
    while (tooLong.length < 1024) tooLong = [tooLong stringByAppendingPathComponent:longPart];
    CHECK(open(tooLong.UTF8String, O_RDONLY) < 0 && errno == ENAMETOOLONG);
    SAY("names checked");

    int fd = open(folder.fileSystemRepresentation, O_EVTONLY);
    CHECK(fd >= 0);
    dispatch_semaphore_t ready = dispatch_semaphore_create(0), event = dispatch_semaphore_create(0);
    dispatch_source_t source = dispatch_source_create(DISPATCH_SOURCE_TYPE_VNODE, fd, DISPATCH_VNODE_WRITE,
                                                      dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0));
    CHECK(source);
    dispatch_source_set_registration_handler(source, ^{ dispatch_semaphore_signal(ready); });
    dispatch_source_set_event_handler(source, ^{ dispatch_semaphore_signal(event); });
    dispatch_source_set_cancel_handler(source, ^{ close(fd); });
    dispatch_resume(source);
    CHECK(!dispatch_semaphore_wait(ready, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)));
    NSURL *first = [folder URLByAppendingPathComponent:@"first"];
    NSURL *second = [folder URLByAppendingPathComponent:@"result.txt"];
    CHECK([@"ok" writeToURL:first atomically:NO encoding:NSUTF8StringEncoding error:NULL]);
    CHECK(!dispatch_semaphore_wait(event, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)));
    dispatch_source_cancel(source);
    SAY("vnode write");
    CHECK([fm moveItemAtURL:first toURL:second error:NULL]);
    CHECK(!readable(first) && readable(second));
    CHECK([@"ok" writeToURL:first atomically:NO encoding:NSUTF8StringEncoding error:NULL]);
    CHECK(rename(first.fileSystemRepresentation, second.fileSystemRepresentation) == 0);
    CHECK([fm removeItemAtURL:[folder URLByAppendingPathComponent:@"delete.txt"] error:NULL]);
    SAY("renamed and deleted");

    NSError *error = nil;
    NSFileCoordinator *coordinator = [[NSFileCoordinator alloc] initWithFilePresenter:nil];
    __block BOOL coordinated = NO;
    [coordinator coordinateReadingItemAtURL:second options:0 error:&error byAccessor:^(NSURL *url) {
        coordinated = [[NSString stringWithContentsOfURL:url encoding:NSUTF8StringEncoding error:NULL] isEqual:@"ok"];
    }];
    if (error) NSLog(@"coordination: %@", error);
    CHECK(coordinated && !error);
    SAY("coordinated");
    FolderPresenter *presenter = [FolderPresenter new];
    presenter.presentedItemURL = folder;
    presenter.presentedItemOperationQueue = [NSOperationQueue new];
    presenter.presentedItemOperationQueue.maxConcurrentOperationCount = 1;
    presenter.changed = dispatch_semaphore_create(0);
    [NSFileCoordinator addFilePresenter:presenter];
    [coordinator coordinateWritingItemAtURL:second options:0 error:&error byAccessor:^(NSURL *url) {
        CHECK([@"updated" writeToURL:url atomically:NO encoding:NSUTF8StringEncoding error:NULL]);
    }];
    CHECK(!error);
    CHECK(!dispatch_semaphore_wait(presenter.changed, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)));
    [NSFileCoordinator removeFilePresenter:presenter];
    SAY("presenter notified");
    FilePresenter *file = [FilePresenter new];
    file.presentedItemURL = second;
    file.presentedItemOperationQueue = [NSOperationQueue new];
    file.changed = dispatch_semaphore_create(0);
    [NSFileCoordinator addFilePresenter:file];
    [[NSFileCoordinator new] coordinateWritingItemAtURL:second options:NSFileCoordinatorWritingForReplacing
        error:&error byAccessor:^(NSURL *url) {
            CHECK([@"replaced" writeToURL:url atomically:YES encoding:NSUTF8StringEncoding error:NULL]);
        }];
    CHECK(!error);
    [[NSFileCoordinator new] coordinateReadingItemAtURL:second options:0 error:&error byAccessor:^(NSURL *url) {
        CHECK([[NSString stringWithContentsOfURL:url encoding:NSUTF8StringEncoding error:NULL] isEqual:@"replaced"]);
    }];
    CHECK(!error);
    CHECK(!dispatch_semaphore_wait(file.changed, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)));
    [NSFileCoordinator removeFilePresenter:file];
    SAY("replacement notified");
    NSData *book = [folder bookmarkDataWithOptions:NSURLBookmarkCreationMinimalBookmark includingResourceValuesForKeys:nil
                                    relativeToURL:nil error:&error];
    CHECK(book.length && [book writeToFile:saved() atomically:YES]);
    [folder stopAccessingSecurityScopedResource];
    CHECK(!readable(folder) && !readable(second));
    SAY("bookmark saved and scope stopped");
}

static void reopen(void) {
    NSData *book = [NSData dataWithContentsOfFile:saved()];
    CHECK(book.length);
    BOOL stale = YES;
    NSError *error = nil;
    NSURL *folder = [[NSURL alloc] initByResolvingBookmarkData:book options:0 relativeToURL:nil bookmarkDataIsStale:&stale error:&error];
    if ([step() isEqual:@"gone"]) {
        CHECK(!folder && [error.domain isEqual:NSCocoaErrorDomain] && error.code == NSFileReadNoSuchFileError);
        SAY("missing folder refused");
        exit(0);
    }
    CHECK(folder && !error && !stale && !readable(folder));
    CHECK([folder startAccessingSecurityScopedResource]);
    NSURL *result = [folder URLByAppendingPathComponent:@"result.txt"];
    CHECK([[NSString stringWithContentsOfURL:result encoding:NSUTF8StringEncoding error:NULL] isEqual:@"changed"]);
    CHECK([@"again" writeToURL:result atomically:NO encoding:NSUTF8StringEncoding error:NULL]);
    [folder stopAccessingSecurityScopedResource];
    CHECK(!readable(result));
    NSMutableData *bad = [book mutableCopy];
    ((unsigned char *)bad.mutableBytes)[bad.length - 1] ^= 1;
    CHECK(![NSURL URLByResolvingBookmarkData:bad options:0 relativeToURL:nil bookmarkDataIsStale:NULL error:&error] && error);
    SAY("bookmark restored");
    exit(0);
}

@interface FolderRoot : UIViewController <UIDocumentPickerDelegate>
@end
@implementation FolderRoot
- (void)choose {
    UIDocumentPickerViewController *picker = [[UIDocumentPickerViewController alloc] initForOpeningContentTypes:@[UTTypeFolder]];
    picker.delegate = self;
    [self presentViewController:picker animated:NO completion:nil];
}
- (void)viewDidAppear:(BOOL)animated {
    [super viewDidAppear:animated];
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        if (![step() isEqual:@"pick"]) reopen();
        [self choose];
    });
}
- (void)documentPicker:(UIDocumentPickerViewController *)picker didPickDocumentsAtURLs:(NSArray<NSURL *> *)urls {
    CHECK(urls.count == 1 && [urls.firstObject.lastPathComponent isEqual:@"选择"]);
    SAY("folder picked");
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
        exercise(urls.firstObject);
        dispatch_async(dispatch_get_main_queue(), ^{ [self choose]; });
    });
}
- (void)documentPickerWasCancelled:(UIDocumentPickerViewController *)picker {
    SAY("folder cancelled");
    exit(0);
}
@end

@interface Delegate : UIResponder <UIApplicationDelegate>
@property (nonatomic) UIWindow *window;
@end
@implementation Delegate
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [FolderRoot new];
    [self.window makeKeyAndVisible];
    return YES;
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, @"Delegate"); }
}
