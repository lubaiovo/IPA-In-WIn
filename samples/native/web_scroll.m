// Offline WKWebView fixture for scripts/dev/web_scroll.py.
#import <UIKit/UIKit.h>
#import <WebKit/WebKit.h>
#include <limits.h>

static double awake, elapsed;

static void activity(CFRunLoopObserverRef observer, CFRunLoopActivity event, void *info) {
    double now = CACurrentMediaTime();
    if (event == kCFRunLoopAfterWaiting) awake = now;
    else if (awake) {
        elapsed += now - awake;
        awake = 0;
    }
}

@interface WebScroll : UIResponder <UIApplicationDelegate, WKScriptMessageHandler, WKNavigationDelegate>
@property(nonatomic, strong) UIWindow *window;
@property(nonatomic, strong) WKWebView *web;
@end

@implementation WebScroll
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *controller = [UIViewController new];
    self.window.rootViewController = controller;
    [self.window makeKeyAndVisible];
    WKWebViewConfiguration *config = [WKWebViewConfiguration new];
    [config.userContentController addScriptMessageHandler:self name:@"stats"];
    self.web = [[WKWebView alloc] initWithFrame:controller.view.bounds configuration:config];
    self.web.navigationDelegate = self;
    self.web.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    self.web.scrollView.contentInsetAdjustmentBehavior = UIScrollViewContentInsetAdjustmentNever;
    [controller.view addSubview:self.web];
    NSString *file = [NSBundle.mainBundle pathForResource:@"web_scroll" ofType:@"html"];
    NSString *html = [NSString stringWithContentsOfFile:file encoding:NSUTF8StringEncoding error:NULL];
    if (!html) exit(2);
    [self.web loadHTMLString:html baseURL:nil];
    return YES;
}

- (void)webViewWebContentProcessDidTerminate:(WKWebView *)webView {
    fprintf(stderr, "web content terminated\n");
    exit(3);
}

- (void)webView:(WKWebView *)web didFinishNavigation:(WKNavigation *)navigation {
    for (int i = 0; i < 2; ++i) {
        CFRunLoopObserverRef observer = CFRunLoopObserverCreate(NULL, i ? kCFRunLoopBeforeWaiting : kCFRunLoopAfterWaiting,
                                                               true, i ? LONG_MAX : LONG_MIN, activity, NULL);
        CFRunLoopAddObserver(CFRunLoopGetMain(), observer, kCFRunLoopCommonModes);
        CFRelease(observer);
    }
    CADisplayLink *link = [CADisplayLink displayLinkWithTarget:self selector:@selector(tick:)];
    [link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    printf("web ready %.0f %.0f %d\n", web.bounds.size.width, web.bounds.size.height, getpid());
    fflush(stdout);
}

- (void)tick:(CADisplayLink *)link {
    static double last;
    double now = CACurrentMediaTime();
    if (awake) elapsed += now - awake;
    awake = now;
    // Time awake since the previous callback. Offset is sampled at the end.
    if (last) printf("web tick %.6f %.6f %.2f\n", now, elapsed, self.web.scrollView.contentOffset.y);
    elapsed = 0;
    last = now;
}

- (void)userContentController:(WKUserContentController *)controller didReceiveScriptMessage:(WKScriptMessage *)message {
    if (!message.frameInfo.isMainFrame || ![message.body isKindOfClass:NSString.class]) exit(4);
    printf("web dom %.6f %s\n", CACurrentMediaTime(), [message.body UTF8String]);
    fflush(stdout);
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(WebScroll.class)); }
}
