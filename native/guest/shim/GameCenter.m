// The pages of Game Center on a device without their extensions.
//
// The sign-in page and the dashboard with leaderboards and achievements are extension processes. pkd finds and starts
// extensions. It does not run here, so the host view controllers in the App get nil for their extension, and their setup methods
// then return without a word (21D61 GameCenterUI 0x1afa43c50, 0x1af9c7720):
//  - For a player who is not signed in, while the server can be reached, GameKit makes the sign-in page before it answers
//    (0x1afa4f634). The authenticateHandler of the App was never called, and a game that starts after the answer never started.
//  - The dashboard is shown by the App. It stayed empty over the whole screen, without a button to close it.
//
// GameKit has a way for a page that does not come up: its controller gets -extensionDidFinishWithError: with the reason. The
// authenticateHandler is then called with GKErrorNotAuthenticated (GameCenterUICore 0x2078a1d80), and the delegate of the
// dashboard hears that it is finished. A missing extension takes that way here. Nobody is signed in, and that is what the App hears.
//
// The pages that find players do not get this far: for a player who is not signed in they show an alert of their own.
#import <Foundation/Foundation.h>
#import <objc/runtime.h>

extern uint64_t ipa_bridge(uint64_t, uint64_t, uint64_t, uint64_t);

@interface NSObject (IPAGameCenter)
+ (id)extensionWithIdentifier:(NSString *)identifier error:(NSError **)error; // NSExtension
- (void)extensionDidFinishWithError:(NSError *)error;
- (id)transitionCoordinator; // UIViewController
- (BOOL)animateAlongsideTransition:(void (^)(id))animation completion:(void (^)(id))completion;
@end

static struct page {
    const char *name, *setup;    // the controller in the App and its method that looks for the extension
    const char *host, *extension; // where it asks for it
    NSString *__unsafe_unretained identifier;
    void (*original)(id, SEL);
} pages[] = {
    {"GKHostedAuthenticateViewController", "_setupExtensionHostViewController", "GKAuthenticateHostViewController", "authenticateExtension",
     @"com.apple.GameCenterUI.GameCenterAuthenticateExtension"},
    {"GKGameCenterViewController", "_setupRemoteViewController", "GKDashboardHostViewController", "dashboardExtension",
     @"com.apple.GameCenterUI.GameCenterDashboardExtension"},
};
enum { kPages = sizeof pages / sizeof *pages };

static struct page *pageOf(id controller) {
    for (int i = 0; i < kPages; ++i) {
        Class owner = objc_lookUpClass(pages[i].name);
        if (owner && [controller isKindOfClass:owner]) return &pages[i];
    }
    return NULL;
}

static const char kFinishing; // the page is about to be told
static void setupPage(id controller, SEL command) {
    struct page *page = pageOf(controller);
    Class host = objc_lookUpClass(page->host);
    Method method = host ? class_getClassMethod(host, sel_registerName(page->extension)) : NULL;
    if (!method || ((id (*)(id, SEL))method_getImplementation(method))(host, method_getName(method))) {
        page->original(controller, command);
        return;
    }
    // -viewWillAppear: sets the page up again when it has no extension yet (0x1af9c7238). The App hears of it once.
    if (objc_getAssociatedObject(controller, &kFinishing)) return;
    objc_setAssociatedObject(controller, &kFinishing, @YES, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    NSError *error = nil; // PlugInKit's reason
    [objc_lookUpClass("NSExtension") extensionWithIdentifier:page->identifier error:&error];
    // Not at once: the caller is still setting the controller up, and the App may be in the middle of showing it. UIKit does not
    // close a page before it is there. The original answer comes later too.
    dispatch_async(dispatch_get_main_queue(), ^{
        void (^finish)(id) = ^(id context) {
            objc_setAssociatedObject(controller, &kFinishing, nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC); // it may be shown again
            [controller extensionDidFinishWithError:error];
        };
        id shown = [controller transitionCoordinator];
        if (!shown || ![shown animateAlongsideTransition:nil completion:finish]) finish(nil);
    });
}

// GameKit may be loaded late, by the App or by an engine. Each page sends this one to itself (0x1afa43b5c, 0x1af9c7680)
// just before it looks for its extension. It is out of use since iOS 7, so few others send it.
static void (*setFullScreen)(id, SEL, BOOL);
static void wantsFullScreen(id controller, SEL command, BOOL wants) {
    setFullScreen(controller, command, wants);
    struct page *page = pageOf(controller);
    if (!page || page->original) return;
    Method method = class_getInstanceMethod(objc_lookUpClass(page->name), sel_registerName(page->setup));
    if (!method) {
        NSString *text = [NSString stringWithFormat:@"-[%s %s]", page->name, page->setup];
        ipa_bridge(2, (uintptr_t)text.UTF8String, 0, 0);
        return;
    }
    page->original = (void (*)(id, SEL))method_getImplementation(method);
    method_setImplementation(method, (IMP)setupPage);
}

void ipa_install_game_center(void) {
    Class controller = objc_lookUpClass("UIViewController");
    if (!controller) return; // no UIKit
    Method method = class_getInstanceMethod(controller, sel_registerName("setWantsFullScreenLayout:"));
    if (!method) {
        ipa_bridge(2, (uintptr_t)"-[UIViewController setWantsFullScreenLayout:]", 0, 0);
        return;
    }
    setFullScreen = (void (*)(id, SEL, BOOL))method_getImplementation(method);
    method_setImplementation(method, (IMP)wantsFullScreen);
}
