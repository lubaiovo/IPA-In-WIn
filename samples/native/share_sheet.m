// The share sheet: UIActivityViewController over an App's own screen. Tapping the upper half of the screen shares a text
// and an address, along with an App to share to and an action that the App made itself, the lower half a picture. Each
// line says what the App learned: that the sheet is there, how the completion handler was called, what the pasteboard
// holds then. SHARE_DUMP=1 prints the views of the sheet.
#import <UIKit/UIKit.h>
#include <stdio.h>
#include <stdlib.h>

@interface ShareSheetDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow* window;
@property(nonatomic) NSInteger changes;
@end

// An activity of the App, for the row of Apps or for the list of actions.
@interface OwnActivity : UIActivity
@end
@implementation OwnActivity
- (UIActivityType)activityType { return NSStringFromClass(self.class); }
- (NSString*)activityTitle { return self.class.activityCategory == UIActivityCategoryShare ? @"Own App" : @"Own Action"; }
- (UIImage*)activityImage { return [UIImage systemImageNamed:@"star.fill"]; }
- (BOOL)canPerformWithActivityItems:(NSArray*)items { return YES; }
- (void)prepareWithActivityItems:(NSArray*)items { printf("own activity %s got %d items\n", self.activityType.UTF8String, (int)items.count); }
- (void)performActivity { [self activityDidFinish:YES]; }
@end
@interface OwnApp : OwnActivity
@end
@implementation OwnApp
+ (UIActivityCategory)activityCategory { return UIActivityCategoryShare; }
@end

static void dump(UIView* view, int depth) {
    if (depth > 40) return;
    const CGRect f = [view convertRect:view.bounds toView:nil];
    NSString* text = [view respondsToSelector:@selector(text)] ? [(id)view text] : view.accessibilityLabel;
    printf("%*s%s %.0f,%.0f %.0fx%.0f%s%s%s\n", depth, "", object_getClassName(view), f.origin.x, f.origin.y, f.size.width, f.size.height,
           view.hidden || view.alpha < 0.01 ? " hidden" : "", text.length ? " " : "", text.length ? text.UTF8String : "");
    for (UIView* child in view.subviews) dump(child, depth + 1);
}

@implementation ShareSheetDelegate
- (BOOL)application:(UIApplication*)application didFinishLaunchingWithOptions:(NSDictionary*)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController* root = [UIViewController new];
    root.view.backgroundColor = UIColor.systemTealColor;
    [root.view addGestureRecognizer:[[UITapGestureRecognizer alloc] initWithTarget:self action:@selector(tapped:)]];
    self.window.rootViewController = root;
    [self.window makeKeyAndVisible];
    self.changes = UIPasteboard.generalPasteboard.changeCount;
    printf("share sample ready\n");
    fflush(stdout);
    if (getenv("SHARE_AT_ONCE")) dispatch_async(dispatch_get_main_queue(), ^{ [self share:@[@"Hello from the App", [NSURL URLWithString:@"https://example.com/page"]]]; });
    return YES;
}

- (void)tapped:(UITapGestureRecognizer*)tap {
    if ([tap locationInView:tap.view].y < tap.view.bounds.size.height / 2) {
        [self share:@[@"Hello from the App", [NSURL URLWithString:@"https://example.com/page"]]];
        return;
    }
    UIGraphicsImageRenderer* renderer = [[UIGraphicsImageRenderer alloc] initWithSize:CGSizeMake(120, 80)];
    [self share:@[[renderer imageWithActions:^(UIGraphicsImageRendererContext* context) {
        [UIColor.orangeColor setFill];
        UIRectFill(CGRectMake(0, 0, 120, 80));
    }]]];
}

- (void)share:(NSArray*)items {
    UIActivityViewController* sheet = [[UIActivityViewController alloc] initWithActivityItems:items
        applicationActivities:items.count > 1 ? @[[OwnActivity new], [OwnApp new]] : nil];
    sheet.completionWithItemsHandler = ^(UIActivityType type, BOOL completed, NSArray* returned, NSError* error) {
        UIPasteboard* board = UIPasteboard.generalPasteboard;
        printf("share completed %d type %s error %s\n", completed, type.UTF8String ?: "none", error ? error.description.UTF8String : "none");
        if (completed && [type isEqual:UIActivityTypeCopyToPasteboard])
            printf("pasteboard changed %d text %s url %s images %d\n", board.changeCount != self.changes, board.string.UTF8String ?: "none",
                   board.URL.absoluteString.UTF8String ?: "none", (int)board.images.count);
        self.changes = board.changeCount;
        fflush(stdout);
    };
    printf("share asked for\n");
    fflush(stdout);
    [self.window.rootViewController presentViewController:sheet animated:YES completion:^{
        const CGRect f = [sheet.view convertRect:sheet.view.bounds toView:nil];
        printf("share sheet presented %d at %.0f,%.0f %.0fx%.0f\n", self.window.rootViewController.presentedViewController == sheet,
               f.origin.x, f.origin.y, f.size.width, f.size.height);
        fflush(stdout);
        if (getenv("SHARE_DUMP"))
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{ dump(self.window, 0); fflush(stdout); });
    }];
}
@end

int main(int argc, char* argv[]) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(ShareSheetDelegate.class)); }
}
