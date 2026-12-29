// What kind of file something is. 21D61 answers all of it in the App from the LaunchServices database of lsd, which the
// scene host hands out here (guest/scenehost/LaunchServices.m). Nothing but the types the system declares is in it.
#import <UIKit/UIKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <UserNotifications/UserNotifications.h>
#include <stdio.h>
#include <stdlib.h>

static void say(NSString *line) { printf("%s\n", line.UTF8String); fflush(stdout); }

static id value(NSURL *url, NSString *key) {
    id found = nil;
    NSError *error = nil;
    return [url getResourceValue:&found forKey:key error:&error] ? found ?: @"nothing" : [NSString stringWithFormat:@"error %ld", (long)error.code];
}

static void check(void) {
    const CFAbsoluteTime begin = CFAbsoluteTimeGetCurrent();
    for (NSString *extension in @[@"png", @"mp4", @"txt", @"html", @"zip"]) {
        UTType *type = [UTType typeWithFilenameExtension:extension];
        say([NSString stringWithFormat:@"%@ is %@, %@", extension, type.identifier, type.preferredMIMEType]);
    }
    UTType *unknown = [UTType typeWithFilenameExtension:@"nosuch"];
    say([NSString stringWithFormat:@"nosuch is dynamic %d, declared %d", unknown.isDynamic, unknown.isDeclared]);
    UTType *jpeg = [UTType typeWithMIMEType:@"image/jpeg"];
    say([NSString stringWithFormat:@"image/jpeg is %@, .%@, image %d, movie %d", jpeg.identifier, jpeg.preferredFilenameExtension,
                                   [jpeg conformsToType:UTTypeImage], [jpeg conformsToType:UTTypeMovie]]);
    NSURL *folder = [NSURL fileURLWithPath:NSTemporaryDirectory() isDirectory:YES];
    NSURL *picture = [folder URLByAppendingPathComponent:@"a.png"], *notes = [folder URLByAppendingPathComponent:@"notes.rtfd" isDirectory:YES];
    NSURL *plain = [folder URLByAppendingPathComponent:@"plain" isDirectory:YES];
    [@"x" writeToURL:picture atomically:YES encoding:NSUTF8StringEncoding error:NULL];
    for (NSURL *url in @[notes, plain])
        [NSFileManager.defaultManager createDirectoryAtURL:url withIntermediateDirectories:YES attributes:nil error:NULL];
    for (NSURL *url in @[picture, notes, plain, NSBundle.mainBundle.bundleURL])
        say([NSString stringWithFormat:@"%@: %@, package %@, application %@", url.lastPathComponent,
                                       value(url, NSURLTypeIdentifierKey), value(url, NSURLIsPackageKey), value(url, NSURLIsApplicationKey)]);
    say([NSString stringWithFormat:@"notifications %d", UNUserNotificationCenter.currentNotificationCenter != nil]);
    fprintf(stderr, "file types took %.0f ms\n", (CFAbsoluteTimeGetCurrent() - begin) * 1e3);
    say(@"file types finished");
    exit(0);
}

@interface AppDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation AppDelegate
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    [self.window makeKeyAndVisible];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 300 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{ check(); });
    return YES;
}
@end

int main(int argc, char *argv[]) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, @"AppDelegate"); }
}
