// What the keyboard, the input method and the wheel of the PC do to ordinary UIKit views: a list, a view that turns
// pages, a text field and a text view. Everything that happens is printed.
#import <UIKit/UIKit.h>
#include <stdio.h>
#include <stdlib.h>

#define SAY(...) do { printf(__VA_ARGS__); fflush(stdout); } while (0)

// Takes pictures, as the text field of a chat does. Command-E copies a picture whose right half is transparent.
@interface Chat : UITextView
@end
@implementation Chat
- (BOOL)canPerformAction:(SEL)action withSender:(id)sender {
    return (action == @selector(paste:) && UIPasteboard.generalPasteboard.hasImages) || [super canPerformAction:action withSender:sender];
}
- (void)paste:(id)sender {
    UIImage *image = UIPasteboard.generalPasteboard.image;
    if (!image) { [super paste:sender]; return; }
    uint8_t dots[8] = {0};
    CGColorSpaceRef colors = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef context = CGBitmapContextCreate(dots, 2, 1, 8, 8, colors, (CGBitmapInfo)kCGImageAlphaPremultipliedLast);
    // The first row of the picture, its first and its last dot.
    CGContextSetInterpolationQuality(context, kCGInterpolationNone);
    const CGFloat w = CGImageGetWidth(image.CGImage), h = CGImageGetHeight(image.CGImage);
    for (int i = 0; i < 2; ++i) {
        CGContextSaveGState(context);
        CGContextClipToRect(context, CGRectMake(i, 0, 1, 1));
        CGContextDrawImage(context, CGRectMake(i ? 2 - w : 0, 1 - h, w, h), image.CGImage);
        CGContextRestoreGState(context);
    }
    CGContextRelease(context);
    CGColorSpaceRelease(colors);
    SAY("pasted %.0fx%.0f %02x%02x%02x%02x %02x%02x%02x%02x\n", w, h, dots[0], dots[1], dots[2], dots[3], dots[4], dots[5], dots[6], dots[7]);
}
- (NSArray<UIKeyCommand *> *)keyCommands {
    return @[[UIKeyCommand keyCommandWithInput:@"e" modifierFlags:UIKeyModifierCommand action:@selector(copyPicture)],
             [UIKeyCommand keyCommandWithInput:@"l" modifierFlags:UIKeyModifierCommand action:@selector(copyLongText)]];
}
- (void)copyLongText {
    UIPasteboard.generalPasteboard.string = [@"" stringByPaddingToLength:5 << 20 withString:@"很长的一段文字。" startingAtIndex:0];
    SAY("copied a long text\n");
}
- (void)copyPicture {
    UIGraphicsImageRendererFormat *format = [UIGraphicsImageRendererFormat preferredFormat];
    format.scale = 1;
    UIPasteboard.generalPasteboard.image = [[[UIGraphicsImageRenderer alloc] initWithSize:CGSizeMake(61, 40) format:format] imageWithActions:^(UIGraphicsImageRendererContext *context) {
        [[UIColor colorWithRed:1 green:0.4 blue:0 alpha:1] setFill];
        UIRectFill(CGRectMake(0, 0, 30, 20));
        [UIColor.blueColor setFill];
        UIRectFill(CGRectMake(0, 20, 30, 20));
    }];
    SAY("copied a picture\n");
}
@end

// Two pages of a navigation controller. A drag from the left edge of the screen goes back, one from the middle does not.
@interface Page : UIViewController
@end
@implementation Page
- (void)viewDidLoad {
    [super viewDidLoad];
    self.view.backgroundColor = UIColor.whiteColor;
}
- (void)viewDidAppear:(BOOL)animated {
    [super viewDidAppear:animated];
    SAY("page %lu shows\n", (unsigned long)self.navigationController.viewControllers.count);
}
- (void)touchesEnded:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event { SAY("page touched\n"); }
@end

@interface Root : UIViewController <UITableViewDataSource, UITableViewDelegate, UITextFieldDelegate, UITextViewDelegate>
@end
@implementation Root {
    UITableView *_list;
    UIScrollView *_pages;
    UITextField *_name, *_secret;
    UITextView *_letter;
}
- (void)viewDidLoad {
    [super viewDidLoad];
    self.view.backgroundColor = UIColor.whiteColor;
    _name = [[UITextField alloc] initWithFrame:CGRectMake(20, 60, 160, 40)];
    _secret = [[UITextField alloc] initWithFrame:CGRectMake(210, 60, 160, 40)];
    _secret.secureTextEntry = YES;
    _name.enablesReturnKeyAutomatically = YES; // no Return without text, as in the field of a chat
    for (UITextField *field in @[_name, _secret]) {
        field.borderStyle = UITextBorderStyleRoundedRect;
        field.autocorrectionType = UITextAutocorrectionTypeNo;
        field.autocapitalizationType = UITextAutocapitalizationTypeNone;
        field.delegate = self;
        [self.view addSubview:field];
    }
    _letter = [[Chat alloc] initWithFrame:CGRectMake(20, 110, 350, 90)];
    _letter.backgroundColor = [UIColor colorWithWhite:0.9 alpha:1];
    _letter.font = [UIFont systemFontOfSize:16];
    _letter.delegate = self;
    [self.view addSubview:_letter];
    _list = [[UITableView alloc] initWithFrame:CGRectMake(0, 210, 390, 330)];
    _list.dataSource = self;
    _list.delegate = self;
    _list.rowHeight = 44;
    [self.view addSubview:_list];
    _pages = [[UIScrollView alloc] initWithFrame:CGRectMake(0, 550, 390, 240)];
    _pages.pagingEnabled = YES;
    _pages.delegate = self;
    _pages.contentSize = CGSizeMake(390, 240 * 5);
    for (int i = 0; i < 5; ++i) {
        UIView *page = [[UIView alloc] initWithFrame:CGRectMake(0, 240 * i, 390, 240)];
        page.backgroundColor = [UIColor colorWithHue:i / 5. saturation:0.6 brightness:0.9 alpha:1];
        [_pages addSubview:page];
    }
    [self.view addSubview:_pages];
}
- (void)viewDidAppear:(BOOL)animated {
    [super viewDidAppear:animated];
    [self becomeFirstResponder];
    SAY("keyboard sample ready\n");
}
- (BOOL)canBecomeFirstResponder { return YES; }
- (NSArray<UIKeyCommand *> *)keyCommands {
    return @[[UIKeyCommand keyCommandWithInput:@"p" modifierFlags:UIKeyModifierCommand action:@selector(showPages)]];
}
- (void)showPages {
    UINavigationController *pages = [UINavigationController new];
    pages.viewControllers = @[[Page new], [Page new]];
    pages.modalPresentationStyle = UIModalPresentationFullScreen;
    [self presentViewController:pages animated:NO completion:nil];
}
- (void)presses:(NSSet<UIPress *> *)presses down:(BOOL)down {
    for (UIPress *press in presses)
        SAY("press %ld %s \"%s\"\n", (long)press.key.keyCode, down ? "down" : "up", press.key.characters.UTF8String);
}
- (void)pressesBegan:(NSSet<UIPress *> *)presses withEvent:(UIPressesEvent *)event {
    [self presses:presses down:YES];
    [super pressesBegan:presses withEvent:event]; // on to the keyboard, if a text field is being edited
}
- (void)pressesEnded:(NSSet<UIPress *> *)presses withEvent:(UIPressesEvent *)event {
    [self presses:presses down:NO];
    [super pressesEnded:presses withEvent:event];
}

- (NSInteger)tableView:(UITableView *)table numberOfRowsInSection:(NSInteger)section { return 200; }
- (UITableViewCell *)tableView:(UITableView *)table cellForRowAtIndexPath:(NSIndexPath *)path {
    UITableViewCell *cell = [table dequeueReusableCellWithIdentifier:@"row"] ?: [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleDefault reuseIdentifier:@"row"];
    cell.textLabel.text = [NSString stringWithFormat:@"Row %ld", (long)path.row];
    return cell;
}
- (void)tableView:(UITableView *)table didSelectRowAtIndexPath:(NSIndexPath *)path { SAY("row %ld chosen\n", (long)path.row); }
- (void)rests:(UIScrollView *)view { SAY("%s rests at %.0f\n", view == _pages ? "pager" : view == _list ? "list" : "letter", view.contentOffset.y); }
- (void)scrollViewWillEndDragging:(UIScrollView *)view withVelocity:(CGPoint)speed targetContentOffset:(inout CGPoint *)target {
    SAY("%s speed %.3f target %.0f\n", view == _pages ? "pager" : view == _list ? "list" : "letter", speed.y, target->y);
}
- (void)scrollViewDidEndDragging:(UIScrollView *)view willDecelerate:(BOOL)more {
    SAY("%s leaves at %.0f\n", view == _pages ? "pager" : view == _list ? "list" : "letter", view.contentOffset.y);
    if (!more) [self rests:view];
}
- (void)scrollViewDidEndDecelerating:(UIScrollView *)view { [self rests:view]; }

- (const char *)nameOf:(id)input { return input == _name ? "name" : input == _secret ? "secret" : "letter"; }
- (void)textFieldDidBeginEditing:(UITextField *)field { SAY("%s editing\n", [self nameOf:field]); }
- (void)textFieldDidEndEditing:(UITextField *)field { SAY("%s done\n", [self nameOf:field]); }
- (void)textViewDidBeginEditing:(UITextView *)view { SAY("letter editing\n"); }
- (BOOL)textField:(UITextField *)field shouldChangeCharactersInRange:(NSRange)range replacementString:(NSString *)text {
    SAY("%s asks %lu+%lu \"%s\"\n", [self nameOf:field], (unsigned long)range.location, (unsigned long)range.length, text.UTF8String);
    return ![text isEqualToString:@"#"];
}
- (void)textFieldDidChangeSelection:(UITextField *)field { [self show:field text:field.text]; }
- (void)textViewDidChangeSelection:(UITextView *)view { [self show:view text:view.text]; }
- (void)textViewDidChange:(UITextView *)view { [self show:view text:view.text]; }
- (void)show:(id<UITextInput>)input text:(NSString *)text {
    UITextRange *range = input.selectedTextRange;
    SAY("%s = \"%s\" at %ld+%ld\n", [self nameOf:input], [text stringByReplacingOccurrencesOfString:@"\n" withString:@"|"].UTF8String,
        (long)[input offsetFromPosition:input.beginningOfDocument toPosition:range.start], (long)[input offsetFromPosition:range.start toPosition:range.end]);
}
- (BOOL)textFieldShouldReturn:(UITextField *)field { SAY("%s returns\n", [self nameOf:field]); [field resignFirstResponder]; return YES; }
@end

@interface Delegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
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
