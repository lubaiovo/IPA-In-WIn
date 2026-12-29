// A CAFilter that changes in place: QuartzCore shows the old parameters in later frames.
// -[CAFilter setValue:forKey:] (21D61 0x1893d93a0) changes its attributes, drops its render
// copy and sends KVO, it commits nothing. The squares turn green with new filters only.
#import <UIKit/UIKit.h>
#import <objc/message.h>
typedef struct { float m[20]; } CAColorMatrix;
@interface NSValue (M)
+ (NSValue *)valueWithCAColorMatrix:(CAColorMatrix)matrix;
@end
@interface D : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@end
@implementation D
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)o {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *c = [UIViewController new]; self.window.rootViewController = c; c.view.backgroundColor = UIColor.grayColor;
    [self.window makeKeyAndVisible];
    CALayer *plain = [CALayer layer]; plain.frame = CGRectMake(50,100,200,200); plain.backgroundColor = UIColor.grayColor.CGColor;
    CALayer *drop = [NSClassFromString(@"CABackdropLayer") layer]; drop.frame = CGRectMake(50,400,200,200);
    CALayer *nudge = [CALayer layer]; nudge.frame = CGRectMake(0,0,4,4); nudge.backgroundColor = UIColor.whiteColor.CGColor;
    id (^filter)(void) = ^{ return ((id (*)(id,SEL,id))objc_msgSend)(NSClassFromString(@"CAFilter"),NSSelectorFromString(@"filterWithType:"),@"colorMatrix"); };
    id a = filter(), b = filter();
    void (^set)(id,float,float) = ^(id f, float r, float g) {
        CAColorMatrix m = {{r,0,0,0,0, 0,g,0,0,0, 0,0,0,0,0, 0,0,0,1,0}};
        [f setValue:[NSValue valueWithCAColorMatrix:m] forKey:@"inputColorMatrix"]; };
    set(a,1,0); set(b,1,0); plain.filters = @[a]; drop.filters = @[b];
    for (CALayer *l in @[plain,drop,nudge]) [c.view.layer addSublayer:l];
    void (^at)(double, void (^)(void)) = ^(double t, void (^block)(void)) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW,(int64_t)(t*NSEC_PER_SEC)),dispatch_get_main_queue(),^{ [CATransaction setDisableActions:YES]; block(); }); };
    at(2, ^{ set(a,0,1); set(b,0,1); nudge.frame = CGRectMake(8,0,4,4); puts("in place"); });
    at(4, ^{ id c = filter(), d = filter(); set(c,0,1); set(d,0,1); plain.filters = @[c]; drop.filters = @[d]; nudge.frame = CGRectMake(16,0,4,4); puts("new filters"); });
    at(6, ^{ exit(0); });
    return YES;
}
@end
int main(int c, char **v) { setvbuf(stdout,0,_IONBF,0); @autoreleasepool { return UIApplicationMain(c,v,nil,@"D"); } }
