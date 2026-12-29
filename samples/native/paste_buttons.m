// The paste buttons that pasted draws for an App: a UIPasteControl, and the one in the bar above the keyboard of an iPad
// (UITextInputAssistantItem). pasted makes the picture and puts it in a slot of the render server, so that the App
// cannot disguise it; the App shows the slot (21D61 UIKitServices UISSlotRemoteContent). A tap on the control pastes.
// With PASTE_METAL=1 everything is above a layer of Metal, as in a game.
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIKit.h>

@interface Target : UIView
@end
@implementation Target
- (BOOL)canPasteItemProviders:(NSArray<NSItemProvider *> *)providers { return YES; }
- (void)pasteItemProviders:(NSArray<NSItemProvider *> *)providers {
    [providers.firstObject loadObjectOfClass:NSString.class completionHandler:^(id text, NSError *error) {
        dispatch_async(dispatch_get_main_queue(), ^{
            printf("pasted %lu item: %s error %s\n", (unsigned long)providers.count, [text UTF8String] ?: "none", error.description.UTF8String ?: "none");
            fflush(stdout);
        });
    }];
}
@end

@interface Game : UIView
@end
@implementation Game {
    id<MTLCommandQueue> _queue;
}
+ (Class)layerClass { return CAMetalLayer.class; }
- (void)start {
    CAMetalLayer *layer = (CAMetalLayer *)self.layer;
    layer.device = MTLCreateSystemDefaultDevice();
    layer.drawableSize = CGSizeMake(self.bounds.size.width * 2, self.bounds.size.height * 2);
    _queue = [layer.device newCommandQueue];
    [[CADisplayLink displayLinkWithTarget:self selector:@selector(draw)] addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
}
- (void)draw {
    id<CAMetalDrawable> drawable = [(CAMetalLayer *)self.layer nextDrawable];
    if (!drawable) return;
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = drawable.texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(1, 1, 1, 1);
    id<MTLCommandBuffer> commands = [_queue commandBuffer];
    [[commands renderCommandEncoderWithDescriptor:pass] endEncoding];
    [commands presentDrawable:drawable];
    [commands commit];
}
@end

@interface Delegate : UIResponder <UIApplicationDelegate, UITextFieldDelegate>
@property (nonatomic, strong) UIWindow *window;
@end
@implementation Delegate
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    UIPasteboard.generalPasteboard.string = @"Hello from the App";
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *controller = [UIViewController new];
    controller.view.backgroundColor = UIColor.whiteColor;
    if (getenv("PASTE_METAL")) {
        Game *game = [[Game alloc] initWithFrame:self.window.bounds];
        [controller.view addSubview:game];
        [game start];
    }
    Target *target = [[Target alloc] initWithFrame:CGRectMake(0, 0, 10, 10)];
    target.pasteConfiguration = [[UIPasteConfiguration alloc] initWithTypeIdentifiersForAcceptingClass:NSString.class];
    [controller.view addSubview:target];
    UIPasteControlConfiguration *looks = [UIPasteControlConfiguration new];
    looks.baseBackgroundColor = UIColor.blueColor;
    looks.baseForegroundColor = UIColor.whiteColor;
    looks.displayMode = UIPasteControlDisplayModeIconAndLabel;
    UIPasteControl *control = [[UIPasteControl alloc] initWithConfiguration:looks];
    control.frame = CGRectMake(40, 100, 200, 50);
    control.target = target;
    [controller.view addSubview:control];
    UITextField *field = [[UITextField alloc] initWithFrame:CGRectMake(40, 200, 300, 44)];
    field.borderStyle = UITextBorderStyleRoundedRect;
    field.delegate = self;
    [controller.view addSubview:field];
    self.window.rootViewController = controller;
    [self.window makeKeyAndVisible];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{ puts("paste sample ready"); fflush(stdout); });
    return YES;
}
- (void)textFieldDidBeginEditing:(UITextField *)field { puts("field began"); fflush(stdout); }
- (void)textFieldDidChangeSelection:(UITextField *)field { printf("field text %s\n", field.text.UTF8String); fflush(stdout); }
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(Delegate.class)); }
}
