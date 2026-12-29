// The shared containers of an App that is in two App groups, as com.apple.security.application-groups of its signature says:
// their directories, files and settings, and what an App gets for a group that it is not in. Run it twice with one device:
// the second launch has the files of the first. With OLD_SETTINGS=1 it first puts settings of a group where they were on a
// device that had no containers.
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#include <sys/stat.h>
#include <sys/xattr.h>

static NSString* const first = @"group.dev.ipaworkbench.sample.first";
static NSString* const second = @"group.dev.ipaworkbench.sample.second";
static NSString* const foreign = @"group.dev.ipaworkbench.sample.other";

static void line(NSString* name, NSString* format, ...) NS_FORMAT_FUNCTION(2, 3);
static void line(NSString* name, NSString* format, ...) {
    va_list arguments;
    va_start(arguments, format);
    printf("%s: %s\n", name.UTF8String, [[NSString alloc] initWithFormat:format arguments:arguments].UTF8String);
    va_end(arguments);
    fflush(stdout);
}

static NSURL* container(NSString* group) {
    return [NSFileManager.defaultManager containerURLForSecurityApplicationGroupIdentifier:group];
}

static NSString* kind(NSString* path) {
    struct stat s;
    return lstat(path.fileSystemRepresentation, &s) ? @"none" : [NSString stringWithFormat:@"%o %u", s.st_mode, s.st_uid];
}

static void old_settings(void) {
    if (!getenv("OLD_SETTINGS")) return;
    NSString* old = [NSString stringWithFormat:@"/private/var/mobile/Library/Preferences/%@.plist", second];
    line(@"old settings written", @"%d", [@{@"name" : @"old"} writeToURL:[NSURL fileURLWithPath:old] error:nil]);
    NSUserDefaults* shared = [[NSUserDefaults alloc] initWithSuiteName:second];
    line(@"old settings", @"%@", [shared stringForKey:@"name"]);
    [shared setObject:@"new" forKey:@"name"];
    line(@"old settings changed", @"%@", [shared stringForKey:@"name"]);
    line(@"old file", @"%@", [NSDictionary dictionaryWithContentsOfFile:old][@"name"]); // it stays as it was
}

@interface Presenter : NSObject <NSFilePresenter>
@property(copy) NSURL* presentedItemURL;
@property NSOperationQueue* presentedItemOperationQueue;
@property NSUInteger changes;
@end
@implementation Presenter
- (void)presentedItemDidChange { ++self.changes; }
@end

static void directories(void) {
    NSURL *a = container(first), *b = container(second);
    line(@"container", @"%d %d", a.isFileURL, b.isFileURL);
    line(@"place", @"%d", [a.path.stringByDeletingLastPathComponent isEqual:@"/private/var/mobile/Containers/Shared/AppGroup"] &&
                              [[NSUUID alloc] initWithUUIDString:a.lastPathComponent]);
    line(@"asked again", @"%d", a && [a isEqual:container(first)]);
    line(@"different groups", @"%d", a && b && ![a isEqual:b]);
    line(@"group of others", @"%@", container(foreign));
    line(@"directory", @"%@", kind(a.path));
    line(@"caches", @"%@", kind([a.path stringByAppendingPathComponent:@"Library/Caches"]));
    line(@"contents", @"%@", [[NSFileManager.defaultManager contentsOfDirectoryAtPath:a.path ?: @"/none" error:nil]
        componentsJoinedByString:@" "]);
    // the same directory at the next launch
    NSUserDefaults* own = NSUserDefaults.standardUserDefaults;
    NSString* before = [own stringForKey:@"directory"];
    line(@"directory of the last launch", @"%@", before ? [before isEqual:a.path] ? @"same" : @"another" : @"none");
    [own setObject:a.path forKey:@"directory"];
    [own synchronize];
}

static void files(void) {
    NSURL* file = [container(first) URLByAppendingPathComponent:@"note.txt"];
    line(@"file of the last launch", @"%@", file ? [NSString stringWithContentsOfURL:file encoding:NSUTF8StringEncoding error:nil] : nil);
    NSError* error = nil;
    line(@"write", @"%d %@", file && [@"kept" writeToURL:file atomically:YES encoding:NSUTF8StringEncoding error:&error], error);
}

// The settings of the group, which the extensions of the App share.
static void settings(void) {
    NSUserDefaults* shared = [[NSUserDefaults alloc] initWithSuiteName:first];
    line(@"settings of the last launch", @"%@", [shared stringForKey:@"name"]);
    [shared setObject:@"shared" forKey:@"name"];
    line(@"synchronize", @"%d", [shared synchronize]);
    line(@"settings", @"%@", [[[NSUserDefaults alloc] initWithSuiteName:first] stringForKey:@"name"]);
    line(@"settings of the App", @"%@", [NSUserDefaults.standardUserDefaults stringForKey:@"name"]);
    CFPreferencesSynchronize((__bridge CFStringRef)first, kCFPreferencesCurrentUser, kCFPreferencesAnyHost);
    NSString* name = [NSString stringWithFormat:@"Library/Preferences/%@.plist", first];
    line(@"settings in the group", @"%@", kind([container(first).path ?: @"/none" stringByAppendingPathComponent:name]));
    line(@"settings in the App", @"%@", kind([NSHomeDirectory() stringByAppendingPathComponent:name]));
}

static void coordination(void) {
    NSURL* file = [container(second) URLByAppendingPathComponent:@"shared.txt"];
    if (!file) return line(@"coordination", @"no container");
    // Foundation tells a presenter of changes only when the file is there at the time it is added.
    [@"before" writeToURL:file atomically:YES encoding:NSUTF8StringEncoding error:nil];
    Presenter* presenter = [Presenter new];
    presenter.presentedItemURL = file;
    presenter.presentedItemOperationQueue = [NSOperationQueue new];
    [NSFileCoordinator addFilePresenter:presenter];
    __block BOOL written = NO;
    __block NSString* read = nil;
    NSError* error = nil;
    [[NSFileCoordinator new] coordinateWritingItemAtURL:file options:NSFileCoordinatorWritingForReplacing error:&error
                                             byAccessor:^(NSURL* url) {
        written = [@"coordinated" writeToURL:url atomically:YES encoding:NSUTF8StringEncoding error:nil];
    }];
    line(@"coordinated write", @"%d %@", written, error);
    [[NSFileCoordinator new] coordinateReadingItemAtURL:file options:0 error:&error byAccessor:^(NSURL* url) {
        read = [NSString stringWithContentsOfURL:url encoding:NSUTF8StringEncoding error:nil];
    }];
    line(@"coordinated read", @"%@ %@", read, error);
    for (NSDate* end = [NSDate dateWithTimeIntervalSinceNow:3]; !presenter.changes && end.timeIntervalSinceNow > 0;)
        [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.1]];
    line(@"presenter told", @"%d", presenter.changes > 0);
    [NSFileCoordinator removeFilePresenter:presenter];
}

@interface AppDelegate : UIResponder <UIApplicationDelegate>
@property(strong, nonatomic) UIWindow* window;
@end
@implementation AppDelegate
- (BOOL)application:(UIApplication*)application didFinishLaunchingWithOptions:(NSDictionary*)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    [self.window makeKeyAndVisible];
    [self performSelector:@selector(run) withObject:nil afterDelay:0];
    return YES;
}
- (void)run {
    old_settings(); // before anything asks for the group
    directories();
    files();
    settings();
    coordination();
    puts("app groups finished");
    fflush(stdout);
    exit(0);
}
@end
int main(int argc, char* argv[]) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, @"AppDelegate"); }
}
