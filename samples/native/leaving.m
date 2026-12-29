// What an App may count on when the user closes it: it leaves the foreground, finishes what it began in the background,
// is told that it ends, and finds everything it kept at its next launch. The third run never ends by itself, and the
// fourth fails on its way out.
#import <UIKit/UIKit.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static NSString* saved_file(void) {
    return [NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES).firstObject stringByAppendingPathComponent:@"saved.txt"];
}

static void say(const char* what) {
    printf("%s, state %ld\n", what, (long)UIApplication.sharedApplication.applicationState);
    fflush(stdout);
}

@interface LeavingDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow* window;
@property(nonatomic) NSInteger run;
@end

@implementation LeavingDelegate
- (BOOL)application:(UIApplication*)application didFinishLaunchingWithOptions:(NSDictionary*)options {
    NSUserDefaults* defaults = NSUserDefaults.standardUserDefaults;
    self.run = [defaults integerForKey:@"run"] + 1;
    [defaults setInteger:self.run forKey:@"run"];
    NSString* file = [NSString stringWithContentsOfFile:saved_file() encoding:NSUTF8StringEncoding error:NULL];
    printf("run %ld, kept by the last one: file %s, told %ld\n", (long)self.run, file.UTF8String ?: "none", (long)[defaults integerForKey:@"told"]);
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    self.window.rootViewController.view.backgroundColor = UIColor.systemTealColor;
    [self.window makeKeyAndVisible];
    return YES;
}
- (void)applicationDidBecomeActive:(UIApplication*)application { say("active"); }
- (void)applicationWillResignActive:(UIApplication*)application { say("resigns"); }
- (void)applicationDidEnterBackground:(UIApplication*)application {
    say("background");
    __block UIBackgroundTaskIdentifier task = [application beginBackgroundTaskWithName:@"save" expirationHandler:^{ say("expired"); }];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        [[NSString stringWithFormat:@"%ld", (long)self.run] writeToFile:saved_file() atomically:YES encoding:NSUTF8StringEncoding error:NULL];
        dispatch_async(dispatch_get_main_queue(), ^{
            say("saved");
            [application endBackgroundTask:task];
        });
    });
}
- (void)applicationWillTerminate:(UIApplication*)application {
    say("ends");
    [NSUserDefaults.standardUserDefaults setInteger:self.run forKey:@"told"];
    if (self.run == 3) pause();
    if (self.run == 4) abort();
}
@end

int main(int argc, char* argv[]) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(LeavingDelegate.class)); }
}
