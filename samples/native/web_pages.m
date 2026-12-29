// Pages of a site in an App: SFSafariViewController, and a login with ASWebAuthenticationSession. The site is a small
// server of the App itself on 127.0.0.1, so the sample needs no network. Tapping the upper third of the screen opens a
// page, the middle third asks for a login, the lower third asks for one that leaves no cookies behind. Each line says
// what the App learned. WEB_URL: another page for the upper third. WEB_ONLY=1 opens it at once. WEB_CANCEL=1: the App
// takes the login back after three seconds. WEB_PROTOCOL=1 prints what the view service of Safari has to answer.
#import <AuthenticationServices/AuthenticationServices.h>
#import <SafariServices/SafariServices.h>
#import <UIKit/UIKit.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

static int port;

static void answer(int client) {
    char request[4096] = "", path[256] = "";
    const ssize_t size = read(client, request, sizeof request - 1);
    if (size > 0) sscanf(request, "%*s %255s", path);
    char cookie[128] = "none";
    const char* sent = strcasestr(request, "\r\ncookie: ");
    if (sent) sscanf(sent + 10, "%127[^\r]", cookie);
    if (strcmp(path, "/favicon.ico")) printf("site: %s cookie %s\n", path, cookie);
    fflush(stdout);
    const char* style = "<meta name='viewport' content='width=device-width,initial-scale=1'><style>body{margin:0;font:20px sans-serif}"
                        "a{display:block;height:120px;line-height:120px;text-align:center;color:white;background:#0040c0;margin:20px}</style>";
    char page[2048], reply[4096];
    const char *status = "200 OK", *header = "";
    if (!strcmp(path, "/login"))
        snprintf(page, sizeof page, "%s<title>Login</title><a href='/enter'>Sign in</a><a href='other-app://nobody'>Another App</a>", style);
    else if (!strcmp(path, "/enter")) // the way of OAuth: a redirect to the scheme of the App
        status = "302 Found", header = "Location: web-sample://login?code=42&state=a%20b\r\nSet-Cookie: session=open; Max-Age=3600\r\n", page[0] = 0;
    else if (!strcmp(path, "/second")) snprintf(page, sizeof page, "%s<title>Second</title><a href='/'>First page</a>"
        "<a onclick=\"fetch('/confirmed-'+confirm('Really?'))\">Question</a>", style);
    else snprintf(page, sizeof page, "%s<title>Terms</title><a href='/second'>Second page</a><a href='/second' target='_blank'>New window</a>", style);
    const int length = snprintf(reply, sizeof reply, "HTTP/1.1 %s\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: %zu\r\n%sConnection: close\r\n\r\n%s",
                                status, strlen(page), header, page);
    write(client, reply, length);
    close(client);
}

static void serve(void) {
    struct sockaddr_in address = {.sin_len = sizeof address, .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t size = sizeof address;
    const int listener = socket(AF_INET, SOCK_STREAM, 0);
    if (bind(listener, (struct sockaddr*)&address, size) || listen(listener, 16) || getsockname(listener, (struct sockaddr*)&address, &size)) {
        perror("site");
        exit(1);
    }
    port = ntohs(address.sin_port);
    [NSThread detachNewThreadWithBlock:^{
        for (;;) {
            const int client = accept(listener, NULL, NULL);
            if (client >= 0) dispatch_async(dispatch_get_global_queue(0, 0), ^{ answer(client); });
        }
    }];
}

static void printProtocol(NSXPCInterface* interface) {
    unsigned count = 0;
    struct objc_method_description* methods = protocol_copyMethodDescriptionList(interface.protocol, YES, YES, &count);
    for (unsigned i = 0; i < count; ++i)
        printf("protocol %s %s %s\n", protocol_getName(interface.protocol), sel_getName(methods[i].name), methods[i].types);
    free(methods);
}

@interface NSObject (WebPages)
+ (NSXPCInterface*)_exportedInterface;
+ (NSXPCInterface*)_remoteViewControllerInterface;
@end

@interface WebPages : UIResponder <UIApplicationDelegate, SFSafariViewControllerDelegate, ASWebAuthenticationPresentationContextProviding>
@property(nonatomic, strong) UIWindow* window;
@property(nonatomic, strong) ASWebAuthenticationSession* session;
@end

@implementation WebPages
- (BOOL)application:(UIApplication*)application didFinishLaunchingWithOptions:(NSDictionary*)options {
    serve();
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    self.window.rootViewController.view.backgroundColor = UIColor.systemTealColor;
    [self.window.rootViewController.view addGestureRecognizer:[[UITapGestureRecognizer alloc] initWithTarget:self action:@selector(tapped:)]];
    [self.window makeKeyAndVisible];
    if (getenv("WEB_PROTOCOL"))
        for (NSXPCInterface* each in @[[objc_getClass("SFBrowserServiceViewController") _exportedInterface],
                                       [objc_getClass("SFBrowserServiceViewController") _remoteViewControllerInterface]]) printProtocol(each);
    if (getenv("WEB_ONLY")) dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{ [self open]; });
    puts("web sample ready");
    fflush(stdout);
    return YES;
}

- (void)tapped:(UITapGestureRecognizer*)tap {
    const CGFloat third = self.window.bounds.size.height / 3, y = [tap locationInView:nil].y;
    if (y < third) [self open];
    else [self loginWithoutCookies:y > 2 * third];
}

- (void)open {
    const char* chosen = getenv("WEB_URL");
    NSURL* url = [NSURL URLWithString:chosen ? @(chosen) : [NSString stringWithFormat:@"http://127.0.0.1:%d/", port]];
    SFSafariViewController* page = [[SFSafariViewController alloc] initWithURL:url];
    page.delegate = self;
    [self.window.rootViewController presentViewController:page animated:YES completion:^{ puts("page presented"); fflush(stdout); }];
}
- (void)safariViewController:(SFSafariViewController*)controller didCompleteInitialLoad:(BOOL)loaded {
    printf("page loaded %d\n", loaded);
    fflush(stdout);
}
- (void)safariViewController:(SFSafariViewController*)controller initialLoadDidRedirectToURL:(NSURL*)url {
    printf("page redirected to %s\n", url.absoluteString.UTF8String);
    fflush(stdout);
}
- (void)safariViewControllerDidFinish:(SFSafariViewController*)controller {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        printf("page finished, still there %d\n", self.window.rootViewController.presentedViewController != nil);
        fflush(stdout);
    });
}

- (void)loginWithoutCookies:(BOOL)private {
    self.session = [[ASWebAuthenticationSession alloc] initWithURL:[NSURL URLWithString:[NSString stringWithFormat:@"http://127.0.0.1:%d/login", port]]
        callbackURLScheme:@"web-sample" completionHandler:^(NSURL* url, NSError* error) {
            printf("login answered %s error %s %ld on main %d\n", url.absoluteString.UTF8String ?: "none", error.domain.UTF8String ?: "none",
                   (long)error.code, NSThread.isMainThread);
            fflush(stdout);
        }];
    self.session.presentationContextProvider = self;
    self.session.prefersEphemeralWebBrowserSession = private;
    printf("login private %d started %d\n", private, [self.session start]);
    fflush(stdout);
    if (getenv("WEB_CANCEL")) dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        [self.session cancel];
        puts("login taken back");
        fflush(stdout);
    });
}
- (ASPresentationAnchor)presentationAnchorForWebAuthenticationSession:(ASWebAuthenticationSession*)session { return self.window; }
@end

int main(int argc, char** argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, @"WebPages"); }
}
