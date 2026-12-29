// The on-screen keyboard for Chinese: its candidates come from the input method in the kbd of the system. The text
// view says what it holds after every change, and whether a part of it is still being composed.
#import <UIKit/UIKit.h>
#include <stdio.h>

@interface AppDelegate : UIResponder <UIApplicationDelegate, UITextViewDelegate>
@property (nonatomic, strong) UIWindow *window;
@end
@implementation AppDelegate
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *controller = [UIViewController new];
    controller.view.backgroundColor = UIColor.whiteColor;
    self.window.rootViewController = controller;
    UITextView *text = [[UITextView alloc] initWithFrame:CGRectMake(20, 80, 350, 200)];
    text.font = [UIFont systemFontOfSize:28];
    text.delegate = self;
    [controller.view addSubview:text];
    [NSNotificationCenter.defaultCenter addObserverForName:UIKeyboardDidShowNotification object:nil queue:nil usingBlock:^(NSNotification *note) {
        printf("keyboard %s\n", text.textInputMode.primaryLanguage.UTF8String);
        fflush(stdout);
    }];
    [self.window makeKeyAndVisible];
    dispatch_async(dispatch_get_main_queue(), ^{ [text becomeFirstResponder]; });
    return YES;
}
- (void)textViewDidChange:(UITextView *)text {
    printf("text '%s'%s\n", text.text.UTF8String, text.markedTextRange ? " composing" : "");
    fflush(stdout);
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(AppDelegate.class)); }
}
