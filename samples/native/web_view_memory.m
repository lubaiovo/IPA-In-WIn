// Opens a web view and lets go of it, eight times. Each page of its own configuration runs in its own web process, which
// ends with it: tests/verify_web_memory.py looks at what the runner still holds for them.
#import <UIKit/UIKit.h>
#import <WebKit/WebKit.h>
#include <errno.h>
#include <signal.h>

enum { kPages = 8 };

@interface WKWebView (Private)
- (pid_t)_webProcessIdentifier;
@end

@interface Delegate : UIResponder <UIApplicationDelegate, WKNavigationDelegate>
@property(nonatomic, strong) UIWindow *window;
@property(nonatomic, strong) WKWebView *web;
@property(nonatomic) int page;
@property(nonatomic) pid_t process;
@property(nonatomic) int waited;
@end

@implementation Delegate
- (void)open {
    self.web = [[WKWebView alloc] initWithFrame:CGRectMake(20, 100, 300, 300) configuration:[WKWebViewConfiguration new]];
    self.web.navigationDelegate = self;
    [self.window.rootViewController.view addSubview:self.web];
    [self.web loadHTMLString:@"<body style='background:#0a0'><canvas id=c></canvas><script>c.getContext('2d').fillRect(0,0,50,50);"
                              "window.kept=[];for(let i=0;i<40;++i)kept.push(new Uint8Array(1<<20).fill(i))</script>hello"
                     baseURL:[NSURL URLWithString:@"https://example.com/"]];
}
- (void)webView:(WKWebView *)view didFinishNavigation:(WKNavigation *)navigation {
    self.process = view._webProcessIdentifier;
    self.waited = 0;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        [self.web removeFromSuperview];
        self.web = nil;
        [self look];
    });
}
- (void)look {
    if (kill(self.process, 0) && errno == ESRCH) {
        NSLog(@"WEB page %d process %d gone", ++self.page, self.process);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
            if (self.page == kPages) exit(0);
            [self open];
        });
        return;
    }
    if (++self.waited > 60) {
        NSLog(@"WEB page %d process %d stays", self.page + 1, self.process);
        exit(2);
    }
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC / 2), dispatch_get_main_queue(), ^{ [self look]; });
}
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    [self.window makeKeyAndVisible];
    [self open];
    return YES;
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, @"Delegate"); }
}
