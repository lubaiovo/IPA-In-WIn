// A page from the App's own files (loadFileURL:) with an inline looping video:
// the page loads, the video plays, and the screen keeps its rate meanwhile.
// WebKit's UI process hands the page's file to the network process only while
// kill(web process, 0) finds it alive.
#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIKit.h>
#import <WebKit/WebKit.h>
@interface WebFeedApp : UIResponder <UIApplicationDelegate, WKScriptMessageHandler, WKNavigationDelegate>
@property (nonatomic, strong) UIWindow *window;
@property (nonatomic, strong) WKWebView *web;
@end
@implementation WebFeedApp { int _ticks, _late; double _last, _worst; BOOL _moving; }
- (void)tick:(CADisplayLink *)link { double now = CACurrentMediaTime(); if (_last) { double d = now - _last; if (d > .025) ++_late; if (d > _worst) _worst = d; } _last = now; ++_ticks;
    if (_moving) { UIScrollView *s = self.web.scrollView; CGFloat y = s.contentOffset.y + 3; s.contentOffset = CGPointMake(0, y > 500 ? 0 : y); } }
- (void)restart { _ticks = _late = 0; _worst = 0; }
- (void)report:(NSString *)name { printf("%s: %d ticks in 3 s, %d late, worst %.0f ms\n", name.UTF8String, _ticks, _late, _worst * 1000); [self restart]; }
- (void)userContentController:(WKUserContentController *)c didReceiveScriptMessage:(WKScriptMessage *)m { printf("page: %s\n", [m.body description].UTF8String); }
- (void)webView:(WKWebView *)w didFinishNavigation:(WKNavigation *)n { printf("page loaded\n"); }
- (void)webView:(WKWebView *)w didFailNavigation:(WKNavigation *)n withError:(NSError *)e { printf("failed %s\n", e.description.UTF8String); }
- (void)webView:(WKWebView *)w didFailProvisionalNavigation:(WKNavigation *)n withError:(NSError *)e { printf("not loaded %s\n", e.description.UTF8String); }
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)o {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *c = [UIViewController new]; c.view.backgroundColor = UIColor.whiteColor;
    NSString *dir = NSTemporaryDirectory(), *clip = [dir stringByAppendingPathComponent:@"clip.mov"];
    [NSFileManager.defaultManager copyItemAtPath:@(getenv("VIDEO_PATH")) toPath:clip error:NULL];
    NSMutableString *html = [@"<!doctype html><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'><style>body{margin:0;font:17px sans-serif}video{display:block;margin:20px 8px 0;width:374px;height:230px;border-radius:12px;background:#000}p{margin:12px;padding:20px;background:#ffd8c8;border-radius:10px}</style><video id=v playsinline muted loop></video>" mutableCopy];
    for (int i = 0; i < 30; ++i) [html appendFormat:@"<p>第 %d 段：正品电热水袋 新款充电防爆 限时优惠</p>", i];
    [html appendString:@"<script>const s=t=>webkit.messageHandlers.m.postMessage(t);v.onerror=()=>s('error '+v.error.code);v.onplaying=()=>s('playing '+v.videoWidth);v.onseeked=()=>s('seeked '+v.currentTime);function go(){v.src='clip.mov';v.play().catch(e=>s('refused '+e.name))}</script>"];
    NSURL *page = [NSURL fileURLWithPath:[dir stringByAppendingPathComponent:@"page.html"]]; [html writeToURL:page atomically:YES encoding:NSUTF8StringEncoding error:NULL];
    WKWebViewConfiguration *k = [WKWebViewConfiguration new]; k.allowsInlineMediaPlayback = YES; k.mediaTypesRequiringUserActionForPlayback = WKAudiovisualMediaTypeNone; [k.userContentController addScriptMessageHandler:self name:@"m"];
    self.web = [[WKWebView alloc] initWithFrame:UIScreen.mainScreen.bounds configuration:k]; self.web.navigationDelegate = self; [c.view addSubview:self.web]; self.window.rootViewController = c; [self.window makeKeyAndVisible];
    [self.web loadFileURL:page allowingReadAccessToURL:[NSURL fileURLWithPath:dir]];
    [[CADisplayLink displayLinkWithTarget:self selector:@selector(tick:)] addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    void (^at)(double, dispatch_block_t) = ^(double s, dispatch_block_t b) { dispatch_after(dispatch_time(0, (int64_t)(s * 1e9)), dispatch_get_main_queue(), b); };
    at(8, ^{ [self.web evaluateJavaScript:@"go()" completionHandler:nil]; });
    at(12, ^{ [self restart]; });
    at(15, ^{ [self report:@"still"]; self->_moving = YES; });
    at(18, ^{ [self report:@"scrolling"]; exit(0); });
    return YES;
}
@end
int main(int argc, char **argv) { @autoreleasepool { setvbuf(stdout, 0, _IONBF, 0); return UIApplicationMain(argc, argv, nil, @"WebFeedApp"); } }
