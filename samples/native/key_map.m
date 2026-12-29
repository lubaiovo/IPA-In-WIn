// Observe UIKit's actual contacts, including fingers cancelled by the host.
#import <UIKit/UIKit.h>

@interface KeyMapPage : UIViewController
@end
@implementation KeyMapPage
- (void)pressesBegan:(NSSet<UIPress *> *)presses withEvent:(UIPressesEvent *)event {
    for (UIPress *press in presses) printf("press %ld down\n", (long)press.key.keyCode);
    fflush(stdout);
    [super pressesBegan:presses withEvent:event];
}
- (void)pressesEnded:(NSSet<UIPress *> *)presses withEvent:(UIPressesEvent *)event {
    for (UIPress *press in presses) printf("press %ld up\n", (long)press.key.keyCode);
    fflush(stdout);
    [super pressesEnded:presses withEvent:event];
}
@end

@interface KeyMapWindow : UIWindow
@end
@implementation KeyMapWindow
- (void)sendEvent:(UIEvent *)event {
    if (event.type == UIEventTypeTouches) {
        for (UITouch *touch in event.allTouches) {
            const char *phase;
            switch (touch.phase) {
                case UITouchPhaseBegan: phase = "down"; break;
                case UITouchPhaseMoved: phase = "move"; break;
                case UITouchPhaseEnded: phase = "up"; break;
                case UITouchPhaseCancelled: phase = "cancel"; break;
                default: continue;
            }
            CGPoint p = [touch locationInView:self];
            printf("finger %p %s %.2f %.2f\n", (__bridge void *)touch, phase, p.x, p.y);
        }
        fflush(stdout);
    }
    [super sendEvent:event];
}
@end

@interface KeyMapDelegate : UIResponder <UIApplicationDelegate, UITextFieldDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation KeyMapDelegate
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[KeyMapWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController = [KeyMapPage new];
    UIView *page = self.window.rootViewController.view;
    page.backgroundColor = UIColor.darkGrayColor;
    page.multipleTouchEnabled = YES;
    UITextField *field = [[UITextField alloc] initWithFrame:CGRectMake(30, 60, 300, 50)];
    field.backgroundColor = UIColor.whiteColor;
    field.autocorrectionType = UITextAutocorrectionTypeNo;
    field.autocapitalizationType = UITextAutocapitalizationTypeNone;
    field.delegate = self;
    [field addTarget:self action:@selector(changed:) forControlEvents:UIControlEventEditingChanged];
    [page addSubview:field];
    [self.window makeKeyAndVisible];
    puts("key map ready");
    fflush(stdout);
    return YES;
}
- (void)textFieldDidBeginEditing:(UITextField *)textField { puts("editing"); fflush(stdout); }
- (void)changed:(UITextField *)field { printf("typed %s\n", field.text.UTF8String); fflush(stdout); }
- (BOOL)textFieldShouldReturn:(UITextField *)textField {
    [textField resignFirstResponder];
    puts("resigned");
    fflush(stdout);
    return YES;
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(KeyMapDelegate.class)); }
}
