// The pasteboard of an App: what it copies it can paste, without a question.
//   general: a string, two strings, a web address, data of a type of its own, a picture
//   with a name: kept by pasted under the team of the App, also after the App has let go of it
// Everything goes through pasted; the contents come back through NSFileCoordinator.
#import <UIKit/UIKit.h>
#include <stdio.h>
#include <stdlib.h>

static void result(const char *what, BOOL right) {
    printf("%s %s\n", what, right ? "comes back" : "IS LOST");
    fflush(stdout);
}

static void check(void) {
    UIPasteboard *board = UIPasteboard.generalPasteboard;
    const NSInteger before = board.changeCount;
    NSString *words = @"复制 and paste 😀";
    board.string = words;
    result("string", [board.string isEqualToString:words] && board.hasStrings);
    result("change count", board.changeCount == before + 1);
    board.strings = @[@"one", @"two"];
    result("two strings", [board.strings isEqualToArray:@[@"one", @"two"]] && board.numberOfItems == 2);
    board.URL = [NSURL URLWithString:@"https://example.com/a?b=c"];
    result("address", [board.URL.absoluteString isEqualToString:@"https://example.com/a?b=c"] && board.hasURLs);
    NSMutableData *bytes = [NSMutableData dataWithLength:300000];
    arc4random_buf(bytes.mutableBytes, bytes.length);
    [board setData:bytes forPasteboardType:@"dev.ipaworkbench.bytes"];
    result("data", [[board dataForPasteboardType:@"dev.ipaworkbench.bytes"] isEqualToData:bytes]);
    UIGraphicsImageRenderer *renderer = [[UIGraphicsImageRenderer alloc] initWithSize:CGSizeMake(40, 30)];
    board.image = [renderer imageWithActions:^(UIGraphicsImageRendererContext *context) {
        [UIColor.redColor setFill];
        [context fillRect:CGRectMake(0, 0, 40, 30)];
    }];
    UIImage *picture = board.image;
    result("picture", board.hasImages && picture.size.width * picture.scale == 40 * UIScreen.mainScreen.scale);
    @autoreleasepool {
        [UIPasteboard pasteboardWithName:@"dev.ipaworkbench.slot" create:YES].string = @"kept";
    }
    result("name", [[UIPasteboard pasteboardWithName:@"dev.ipaworkbench.slot" create:NO].string isEqualToString:@"kept"]);
    [UIPasteboard removePasteboardWithName:@"dev.ipaworkbench.slot"];
    result("general after all", board.hasImages);
    printf("pasteboard finished\n");
    exit(0);
}

@interface AppDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation AppDelegate
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [UIViewController new];
    [self.window makeKeyAndVisible];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 300 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{ check(); });
    return YES;
}
@end

int main(int argc, char *argv[]) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, @"AppDelegate"); }
}
