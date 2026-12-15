#import <UIKit/UIKit.h>
#import <WebKit/WebKit.h>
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
    [configuration.userContentController addScriptMessageHandler:self name:@"interaction"];
    WKWebView *web = [[WKWebView alloc] initWithFrame:controller.view.bounds configuration:configuration];
    web.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    web.navigationDelegate = self;
    [controller.view addSubview:web];
    puts("requesting local web page");
    fflush(stdout);
    [web loadHTMLString:@"<meta name='viewport' content='width=device-width,initial-scale=1'>"
         @"<style>body{margin:0}button{width:100vw;height:100vh;color:white;background:#0040c0}</style>"
         @"<button onclick=\"this.style.background='#008040';this.textContent='Opened';"
         @"window.webkit.messageHandlers.interaction.postMessage(this.textContent)\">Open</button>"
#ifdef WEB_RENDER_PROBE
         @"<div style='position:fixed;left:0;top:0;width:100vw;height:10vh;background:#c00000;pointer-events:none'></div>"
#endif
                baseURL:nil];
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
        poll = step;
        poll(0);
    }];
#endif
}
- (void)webView:(WKWebView *)web didFailProvisionalNavigation:(WKNavigation *)navigation withError:(NSError *)error {
    fprintf(stderr, "local web navigation failed (%s, %ld)\n", error.domain.UTF8String, (long)error.code);
    exit(2);
}
- (void)userContentController:(WKUserContentController *)controller didReceiveScriptMessage:(WKScriptMessage *)message {
    if (!message.frameInfo.isMainFrame || ![message.body isEqual:@"Opened"]) exit(3);
    puts("web button activated");
    fflush(stdout);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{ exit(0); });
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(WebViewApp.class)); }
}
