// The pages of Safari inside an App: SFSafariViewController and the logins of ASWebAuthenticationSession. On a device
// another program shows them, SafariViewService. This device has no Safari, so the page is shown here by a WKWebView of the
// App. The two classes stay Apple's: they ask for the view controller of the service, and get the one below.
//
// 21D61, SafariServices:
// - +[SFBrowserRemoteViewController requestViewControllerWithConnectionHandler:] (0x1a8a5ac48) asks +[_UIRemoteViewController
//   requestViewController:fromServiceWithBundleIdentifier:connectionHandler:] for SFBrowserServiceViewController of
//   com.apple.SafariViewService. The handler takes the view controller, or an error that the App is never told about.
// - -[SFSafariViewController _didLoadRemoteViewController:] (0x1a8a86198) sends what it has to say to the
//   -serviceViewControllerProxy of that view controller, by the protocol SFServiceViewControllerProtocol, and becomes its
//   delegate; -_addRemoteViewControllerIfNeeded (0x1a8a87884) makes it a child.
// - SFBrowserServiceViewController is in the same library. What is answered here, and when, follows it; the addresses are at
//   the methods.
// A login begins with -decideCookieSharingForURL:callbackURLScheme:, and is over when the delegate is told of an address with
// the scheme of the App (-[SFAuthenticationSession safariViewController:hostApplicationOpenURL:] 0x1a89b9138), or that the
// page was closed (0x1a89b90ac), which is the error ASWebAuthenticationSessionErrorCodeCanceledLogin.
//
// Other than on a device: the page is in the process of the App, and says so to the site (the user agent of a WKWebView, not
// of Safari), so a site that wants its users to log in with a browser may refuse. The cookies of a login are kept for this
// App and not shared with Safari. There is no reader, no button to open the page in Safari, and http needs the permission of
// the App (App Transport Security).
#import <Foundation/Foundation.h>
#import <UIKit/UIKit.h>
#import <WebKit/WebKit.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <stdio.h>

#pragma clang diagnostic ignored "-Wunguarded-availability-new" // the guest is iOS 17

extern uint64_t ipa_bridge(uint64_t, uint64_t, uint64_t, uint64_t);

// IPAShim is loaded into every process and links neither UIKit nor WebKit: classes are looked up.
#define CLASS(name) ((Class)objc_lookUpClass(#name))

// Of iOS 17, later than the SDK.
@interface NSObject (IPAWebPage17)
+ (WKWebsiteDataStore *)dataStoreForIdentifier:(NSUUID *)identifier; // WKWebsiteDataStore
+ (id)emptyConfiguration; // UIContentUnavailableConfiguration
- (void)setImage:(UIImage *)image;
- (void)setText:(NSString *)text;
- (void)setSecondaryText:(NSString *)text;
- (UIView *)initWithConfiguration:(id)configuration; // UIContentUnavailableView
@end

@interface NSObject (IPAWebPage)
+ (id)invocationWithBlock:(void (^)(void))cancel; // _UIAsyncInvocation
+ (UIViewController *)_viewControllerForFullScreenPresentationFromView:(UIView *)view;
- (id)initWithActivityProxy:(id)proxy; // SFHostApplicationCustomActivity
- (id)activityProxy;
- (NSUInteger)activityProxyID;
- (BOOL)_isEphemeral; // SFSafariViewControllerConfiguration
- (NSString *)safari_topLevelDomain;
// The delegate of an SFBrowserRemoteViewController: an SFSafariViewController or SFAuthenticationViewController
- (void)remoteViewControllerDidLoadWebView:(UIViewController *)controller;
- (void)remoteViewControllerWillDismiss:(UIViewController *)controller;
- (void)remoteViewController:(UIViewController *)controller didFinishInitialLoad:(BOOL)loaded;
- (void)remoteViewController:(UIViewController *)controller initialLoadDidRedirectToURL:(NSURL *)url;
- (void)remoteViewController:(UIViewController *)controller hostApplicationOpenURL:(NSURL *)url;
- (void)remoteViewController:(UIViewController *)controller didDecideCookieSharingForURL:(NSURL *)url shouldCancel:(BOOL)cancel;
- (void)remoteViewController:(UIViewController *)controller setSwipeGestureEnabled:(BOOL)enabled;
- (void)remoteViewController:(UIViewController *)controller fetchActivityViewControllerInfoForURL:(NSURL *)url title:(NSString *)title;
- (void)remoteViewController:(UIViewController *)controller executeCustomActivityProxyID:(NSNumber *)activity;
@end

static void unsupported(NSString *what) { ipa_bridge(2, (uintptr_t)[@"a page of Safari: " stringByAppendingString:what].UTF8String, 0, 0); }
// What a page cannot do here fails as it can on a device; the App goes on, and the log has the reason.
static void refused(NSString *what) { fprintf(stderr, "[web page] not implemented: %s\n", what.UTF8String); }

// A word of UIKit in the language of the App.
static NSString *word(NSString *english) {
    return [[NSBundle bundleForClass:CLASS(UIView)] localizedStringForKey:english value:english table:nil];
}

// An error of NSURLErrorDomain with the text that CFNetwork gives to its own ("Err-1002" of its Localizable.loctable).
static NSError *failure(NSInteger code) {
    NSString *key = [NSString stringWithFormat:@"Err%ld", (long)code];
    NSString *text = [[NSBundle bundleWithIdentifier:@"com.apple.CFNetwork"] localizedStringForKey:key value:nil table:nil];
    return [NSError errorWithDomain:NSURLErrorDomain code:code userInfo:text ? @{NSLocalizedDescriptionKey: text} : nil];
}

// The answers of SFBrowserServiceViewController for one view controller.
@interface IPAWebPage : NSObject <WKNavigationDelegate, WKUIDelegate>
@property(nonatomic, weak) UIViewController *controller;
@property(nonatomic, weak) id delegate;
@end

@implementation IPAWebPage {
    WKWebView *web_;
    UIViewController *content_; // the web view under the bars
    UILabel *host_;
    UIProgressView *progress_;
    UIBarButtonItem *back_, *forward_, *share_;
    UIView *failure_;
    NSURL *first_, *failed_;
    id configuration_;
    UIColor *bars_, *controls_;
    NSInteger closeStyle_;
    NSString *callbackScheme_;
    BOOL login_, asked_, answered_, watching_;
    __weak UIAlertController *question_;
}

// --- What the App says ----------------------------------------------------------------------------------------------
- (void)prepareForDisplayWithCompletionHandler:(void (^)(void))done { if (done) done(); }
- (void)setConfiguration:(id)configuration { configuration_ = configuration; }
- (void)setPreferredBarTintColor:(UIColor *)bars { bars_ = bars; [self colour]; }
- (void)setPreferredControlTintColor:(UIColor *)controls { controls_ = controls; [self colour]; }
- (void)setPreferredBarTintColor:(UIColor *)bars controlTintColor:(UIColor *)controls { bars_ = bars; controls_ = controls; [self colour]; }
- (void)setDismissButtonStyle:(NSInteger)style { closeStyle_ = style; [self nameCloseButton]; }

// -[SFAuthenticationViewController setDefersAddingRemoteViewController:] (0x1a8a09e78) asks for the first page of a login, and
// so does -remoteViewControllerDidLoadWebView: after it.
- (void)loadURL:(NSURL *)url {
    if (!url || [first_ isEqual:url]) return;
    first_ = url;
    [self.controller loadViewIfNeeded];
    [web_ loadRequest:[NSURLRequest requestWithURL:url]];
}

// 0x1a8a20c94. A login that shares nothing begins at once; for the others SafariViewService asks with an SFSystemAlert
// (MobileSafari 0x191611f9c), a notification that only a program of the system may show. Here an alert of the App asks the
// same. The library has the English text; its translations are not in this copy of the system.
- (void)decideCookieSharingForURL:(NSURL *)url callbackURLScheme:(NSString *)scheme {
    login_ = YES;
    callbackScheme_ = scheme;
    const BOOL shared = ![configuration_ _isEphemeral];
    __weak IPAWebPage *weak = self;
    dispatch_async(dispatch_get_main_queue(), ^{ // the delegate is set after the messages that were waiting
        if (shared) [weak askAboutLogin:url];
        else [weak decided:url cancel:NO];
    });
}
- (void)decided:(NSURL *)url cancel:(BOOL)cancel {
    [self.delegate remoteViewController:self.controller didDecideCookieSharingForURL:url shouldCancel:cancel];
}
- (void)askAboutLogin:(NSURL *)url {
    NSBundle *app = NSBundle.mainBundle;
    NSString *name = [app objectForInfoDictionaryKey:@"CFBundleDisplayName"] ?: [app objectForInfoDictionaryKey:@"CFBundleName"] ?: app.bundleIdentifier;
    NSString *site = [url safari_topLevelDomain] ?: url.host;
    UIWindow *window = [self.delegate valueForKey:@"presentationContextWindow"];
    UIViewController *presenter = window ? [CLASS(UIViewController) _viewControllerForFullScreenPresentationFromView:window] : nil;
    if (!presenter) {
        refused(@"a login without a window");
        [self decided:url cancel:YES];
        return;
    }
    const BOOL chinese = [NSLocale.preferredLanguages.firstObject hasPrefix:@"zh"];
    UIAlertController *question = [CLASS(UIAlertController)
        alertControllerWithTitle:[NSString stringWithFormat:chinese ? @"“%@”想要使用“%@”登录" : @"“%@” Wants to Use “%@” to Sign In", name, site]
                         message:chinese ? @"这将允许此 App 和网站共享关于你的信息。" : @"This allows the app and website to share information about you."
                  preferredStyle:UIAlertControllerStyleAlert];
    __weak IPAWebPage *weak = self; // the App may take the login back meanwhile
    [question addAction:[CLASS(UIAlertAction) actionWithTitle:word(@"Cancel") style:UIAlertActionStyleCancel
                                                      handler:^(UIAlertAction *action) { [weak decided:url cancel:YES]; }]];
    UIAlertAction *go = [CLASS(UIAlertAction) actionWithTitle:chinese ? @"继续" : @"Continue" style:UIAlertActionStyleDefault
                                                      handler:^(UIAlertAction *action) { [weak decided:url cancel:NO]; }];
    [question addAction:go];
    question.preferredAction = go;
    question_ = question;
    [presenter presentViewController:question animated:YES completion:nil];
}
- (void)dealloc {
    UIAlertController *question = question_;
    if (question) dispatch_async(dispatch_get_main_queue(), ^{ [question dismissViewControllerAnimated:YES completion:nil]; });
    if (watching_) for (NSString *key in self.watched) [web_ removeObserver:self forKeyPath:key];
}

- (void)clearWebsiteDataWithCompletionHandler:(void (^)(void))done { // 0x1a8a21648
    // WKWebsiteDataStore.h: nonPersistentDataStore creates a new store
    // each time. Clear the one this web view actually uses.
    WKWebsiteDataStore *store = web_.configuration.websiteDataStore ?: self.store;
    [store removeDataOfTypes:[CLASS(WKWebsiteDataStore) allWebsiteDataTypes] modifiedSince:NSDate.distantPast completionHandler:done ?: ^{}];
}
- (void)stopDigitalHealthTrackingWithCompletionHandler:(void (^)(void))done { if (done) done(); } // no Screen Time
- (void)beginDigitalHealthTracking {}
// What concerns two processes, or makes a page come sooner.
- (void)setDisplayMode:(NSInteger)mode {}
- (void)setHostAppModalPresentationStyle:(NSInteger)style {}
- (void)setHostWindowSceneIdentifier:(NSString *)scene {}
- (void)setIsRunningTransitionAnimation:(BOOL)running {}
- (void)repostNotificationInViewService:(NSString *)name {}
- (void)updateScrollViewIndicatorVerticalInsets:(UIEdgeInsets)vertical horizontalInsets:(UIEdgeInsets)horizontal {}
- (void)didDetectUserInteractionFromHostApp {}
- (void)didDetectRemoteViewControllerViewIsHidden {}
- (void)requestPrewarmingWithTokens:(NSArray *)tokens {}
- (void)invalidatePrewarmingTokenWithID:(NSUInteger)token {}
// The rest is named in the log: previews of links, the attribution of advertisements.
- (NSMethodSignature *)methodSignatureForSelector:(SEL)selector {
    NSMethodSignature *known = [super methodSignatureForSelector:selector];
    if (known) return known;
    const struct objc_method_description method = protocol_getMethodDescription(objc_getProtocol("SFServiceViewControllerProtocol"), selector, YES, YES);
    return method.types ? [NSMethodSignature signatureWithObjCTypes:method.types] : nil;
}
- (void)forwardInvocation:(NSInvocation *)invocation { refused(NSStringFromSelector(invocation.selector)); }

// --- The screen -----------------------------------------------------------------------------------------------------
// The pages of an App keep their cookies apart from those of its own web views, and logins from both (0x1a8a21d10).
- (WKWebsiteDataStore *)store {
    if ([configuration_ _isEphemeral]) return [CLASS(WKWebsiteDataStore) nonPersistentDataStore];
    return [(id)CLASS(WKWebsiteDataStore) dataStoreForIdentifier:[[NSUUID alloc] initWithUUIDString:
        login_ ? @"5AFA5AFA-0000-4000-8000-000000000001" : @"5AFA5AFA-0000-4000-8000-000000000002"]];
}
- (NSArray<NSString *> *)watched { return @[@"URL", @"loading", @"estimatedProgress", @"canGoBack", @"canGoForward", @"hasOnlySecureContent"]; }

- (void)viewLoaded {
    UIViewController *controller = self.controller;
    WKWebViewConfiguration *configuration = [CLASS(WKWebViewConfiguration) new];
    configuration.websiteDataStore = self.store;
    configuration.allowsInlineMediaPlayback = YES;
    configuration.dataDetectorTypes = WKDataDetectorTypePhoneNumber;
    web_ = [[CLASS(WKWebView) alloc] initWithFrame:controller.view.bounds configuration:configuration];
    web_.navigationDelegate = self;
    web_.UIDelegate = self;
    web_.allowsBackForwardNavigationGestures = YES;

    content_ = [CLASS(UIViewController) new];
    content_.view = web_;
    host_ = [CLASS(UILabel) new];
    host_.font = [CLASS(UIFont) systemFontOfSize:15];
    host_.lineBreakMode = NSLineBreakByTruncatingHead; // the end of a name tells whose it is
    host_.textAlignment = NSTextAlignmentCenter;
    content_.navigationItem.titleView = host_;
    back_ = [self button:@"chevron.backward" action:@selector(back)];
    forward_ = [self button:@"chevron.forward" action:@selector(forward)];
    share_ = [[CLASS(UIBarButtonItem) alloc] initWithBarButtonSystemItem:UIBarButtonSystemItemAction target:self action:@selector(share)];
    UIBarButtonItem *(^space)(void) = ^{ return [[CLASS(UIBarButtonItem) alloc] initWithBarButtonSystemItem:UIBarButtonSystemItemFlexibleSpace target:nil action:NULL]; };
    content_.toolbarItems = @[back_, space(), forward_, space(), share_];

    UINavigationController *bars = [[CLASS(UINavigationController) alloc] initWithRootViewController:content_];
    bars.toolbarHidden = NO;
    [controller addChildViewController:bars];
    bars.view.frame = controller.view.bounds;
    bars.view.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    [controller.view addSubview:bars.view];
    [bars didMoveToParentViewController:controller];
    // A page may have any colour, and the bars do not know when it is under them.
    bars.navigationBar.scrollEdgeAppearance = bars.navigationBar.standardAppearance;
    bars.toolbar.scrollEdgeAppearance = bars.toolbar.standardAppearance;

    progress_ = [[CLASS(UIProgressView) alloc] initWithProgressViewStyle:UIProgressViewStyleBar];
    progress_.translatesAutoresizingMaskIntoConstraints = NO;
    [bars.navigationBar addSubview:progress_];
    [progress_.leadingAnchor constraintEqualToAnchor:bars.navigationBar.leadingAnchor].active = YES;
    [progress_.trailingAnchor constraintEqualToAnchor:bars.navigationBar.trailingAnchor].active = YES;
    [progress_.bottomAnchor constraintEqualToAnchor:bars.navigationBar.bottomAnchor].active = YES;
    [self nameCloseButton];
    [self colour];
    for (NSString *key in self.watched) [web_ addObserver:self forKeyPath:key options:0 context:NULL];
    watching_ = YES;
    [self refresh];
}
- (UIBarButtonItem *)button:(NSString *)symbol action:(SEL)action {
    return [[CLASS(UIBarButtonItem) alloc] initWithImage:[CLASS(UIImage) systemImageNamed:symbol] style:UIBarButtonItemStylePlain target:self action:action];
}
- (void)nameCloseButton { // SFSafariViewControllerDismissButtonStyle: done, close, cancel
    const UIBarButtonSystemItem item = closeStyle_ == 1 ? UIBarButtonSystemItemClose : closeStyle_ == 2 ? UIBarButtonSystemItemCancel : UIBarButtonSystemItemDone;
    content_.navigationItem.leftBarButtonItem = [[CLASS(UIBarButtonItem) alloc] initWithBarButtonSystemItem:item target:self action:@selector(close)];
}
- (void)colour {
    UINavigationController *bars = content_.navigationController;
    if (!bars) return;
    if (bars_) {
        UINavigationBarAppearance *top = [CLASS(UINavigationBarAppearance) new];
        UIToolbarAppearance *bottom = [CLASS(UIToolbarAppearance) new];
        top.backgroundColor = bottom.backgroundColor = bars_;
        bars.navigationBar.standardAppearance = bars.navigationBar.scrollEdgeAppearance = top;
        bars.toolbar.standardAppearance = bars.toolbar.scrollEdgeAppearance = bottom;
    }
    bars.view.tintColor = controls_;
}

- (void)observeValueForKeyPath:(NSString *)key ofObject:(id)object change:(NSDictionary *)change context:(void *)context { [self refresh]; }
- (void)refresh {
    NSURL *url = failed_ ?: web_.URL ?: first_;
    NSMutableAttributedString *title = [[NSMutableAttributedString alloc] initWithString:url.host ?: url.absoluteString ?: @""];
    if (web_.hasOnlySecureContent && !failed_ && [url.scheme isEqualToString:@"https"]) {
        NSTextAttachment *lock = [CLASS(NSTextAttachment) textAttachmentWithImage:[CLASS(UIImage) systemImageNamed:@"lock.fill"
            withConfiguration:[CLASS(UIImageSymbolConfiguration) configurationWithPointSize:11]]];
        [title insertAttributedString:[[NSAttributedString alloc] initWithString:@" "] atIndex:0];
        [title insertAttributedString:[NSAttributedString attributedStringWithAttachment:lock] atIndex:0];
    }
    host_.attributedText = title;
    [host_ sizeToFit];
    progress_.hidden = !web_.loading;
    progress_.progress = (float)web_.estimatedProgress;
    back_.enabled = web_.canGoBack;
    forward_.enabled = web_.canGoForward;
    share_.enabled = url != nil;
    content_.navigationItem.rightBarButtonItem = [[CLASS(UIBarButtonItem) alloc] initWithBarButtonSystemItem:web_.loading ? UIBarButtonSystemItemStop : UIBarButtonSystemItemRefresh
                                                                                                      target:self action:web_.loading ? @selector(stop) : @selector(reload)];
    // A swipe from the edge goes back in the pages first, and closes the first of them.
    if ([self.delegate respondsToSelector:@selector(remoteViewController:setSwipeGestureEnabled:)])
        [self.delegate remoteViewController:self.controller setSwipeGestureEnabled:!web_.canGoBack];
}

// -[SFBrowserRemoteViewController _determineVisibilityIfNeeded] (0x1a8a5af48): the App is asked for its page once the user can
// see it. One that hides the view controller, to read cookies behind the back of the user, gets no page.
- (void)mayBeVisible {
    UIView *view = self.controller.view;
    if (asked_ || !view.window) return;
    for (UIView *each = view; each; each = each.superview)
        if (each.hidden || each.alpha < 0.01 || each.bounds.size.width < 1 || each.bounds.size.height < 1) return;
    asked_ = YES;
    [self.delegate remoteViewControllerDidLoadWebView:self.controller];
}

- (void)close { [self.delegate remoteViewControllerWillDismiss:self.controller]; }
- (void)back { [web_ goBack]; }
- (void)forward { [web_ goForward]; }
- (void)stop { [web_ stopLoading]; }
- (void)reload {
    if (failed_) [web_ loadRequest:[NSURLRequest requestWithURL:failed_]];
    else [web_ reload];
}

// The App adds its own activities and leaves out others (0x1a8a88ebc); it answers with -didFetchCustomActivities:….
- (void)share { [self.delegate remoteViewController:self.controller fetchActivityViewControllerInfoForURL:failed_ ?: web_.URL ?: first_ title:web_.title]; }
- (void)didFetchCustomActivities:(NSArray *)proxies excludedActivityTypes:(NSArray *)excluded { // 0x1a8a227a8
    NSMutableArray *activities = [NSMutableArray array];
    for (id proxy in proxies) {
        id activity = [[CLASS(SFHostApplicationCustomActivity) alloc] initWithActivityProxy:proxy];
        [activity setDelegate:self];
        [activities addObject:activity];
    }
    UIActivityViewController *sheet = [[CLASS(UIActivityViewController) alloc] initWithActivityItems:@[failed_ ?: web_.URL ?: first_] applicationActivities:activities];
    sheet.excludedActivityTypes = excluded;
    sheet.popoverPresentationController.barButtonItem = share_;
    [self.controller presentViewController:sheet animated:YES completion:nil];
}
- (void)safariActivity:(id)activity didFinish:(BOOL)finished { // 0x1a8a24120
    if (finished && [activity isKindOfClass:CLASS(SFHostApplicationCustomActivity)])
        [self.delegate remoteViewController:self.controller executeCustomActivityProxyID:@([[activity activityProxy] activityProxyID])];
}

// --- The pages ------------------------------------------------------------------------------------------------------
- (void)initialLoad:(BOOL)loaded { // 0x1a8a22f44, once
    if (answered_) return;
    answered_ = YES;
    [self.delegate remoteViewController:self.controller didFinishInitialLoad:loaded];
}

- (void)show:(NSError *)error of:(NSURL *)url {
    [self initialLoad:NO];
    failed_ = url ?: web_.URL ?: first_;
    id text = [(id)CLASS(UIContentUnavailableConfiguration) emptyConfiguration];
    [text setImage:[CLASS(UIImage) systemImageNamed:@"exclamationmark.triangle"]];
    // The process that loads pages wrote the text of the error, in its own language and not the one of the App.
    [text setText:([error.domain isEqualToString:NSURLErrorDomain] ? failure(error.code) : error).localizedDescription];
    [text setSecondaryText:failed_.host];
    [failure_ removeFromSuperview];
    failure_ = [[CLASS(UIContentUnavailableView) alloc] initWithConfiguration:text];
    failure_.backgroundColor = [CLASS(UIColor) systemBackgroundColor];
    failure_.frame = web_.bounds;
    failure_.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    [web_ addSubview:failure_];
    fprintf(stderr, "[web page] %s %ld\n", error.domain.UTF8String, (long)error.code); // not the address: it may hold a secret
    [self refresh];
}
- (void)webView:(WKWebView *)web didStartProvisionalNavigation:(WKNavigation *)navigation {
    [failure_ removeFromSuperview];
    failure_ = nil;
    failed_ = nil;
    [self refresh];
}
- (void)webView:(WKWebView *)web didReceiveServerRedirectForProvisionalNavigation:(WKNavigation *)navigation { // 0x1a8a23b6c
    if (!answered_ && web.URL) [self.delegate remoteViewController:self.controller initialLoadDidRedirectToURL:web.URL];
}
- (void)webView:(WKWebView *)web didFinishNavigation:(WKNavigation *)navigation { [self initialLoad:YES]; }
- (void)webView:(WKWebView *)web didFailProvisionalNavigation:(WKNavigation *)navigation withError:(NSError *)error { [self failed:error]; }
- (void)webView:(WKWebView *)web didFailNavigation:(WKNavigation *)navigation withError:(NSError *)error { [self failed:error]; }
- (void)failed:(NSError *)error {
    if ([error.domain isEqualToString:NSURLErrorDomain] && error.code == NSURLErrorCancelled) return; // by the user, or by the next page
    if ([error.domain isEqualToString:@"WebKitErrorDomain"] && error.code == 102) return;             // the policy below
    [self show:error of:error.userInfo[NSURLErrorFailingURLErrorKey]];
}
- (void)webViewWebContentProcessDidTerminate:(WKWebView *)web {
    [self show:[NSError errorWithDomain:@"WKErrorDomain" code:WKErrorWebContentProcessTerminated userInfo:nil] of:web.URL];
}

- (void)webView:(WKWebView *)web decidePolicyForNavigationAction:(WKNavigationAction *)action decisionHandler:(void (^)(WKNavigationActionPolicy))decide {
    NSURL *url = action.request.URL;
    if (!url.scheme || (action.targetFrame && !action.targetFrame.mainFrame) || [@[@"http", @"https", @"about", @"blob", @"data"] containsObject:url.scheme.lowercaseString]) {
        decide(WKNavigationActionPolicyAllow);
        return;
    }
    decide(WKNavigationActionPolicyCancel);
    [self leaveFor:url clicked:action.navigationType == WKNavigationTypeLinkActivated];
}
- (void)leaveFor:(NSURL *)url clicked:(BOOL)clicked {
    // -[SFBrowserServiceViewController _redirectToHostAppWithNavigationResult:options:] 0x1a8a2312c: the address that a login
    // waits for (0x1a8a22fdc), then one that the App opens anyway (0x1a8a231e4).
    BOOL own = callbackScheme_ && [url.scheme caseInsensitiveCompare:callbackScheme_] == NSOrderedSame;
    for (NSDictionary *type in [NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleURLTypes"])
        for (NSString *scheme in type[@"CFBundleURLSchemes"]) own |= [url.scheme caseInsensitiveCompare:scheme] == NSOrderedSame;
    if (own) {
        [self.delegate remoteViewController:self.controller hostApplicationOpenURL:url];
        return;
    }
    void (^nobody)(void) = ^{
        [self say:failure(NSURLErrorUnsupportedURL).localizedDescription prompt:nil cancel:NO done:nil];
    };
    if (!clicked) { nobody(); return; }
    [[CLASS(UIApplication) sharedApplication] openURL:url options:@{} completionHandler:^(BOOL opened) { if (!opened) nobody(); }];
}
- (void)webView:(WKWebView *)web decidePolicyForNavigationResponse:(WKNavigationResponse *)response decisionHandler:(void (^)(WKNavigationResponsePolicy))decide {
    decide(response.canShowMIMEType ? WKNavigationResponsePolicyAllow : WKNavigationResponsePolicyCancel);
    if (response.canShowMIMEType || !response.forMainFrame) return;
    refused([@"a download of " stringByAppendingString:response.response.MIMEType ?: @"unknown type"]);
    [self show:failure(NSURLErrorCannotDecodeContentData) of:response.response.URL];
}

// There is one page: what would be a new window takes its place.
- (WKWebView *)webView:(WKWebView *)web createWebViewWithConfiguration:(WKWebViewConfiguration *)configuration
    forNavigationAction:(WKNavigationAction *)action windowFeatures:(WKWindowFeatures *)features {
    if (action.request.URL.absoluteString.length) [web loadRequest:action.request];
    return nil;
}

// alert(), confirm() and prompt()
- (void)say:(NSString *)text prompt:(NSString *)value cancel:(BOOL)cancel done:(void (^)(NSString *))done {
    UIAlertController *box = [CLASS(UIAlertController) alertControllerWithTitle:web_.URL.host message:text preferredStyle:UIAlertControllerStyleAlert];
    if (value) [box addTextFieldWithConfigurationHandler:^(UITextField *field) { field.text = value; }];
    __weak UIAlertController *weak = box;
    if (cancel) [box addAction:[CLASS(UIAlertAction) actionWithTitle:word(@"Cancel") style:UIAlertActionStyleCancel
                                                             handler:^(UIAlertAction *action) { if (done) done(nil); }]];
    [box addAction:[CLASS(UIAlertAction) actionWithTitle:word(@"OK") style:UIAlertActionStyleDefault
                                                 handler:^(UIAlertAction *action) { if (done) done(weak.textFields.firstObject.text ?: @""); }]];
    UIViewController *controller = self.controller;
    if (controller.view.window && !controller.presentedViewController) [controller presentViewController:box animated:YES completion:nil];
    else if (done) done(nil); // WebKit waits for an answer
}
- (void)webView:(WKWebView *)web runJavaScriptAlertPanelWithMessage:(NSString *)message initiatedByFrame:(WKFrameInfo *)frame completionHandler:(void (^)(void))done {
    [self say:message prompt:nil cancel:NO done:^(NSString *text) { done(); }];
}
- (void)webView:(WKWebView *)web runJavaScriptConfirmPanelWithMessage:(NSString *)message initiatedByFrame:(WKFrameInfo *)frame completionHandler:(void (^)(BOOL))done {
    [self say:message prompt:nil cancel:YES done:^(NSString *text) { done(text != nil); }];
}
- (void)webView:(WKWebView *)web runJavaScriptTextInputPanelWithPrompt:(NSString *)prompt defaultText:(NSString *)value initiatedByFrame:(WKFrameInfo *)frame
    completionHandler:(void (^)(NSString *))done {
    [self say:prompt prompt:value ?: @"" cancel:YES done:done];
}
@end

// --- The view controller in place of the one of the service ------------------------------------------------------------
static const void *pageKey = &pageKey;
static Class controllerClass;

static IPAWebPage *pageOf(id controller) { return objc_getAssociatedObject(controller, pageKey); }
static void callSuper(id controller, SEL command) {
    struct objc_super target = {controller, class_getSuperclass(controllerClass)};
    ((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&target, command);
}
static void didLoad(id controller, SEL command) { callSuper(controller, command); [pageOf(controller) viewLoaded]; }
static void didLayOut(id controller, SEL command) { callSuper(controller, command); [pageOf(controller) mayBeVisible]; }
static void didAppear(id controller, SEL command, BOOL animated) {
    struct objc_super target = {controller, class_getSuperclass(controllerClass)};
    ((void (*)(struct objc_super *, SEL, BOOL))objc_msgSendSuper)(&target, command, animated);
    [pageOf(controller) mayBeVisible];
}
static id proxyOf(id controller, SEL command) { return pageOf(controller); }
static void setDelegateOf(id controller, SEL command, id delegate) { pageOf(controller).delegate = delegate; }

// UIKit asks a view controller for the remote one inside it, to tell the other process of its sheet (-_setSheetConfiguration:).
// There is no other process.
static id (*containedController)(id, SEL);
static id containedRemoteController(id page, SEL command) {
    id contained = containedController(page, command);
    return [contained isKindOfClass:controllerClass] ? nil : contained;
}

static UIViewController *pageController(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        Method contained = class_getInstanceMethod(CLASS(SFSafariViewController), sel_registerName("_containedRemoteViewController"));
        if (contained) {
            containedController = (void *)method_getImplementation(contained);
            method_setImplementation(contained, (IMP)containedRemoteController);
        } else unsupported(@"-[SFSafariViewController _containedRemoteViewController]");
        controllerClass = objc_allocateClassPair(CLASS(UIViewController), "IPAWebPageController", 0);
        class_addMethod(controllerClass, @selector(viewDidLoad), (IMP)didLoad, "v@:");
        class_addMethod(controllerClass, @selector(viewDidLayoutSubviews), (IMP)didLayOut, "v@:");
        class_addMethod(controllerClass, @selector(viewDidAppear:), (IMP)didAppear, "v@:B");
        class_addMethod(controllerClass, sel_registerName("serviceViewControllerProxy"), (IMP)proxyOf, "@@:");
        class_addMethod(controllerClass, @selector(setDelegate:), (IMP)setDelegateOf, "v@:@");
        objc_registerClassPair(controllerClass);
    });
    UIViewController *controller = [controllerClass new];
    IPAWebPage *page = [IPAWebPage new];
    page.controller = controller;
    objc_setAssociatedObject(controller, pageKey, page, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    return controller;
}

// --- Installation ---------------------------------------------------------------------------------------------------
static id (*requestService)(id, SEL, NSString *, NSString *, void (^)(UIViewController *, NSError *));
static id requestViewController(id remote, SEL command, NSString *name, NSString *service, void (^connected)(UIViewController *, NSError *)) {
    if (![name isEqualToString:@"SFBrowserServiceViewController"] || ![service isEqualToString:@"com.apple.SafariViewService"] || !CLASS(WKWebView))
        return requestService(remote, command, name, service, connected);
    __block BOOL cancelled = NO; // both on the main thread
    dispatch_async(dispatch_get_main_queue(), ^{ if (!cancelled) connected(pageController(), nil); });
    return [CLASS(_UIAsyncInvocation) invocationWithBlock:^{ cancelled = YES; }];
}

void ipa_install_web_pages(void) {
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        // In UIKitCore, which is always there: SafariServices may come later.
        Class remote = object_getClass(CLASS(_UIRemoteViewController));
        Method request = class_getInstanceMethod(remote, sel_registerName("requestViewController:fromServiceWithBundleIdentifier:connectionHandler:"));
        if (!request || strcmp(method_getTypeEncoding(request), "@40@0:8@16@24@?32")) {
            unsupported(@"+[_UIRemoteViewController requestViewController:fromServiceWithBundleIdentifier:connectionHandler:]");
            return;
        }
        requestService = (void *)method_getImplementation(request);
        method_setImplementation(request, (IMP)requestViewController);
    });
}
