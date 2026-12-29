// Offscreen drag destination for tests/verify_window_drop.py.
#import <UIKit/UIKit.h>
#import <WebKit/WebKit.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define SAY(...) do { printf(__VA_ARGS__); printf("\n"); fflush(stdout); } while (0)

@interface Root : UIViewController <UIDropInteractionDelegate, UIDragInteractionDelegate, UITextViewDelegate, WKScriptMessageHandler>
@end

@implementation Root
- (void)viewDidLoad {
    [super viewDidLoad];
    self.view.backgroundColor = UIColor.whiteColor;
    UIView *receiver = [[UIView alloc] initWithFrame:CGRectMake(0, 60, 390, 140)];
    [receiver addInteraction:[[UIDropInteraction alloc] initWithDelegate:self]];
    [self.view addSubview:receiver];
    UITextField *field = [[UITextField alloc] initWithFrame:CGRectMake(15, 210, 360, 60)];
    [field addTarget:self action:@selector(changed:) forControlEvents:UIControlEventEditingChanged];
    [self.view addSubview:field];
    UITextView *view = [[UITextView alloc] initWithFrame:CGRectMake(15, 275, 360, 90)];
    view.delegate = self;
    [self.view addSubview:view];
    if (getenv("DROP_SOURCE")) {
        UIView *source = [[UIView alloc] initWithFrame:CGRectMake(20, 400, 350, 170)];
        source.backgroundColor = UIColor.redColor;
        UIDragInteraction *drag = [[UIDragInteraction alloc] initWithDelegate:self];
        drag.enabled = YES;
        [source addInteraction:drag];
        [self.view addSubview:source];
    }
    if (getenv("DROP_WEB")) {
        WKWebViewConfiguration *config = [WKWebViewConfiguration new];
        [config.userContentController addScriptMessageHandler:self name:@"say"];
        WKWebView *web = [[WKWebView alloc] initWithFrame:CGRectMake(0, 370, 390, 350) configuration:config];
        [self.view addSubview:web];
        [web loadHTMLString:@"<meta name=viewport content='width=device-width'>"
            "<div id=d style='height:100px'>Drop</div><input id=f type=file style='height:90px;width:350px'>"
            "<script>const say=v=>webkit.messageHandlers.say.postMessage(v);"
            "d.ondragover=e=>e.preventDefault();d.ondrop=e=>{e.preventDefault();say('drop '+e.dataTransfer.getData('text/plain'))};"
            "f.onchange=async()=>say('file '+f.files[0].name+' '+await f.files[0].text());say('ready')</script>"
            baseURL:[NSURL URLWithString:@"https://drop.test/"]];
    }
}
- (void)viewDidAppear:(BOOL)animated {
    [super viewDidAppear:animated];
    SAY("drop ready");
}
- (void)userContentController:(WKUserContentController *)controller didReceiveScriptMessage:(WKScriptMessage *)message {
    SAY("web %s", [message.body UTF8String]);
}
- (void)changed:(UITextField *)field { SAY("field %s", field.text.UTF8String); }
- (void)textViewDidChange:(UITextView *)view { SAY("view %s", view.text.UTF8String); }
- (NSArray<UIDragItem *> *)dragInteraction:(UIDragInteraction *)interaction itemsForBeginningSession:(id<UIDragSession>)session {
    SAY("source requested");
    NSItemProvider *p = nil;
    if (!strcmp(getenv("DROP_SOURCE"), "image")) {
        UIGraphicsImageRenderer *renderer = [[UIGraphicsImageRenderer alloc] initWithSize:CGSizeMake(32, 16)];
        UIImage *image = [renderer imageWithActions:^(UIGraphicsImageRendererContext *ctx) {
            [UIColor.redColor setFill];
            [ctx fillRect:CGRectMake(0, 0, 32, 16)];
        }];
        p = [[NSItemProvider alloc] initWithObject:image];
    } else p = [[NSItemProvider alloc] initWithObject:@"Hello 拖放🚲"];
    return @[[[UIDragItem alloc] initWithItemProvider:p]];
}
- (void)dragInteraction:(UIDragInteraction *)interaction sessionWillBegin:(id<UIDragSession>)session {
    SAY("source begin");
}
- (BOOL)dragInteraction:(UIDragInteraction *)interaction sessionIsRestrictedToDraggingApplication:(id<UIDragSession>)session {
    SAY("source asked");
    return !strcmp(getenv("DROP_SOURCE"), "restricted");
}
- (void)dragInteraction:(UIDragInteraction *)interaction session:(id<UIDragSession>)session didEndWithOperation:(UIDropOperation)operation {
    SAY("source end %ld", (long)operation);
}
- (BOOL)dropInteraction:(UIDropInteraction *)interaction canHandleSession:(id<UIDropSession>)session {
    SAY("can %lu local=%d move=%d", (unsigned long)session.items.count, !!session.localDragSession, session.allowsMoveOperation);
    return [session hasItemsConformingToTypeIdentifiers:@[@"public.item"]];
}
- (void)dropInteraction:(UIDropInteraction *)interaction sessionDidEnter:(id<UIDropSession>)session {
    SAY("enter %s", NSStringFromClass([session class]).UTF8String);
    NSItemProvider *provider = session.items.firstObject.itemProvider;
    if (provider.suggestedName.length) SAY("unexpected name");
    if ([provider hasItemConformingToTypeIdentifier:@"public.utf8-plain-text"])
        [provider loadDataRepresentationForTypeIdentifier:@"public.utf8-plain-text" completionHandler:^(NSData *data, NSError *error) {
            SAY("hover data %lu", (unsigned long)data.length);
        }];
}
- (UIDropProposal *)dropInteraction:(UIDropInteraction *)interaction sessionDidUpdate:(id<UIDropSession>)session {
    if (getenv("DROP_SLOW")) usleep(150000); // slower than the mouse
    CGPoint at = [session locationInView:interaction.view];
    UIDropOperation op = at.x < 60 ? UIDropOperationForbidden : at.x > 330 ? UIDropOperationCancel : UIDropOperationCopy;
    SAY("update %ld", (long)op);
    return [[UIDropProposal alloc] initWithDropOperation:op];
}
- (void)dropInteraction:(UIDropInteraction *)interaction sessionDidExit:(id<UIDropSession>)session { SAY("exit"); }
- (void)dropInteraction:(UIDropInteraction *)interaction sessionDidEnd:(id<UIDropSession>)session { SAY("end"); }
- (void)dropInteraction:(UIDropInteraction *)interaction performDrop:(id<UIDropSession>)session {
    SAY("perform %lu", (unsigned long)session.items.count);
    NSItemProvider *p = session.items.firstObject.itemProvider;
    if (p.suggestedName.length) {
        // Request in performDrop. The load finishes asynchronously.
        for (UIDragItem *item in session.items) {
            NSItemProvider *provider = item.itemProvider;
            NSString *name = provider.suggestedName;
            [provider loadFileRepresentationForTypeIdentifier:provider.registeredTypeIdentifiers.firstObject
                completionHandler:^(NSURL *url, NSError *error) {
                    BOOL folder = NO;
                    if (url) [NSFileManager.defaultManager fileExistsAtPath:url.path isDirectory:&folder];
                    if (folder) url = [url URLByAppendingPathComponent:@"sub/a.txt"];
                    FILE *file = url ? fopen(url.fileSystemRepresentation, "rb") : NULL;
                    long length = -1;
                    int last = -1;
                    if (file) {
                        fseek(file, 0, SEEK_END);
                        length = ftell(file);
                        if (length > 0 && !fseek(file, -1, SEEK_END)) last = fgetc(file);
                        fclose(file);
                    }
                    SAY("received %s %ld %d", name.UTF8String, length, last);
                }];
        }
    } else if ([session canLoadObjectsOfClass:UIImage.class]) {
        [session loadObjectsOfClass:UIImage.class completion:^(NSArray *images) {
            UIImage *image = images.firstObject;
            SAY("image %.0fx%.0f", image.size.width, image.size.height);
        }];
    } else if ([session canLoadObjectsOfClass:NSURL.class]) {
        [session loadObjectsOfClass:NSURL.class completion:^(NSArray *urls) {
            SAY("url %s", [[urls.firstObject absoluteString] UTF8String]);
        }];
    } else if ([p hasItemConformingToTypeIdentifier:@"public.html"]) {
        [p loadDataRepresentationForTypeIdentifier:@"public.html" completionHandler:^(NSData *data, NSError *error) {
            SAY("html %s", [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding].UTF8String);
        }];
    } else {
        [session loadObjectsOfClass:NSString.class completion:^(NSArray *strings) {
            SAY("text %s", [strings.firstObject UTF8String]);
        }];
    }
}
- (UITargetedDragPreview *)dropInteraction:(UIDropInteraction *)interaction previewForDroppingItem:(UIDragItem *)item
                               withDefault:(UITargetedDragPreview *)preview {
    SAY("preview");
    return preview;
}
- (void)dropInteraction:(UIDropInteraction *)interaction item:(UIDragItem *)item willAnimateDropWithAnimator:(id<UIDragAnimating>)animator {
    [animator addCompletion:^(UIViewAnimatingPosition position) { SAY("animated"); }];
}
- (void)dropInteraction:(UIDropInteraction *)interaction concludeDrop:(id<UIDropSession>)session { SAY("conclude"); }
@end

@interface Delegate : UIResponder <UIApplicationDelegate>
@property(nonatomic) UIWindow *window;
@end
@implementation Delegate
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [Root new];
    [self.window makeKeyAndVisible];
    return YES;
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, @"Delegate"); }
}
