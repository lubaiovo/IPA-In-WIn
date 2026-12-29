#import <UIKit/UIKit.h>
#import <WebKit/WebKit.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>

#ifdef WEB_RENDER_PROBE
#include <IOSurface/IOSurfaceRef.h>
static void logLayers(CALayer *layer, unsigned depth) {
    const CGRect bounds = layer.bounds;
    printf("web layer %u %s %.0fx%.0f hidden=%d opacity=%.2f contents=%s\n", depth,
           NSStringFromClass(layer.class).UTF8String, bounds.size.width, bounds.size.height,
           layer.hidden, layer.opacity, layer.contents ? NSStringFromClass([layer.contents class]).UTF8String : "-");
    id contents = layer.contents;
    if (contents && CFGetTypeID((__bridge CFTypeRef)contents) != IOSurfaceGetTypeID()) {
        CFStringRef type = CFCopyTypeIDDescription(CFGetTypeID((__bridge CFTypeRef)contents));
        printf("web contents type %s\n", type ? CFStringGetCStringPtr(type, kCFStringEncodingUTF8) ?: "?" : "?");
        if (type) CFRelease(type);
    }
    if (contents && CFGetTypeID((__bridge CFTypeRef)contents) == IOSurfaceGetTypeID()) {
        IOSurfaceRef surface = (__bridge IOSurfaceRef)contents;
        IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL);
        const size_t width = IOSurfaceGetWidth(surface), height = IOSurfaceGetHeight(surface);
        const uint8_t *base = IOSurfaceGetBaseAddress(surface);
        const uint8_t *p = base ? base + IOSurfaceGetBytesPerRow(surface) * (height / 2) + IOSurfaceGetBytesPerElement(surface) * (width / 4) : NULL;
        printf("web surface %zux%zu format=%08x seed=%u center BGRA=%d,%d,%d,%d\n", width, height,
               (unsigned)IOSurfaceGetPixelFormat(surface), (unsigned)IOSurfaceGetSeed(surface),
               p ? p[0] : -1, p ? p[1] : -1, p ? p[2] : -1, p ? p[3] : -1);
        IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
    }
    for (CALayer *child in layer.sublayers) logLayers(child, depth + 1);
}

// Prints the image size and the pixels a quarter across at the given heights
// (fractions from the top).
static void logSnapshot(const char *label, UIImage *image, NSError *error, double top, double bottom) {
    CGImageRef source = image.CGImage;
    if (!source) {
        printf("web %s unavailable (%s, %ld)\n", label,
               error ? error.domain.UTF8String : "no image", (long)error.code);
        fflush(stdout);
        return;
    }
    const size_t width = CGImageGetWidth(source), height = CGImageGetHeight(source);
    printf("web %s %zux%zu", label, width, height);
    for (int i = 0; i < 2; ++i) {
        CGImageRef pixel = CGImageCreateWithImageInRect(source, CGRectMake(width / 4, (size_t)(height * (i ? bottom : top)), 1, 1));
        uint8_t rgba[4] = {0};
        CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
        CGContextRef context = CGBitmapContextCreate(rgba, 1, 1, 8, sizeof(rgba), space,
            kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
        CGColorSpaceRelease(space);
        if (pixel && context) CGContextDrawImage(context, CGRectMake(0, 0, 1, 1), pixel);
        printf(" %s RGBA=%u,%u,%u,%u", i ? "lower" : "upper", rgba[0], rgba[1], rgba[2], rgba[3]);
        if (context) CGContextRelease(context);
        if (pixel) CGImageRelease(pixel);
    }
    putchar('\n');
    fflush(stdout);
}

typedef struct _xpc_object_s *xpc_object_t;
extern xpc_object_t xpc_dictionary_create(const char *const *, const xpc_object_t *, size_t);
extern void xpc_dictionary_set_uint64(xpc_object_t, const char *, uint64_t);
extern void xpc_dictionary_set_int64(xpc_object_t, const char *, int64_t);
extern void xpc_dictionary_set_string(xpc_object_t, const char *, const char *);
// launchd routine 812 (xpc_connection_kill): SIGKILL for the job of a service.
static int killService(const char *name) {
    int (*call)(int, xpc_object_t, xpc_object_t *) = dlsym(RTLD_DEFAULT, "_xpc_domain_routine");
    if (!call) return -1;
    xpc_object_t request = xpc_dictionary_create(NULL, NULL, 0), reply = NULL;
    xpc_dictionary_set_uint64(request, "type", 5);
    xpc_dictionary_set_uint64(request, "handle", getpid());
    xpc_dictionary_set_string(request, "name", name);
    xpc_dictionary_set_int64(request, "signal", 9);
    return call(812, request, &reply);
}
#endif

@interface WebViewApp : UIResponder <UIApplicationDelegate, WKNavigationDelegate, WKScriptMessageHandler>
@property(nonatomic, strong) UIWindow *window;
@end

@implementation WebViewApp
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *controller = [UIViewController new];
    self.window.rootViewController = controller;
    [self.window makeKeyAndVisible];
    WKWebViewConfiguration *configuration = [WKWebViewConfiguration new];
#ifdef WEB_VIDEO_PROBE
    configuration.allowsInlineMediaPlayback = YES;
#endif
    [configuration.userContentController addScriptMessageHandler:self name:@"interaction"];
    WKWebView *web = [[WKWebView alloc] initWithFrame:controller.view.bounds configuration:configuration];
    web.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    web.navigationDelegate = self;
    // The page fills the screen, so that the points checked below do not
    // depend on the phone's safe area.
    web.scrollView.contentInsetAdjustmentBehavior = UIScrollViewContentInsetAdjustmentNever;
    [controller.view addSubview:web];
    puts("requesting local web page");
    fflush(stdout);
#ifdef WEB_SESSION_PROBE
    // The test server listens on an ephemeral loopback port and serves the
    // same origin for both independent launches. No transport policy changes.
    NSInteger port = [[NSBundle.mainBundle objectForInfoDictionaryKey:@"TestPort"] integerValue];
    if (port <= 0 || port > 65535) exit(5);
    NSURL *url = [NSURL URLWithString:[NSString stringWithFormat:@"http://127.0.0.1:%ld/", (long)port]];
    [web loadRequest:[NSURLRequest requestWithURL:url]];
#else
    [web loadHTMLString:@"<meta name='viewport' content='width=device-width,initial-scale=1'>"
         @"<style>body{margin:0}button{width:100vw;height:100vh;color:white;background:#0040c0}</style>"
         @"<button onclick=\"this.style.background='#008040';this.textContent='Opened';"
         @"window.webkit.messageHandlers.interaction.postMessage(this.textContent)\">Open</button>"
#ifdef WEB_RENDER_PROBE
         @"<div style='position:fixed;left:0;top:0;width:100vw;height:10vh;background:#c00000;pointer-events:none'></div>"
#endif
                baseURL:nil];
#endif
#ifdef WEB_RENDER_PROBE
    // The audio service ends while the GPU process starts, which waits for it.
    if (getenv("KILL_AUDIO_MS")) dispatch_after(dispatch_time(DISPATCH_TIME_NOW, atoi(getenv("KILL_AUDIO_MS")) * NSEC_PER_MSEC), dispatch_get_global_queue(0, 0), ^{
        printf("audio service killed: %d\n", killService("com.apple.audio.AudioQueueServer"));
        fflush(stdout);
    });
#endif
    return YES;
}
- (void)webView:(WKWebView *)web didFinishNavigation:(WKNavigation *)navigation {
    puts("local web page loaded");
    fflush(stdout);
#ifdef WEB_RENDER_PROBE
    printf("web state app=%ld scene=%ld window=%d\n", (long)UIApplication.sharedApplication.applicationState,
           (long)web.window.windowScene.activationState, web.window != nil);
    [web evaluateJavaScript:@"(function(){const b=document.querySelector('button');"
                            @"return b.textContent+' '+getComputedStyle(b).backgroundColor;})()"
          completionHandler:^(id value, NSError *error) {
        printf("web DOM: %s\n", error ? error.localizedDescription.UTF8String : [[value description] UTF8String]);
        fflush(stdout);
        // The page is drawn by the WebKit GPU process and arrives as a remote
        // layer tree commit. Poll the pixel the in-process compositor would
        // draw (renderInContext) until it is the button's #0040c0.
        __block void (^poll)(int) = nil;
        void (^step)(int) = ^(int seconds) {
            uint8_t rgba[4] = {0};
            CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
            CGContextRef pixel = CGBitmapContextCreate(rgba, 1, 1, 8, 4, space,
                kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
            CGColorSpaceRelease(space);
            CGContextTranslateCTM(pixel, -web.bounds.size.width / 4, -web.bounds.size.height / 2);
            [web.layer renderInContext:pixel];
            CGContextRelease(pixel);
            if (rgba[0] == 0 && rgba[1] == 64 && rgba[2] == 192 && rgba[3] == 255) {
                printf("web content rendered RGBA=0,64,192,255 within %ds\n", seconds);
                fflush(stdout);
                // takeSnapshotWithConfiguration renders the view's layer tree
                // separately. The page has a red band over the top tenth:
                // the whole view, then the band's lower edge (5%..15% of the
                // height) at a quarter of the width.
                [web takeSnapshotWithConfiguration:nil completionHandler:^(UIImage *image, NSError *snapshotError) {
                    logSnapshot("snapshot", image, snapshotError, 0.05, 0.5);
                    WKSnapshotConfiguration *band = [WKSnapshotConfiguration new];
                    const CGSize size = web.bounds.size;
                    band.rect = CGRectMake(0, size.height * 0.05, size.width, size.height * 0.1);
                    band.snapshotWidth = @(size.width / 4);
                    [web takeSnapshotWithConfiguration:band completionHandler:^(UIImage *edge, NSError *edgeError) {
                        logSnapshot("band snapshot", edge, edgeError, 0.25, 0.75);
                        exit(0);
                    }];
                }];
                return;
            }
            if (seconds >= 40) {
                printf("web content not rendered after %ds: RGBA=%u,%u,%u,%u\n", seconds, rgba[0], rgba[1], rgba[2], rgba[3]);
                logLayers(web.layer, 0);
                fflush(stdout);
                [web takeSnapshotWithConfiguration:nil completionHandler:^(UIImage *image, NSError *snapshotError) {
                    logSnapshot("snapshot", image, snapshotError, 0.05, 0.5);
                    exit(4);
                }];
                return;
            }
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{ poll(seconds + 2); });
        };
        poll = [step copy]; // it is called again after this block has returned
        poll(0);
    }];
#endif
}
- (void)webView:(WKWebView *)web didFailProvisionalNavigation:(WKNavigation *)navigation withError:(NSError *)error {
    fprintf(stderr, "local web navigation failed (%s, %ld)\n", error.domain.UTF8String, (long)error.code);
    exit(2);
}
- (void)userContentController:(WKUserContentController *)controller didReceiveScriptMessage:(WKScriptMessage *)message {
#ifdef WEB_SESSION_PROBE
    if (!message.frameInfo.isMainFrame || ![message.body isKindOfClass:NSString.class]) exit(3);
    printf("page state: %s\n", [message.body UTF8String]);
    fflush(stdout);
#ifdef WEB_VIDEO_PROBE
    if ([message.body hasPrefix:@"failure "]) exit(6);
    if (![message.body hasPrefix:@"ended "]) return;
#else
    if (![message.body isEqual:@"saved"] && ![message.body isEqual:@"restored"]) return;
#endif
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{ exit(0); });
#else
    if (!message.frameInfo.isMainFrame || ![message.body isEqual:@"Opened"]) exit(3);
    puts("web button activated");
    fflush(stdout);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{ exit(0); });
#endif
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(WebViewApp.class)); }
}
