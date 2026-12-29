// Game Center for a player who is not signed in: the answer that the App waits for, and the page with leaderboards, which must
// not stay over the App. The answer comes another way when the server can be reached (GameCenter.m): run it with a network too.
#import <GameKit/GameKit.h>
#import <UIKit/UIKit.h>

@interface AppDelegate : UIResponder <UIApplicationDelegate, GKGameCenterControllerDelegate>
@property(strong, nonatomic) UIWindow* window;
@property(nonatomic) int answers, finished;
@end
@implementation AppDelegate
- (BOOL)application:(UIApplication*)application didFinishLaunchingWithOptions:(NSDictionary*)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    [self.window makeKeyAndVisible];
    [self performSelector:@selector(run) withObject:nil afterDelay:0];
    return YES;
}
- (void)gameCenterViewControllerDidFinish:(GKGameCenterViewController*)page {
    ++self.finished;
    [page dismissViewControllerAnimated:YES completion:nil];
}
- (void)turnUntil:(BOOL (^)(void))done atMost:(double)seconds {
    for (NSDate* end = [NSDate dateWithTimeIntervalSinceNow:seconds]; !done() && end.timeIntervalSinceNow > 0;)
        [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.05]];
}
- (void)run {
    GKLocalPlayer.localPlayer.authenticateHandler = ^(UIViewController* controller, NSError* error) {
        ++self.answers;
        printf("player: controller %d, signed in %d, %s %ld\n", controller != nil, GKLocalPlayer.localPlayer.authenticated,
               error.domain.UTF8String ?: "no error", (long)error.code);
    };
    [self turnUntil:^BOOL { return self.answers > 0; } atMost:20];
    if (!self.answers) puts("player: no answer");
    for (int animated = 1; animated >= 0; --animated) {
        self.finished = 0;
        GKGameCenterViewController* page = [[GKGameCenterViewController alloc] initWithState:GKGameCenterViewControllerStateLeaderboards];
        page.gameCenterDelegate = self;
        UIViewController* root = self.window.rootViewController;
        [root presentViewController:page animated:animated completion:nil];
        [self turnUntil:^BOOL { return self.finished && !root.presentedViewController; } atMost:5];
        [self turnUntil:^BOOL { return NO; } atMost:0.5]; // it is told once
        printf("leaderboards animated %d: finished %d, left over %d\n", animated, self.finished, root.presentedViewController != nil);
    }
    puts("game center page finished");
    fflush(stdout);
    exit(0);
}
@end
int main(int argc, char* argv[]) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, @"AppDelegate"); }
}
