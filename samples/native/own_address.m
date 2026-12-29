// An App opens an address of its own scheme: canOpenURL: says yes, and the address comes back to the scene's delegate,
// or to the App's delegate when the App has no scenes. Argument "scenes" picks the first.
#import <UIKit/UIKit.h>
#include <stdio.h>

static NSString *const kAddress = @"IPAsample://page?name=%E4%B8%AD";
static BOOL answered;

static void came(NSURL *url, NSString *from, const char *where) {
    static int times;
    if (![url.absoluteString isEqual:kAddress] || ![from isEqual:NSBundle.mainBundle.bundleIdentifier])
        printf("the address came back as %s from %s\n", url.absoluteString.UTF8String, from.UTF8String), exit(4);
    if (++times > 1) printf("the address came back twice\n"), exit(5);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        if (!answered) exit(6);
        printf("the App's own address came back to %s verified\n", where);
        exit(0);
    });
}

static void start(void) {
    UIApplication *app = UIApplication.sharedApplication;
    if (![app canOpenURL:[NSURL URLWithString:@"ipasample://"]] || [app canOpenURL:[NSURL URLWithString:@"ipaother://"]]) exit(2);
    [app openURL:[NSURL URLWithString:@"ipaother://page"] options:@{} completionHandler:^(BOOL other) {
        if (other) exit(3);
        [app openURL:[NSURL URLWithString:kAddress] options:@{} completionHandler:^(BOOL opened) {
            if (!opened) printf("openURL: said no\n"), exit(3);
            answered = YES;
        }];
    }];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{ exit(7); });
}

@interface Scene : UIResponder <UIWindowSceneDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation Scene
- (void)scene:(UIScene *)scene willConnectToSession:(UISceneSession *)session options:(UISceneConnectionOptions *)options {
    self.window = [[UIWindow alloc] initWithWindowScene:(UIWindowScene *)scene];
    self.window.rootViewController = [UIViewController new];
    [self.window makeKeyAndVisible];
}
- (void)sceneDidBecomeActive:(UIScene *)scene { static dispatch_once_t once; dispatch_once(&once, ^{ start(); }); }
- (void)scene:(UIScene *)scene openURLContexts:(NSSet<UIOpenURLContext *> *)contexts {
    came(contexts.anyObject.URL, contexts.anyObject.options.sourceApplication, "its scene");
}
@end

@interface Plain : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation Plain
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    [self.window makeKeyAndVisible];
    return YES;
}
- (void)applicationDidBecomeActive:(UIApplication *)app { static dispatch_once_t once; dispatch_once(&once, ^{ start(); }); }
- (BOOL)application:(UIApplication *)app openURL:(NSURL *)url options:(NSDictionary<UIApplicationOpenURLOptionsKey, id> *)options {
    came(url, options[UIApplicationOpenURLOptionsSourceApplicationKey], "its delegate");
    return YES;
}
@end

@interface Scenes : UIResponder <UIApplicationDelegate>
@end
@implementation Scenes
- (UISceneConfiguration *)application:(UIApplication *)app configurationForConnectingSceneSession:(UISceneSession *)session options:(UISceneConnectionOptions *)options {
    UISceneConfiguration *configuration = [[UISceneConfiguration alloc] initWithName:nil sessionRole:session.role];
    configuration.delegateClass = Scene.class;
    return configuration;
}
@end

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    @autoreleasepool {
        const BOOL scenes = [[NSBundle.mainBundle objectForInfoDictionaryKey:@"UIApplicationSceneManifest"] isKindOfClass:NSDictionary.class];
        return UIApplicationMain(argc, argv, nil, scenes ? @"Scenes" : @"Plain");
    }
}
