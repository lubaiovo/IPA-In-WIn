// Alert presentation sample: a UIKit App on a solid blue window presents a
// UIAlertController. The host composites the window; the test reads the
// captured frame: outside the alert the dimming view darkens the blue, inside
// the platter the light material replaces it. With ALERT_DUMP the layer tree
// under the presented view is printed (class, frame, colors, filters). With
// ALERT_METAL the blue comes from a full-screen CAMetalLayer instead, so the
// alert is composited as planes over a Metal drawable. With ALERT_CARD a small
// drawable sits in a rounded card instead: the window is composed over the
// display, the drawable a plane at its place; a half-transparent bar at the
// bottom holds a blur effect view over a red|green edge. ALERT_SCALE=N draws
// the full-screen drawable at N pixels per point instead of the screen's 3,
// as video players and games at a lower render scale do.
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <UIKit/UIKit.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <stdlib.h>

@interface AlertAppDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow* window;
@end

static void dump(CALayer* layer, int depth) {
    if (depth > 24) return;
    const CGRect f = layer.frame;
    NSMutableString* extra = [NSMutableString string];
    if (layer.backgroundColor) {
        const CGFloat* c = CGColorGetComponents(layer.backgroundColor);
        const size_t n = CGColorGetNumberOfComponents(layer.backgroundColor);
        [extra appendString:@" bg="];
        for (size_t i = 0; i < n; i++) [extra appendFormat:@"%.2f%s", c[i], i + 1 < n ? "," : ""];
    }
    if (layer.opacity != 1) [extra appendFormat:@" opacity=%.2f", layer.opacity];
    if (layer.hidden) [extra appendString:@" hidden"];
    for (id filter in layer.filters) {
        [extra appendFormat:@" [%@", [filter valueForKey:@"name"]];
        for (NSString* key in @[@"inputAmount", @"inputRadius", @"inputValues", @"inputColorMatrix", @"inputNormalizeEdges", @"inputQuality", @"inputHardEdges"]) {
            @try {
                id value = [filter valueForKey:key];
                if (value) [extra appendFormat:@" %@=%@", key, [[value description] stringByReplacingOccurrencesOfString:@"\n" withString:@" "]];
            } @catch (NSException* e) {
            }
        }
        [extra appendString:@"]"];
    }
    if (layer.compositingFilter) [extra appendFormat:@" compositing=%@", layer.compositingFilter];
    if (layer.mask) [extra appendString:@" mask"];
    if (layer.contents) [extra appendString:@" contents"];
    if (layer.cornerRadius) [extra appendFormat:@" radius=%.1f", layer.cornerRadius];
    printf("%*s%s %.0f,%.0f %.0fx%.0f%s\n", depth * 2, "", class_getName(layer.class), f.origin.x, f.origin.y,
           f.size.width, f.size.height, extra.UTF8String);
    for (CALayer* child in layer.sublayers) dump(child, depth + 1);
}

@implementation AlertAppDelegate
- (BOOL)application:(UIApplication*)application didFinishLaunchingWithOptions:(NSDictionary*)options {
    printf("launch state=%ld\n", (long)application.applicationState);
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.overrideUserInterfaceStyle = UIUserInterfaceStyleLight;
    UIViewController* root = [UIViewController new];
    root.view.backgroundColor = UIColor.blueColor;
    self.window.rootViewController = root;
    [self.window makeKeyAndVisible];
    const BOOL card = getenv("ALERT_CARD") != NULL;
    if (getenv("ALERT_METAL") || card) {
        CAMetalLayer* metal = [CAMetalLayer layer];
        metal.device = MTLCreateSystemDefaultDevice();
        metal.frame = root.view.bounds;
        const double pixels = getenv("ALERT_SCALE") ? atof(getenv("ALERT_SCALE")) : 3;
        metal.drawableSize = CGSizeMake(root.view.bounds.size.width * pixels, root.view.bounds.size.height * pixels);
        if (card) {
            // A red card with rounded corners at 40,40 200x200 that clips a
            // square green drawable: aspect fill of a 220x100 frame at
            // -10,100 shows it over x 0..200, y 40..200 of the card, with
            // the card's rounded bottom corners.
            CALayer* container = [CALayer layer];
            container.frame = CGRectMake(40, 40, 200, 200);
            container.backgroundColor = UIColor.redColor.CGColor;
            container.cornerRadius = 20;
            container.masksToBounds = YES;
            [root.view.layer addSublayer:container];
            metal.frame = CGRectMake(-10, 100, 220, 100);
            metal.drawableSize = CGSizeMake(100, 100);
            metal.contentsGravity = kCAGravityResizeAspectFill;
            [container addSublayer:metal];
            // A bar like a tab bar: a half-transparent black view whose blur
            // effect view samples a red|green edge below it at x 195.
            UIView* red = [[UIView alloc] initWithFrame:CGRectMake(0, 700, 195, 144)];
            red.backgroundColor = UIColor.redColor;
            UIView* green = [[UIView alloc] initWithFrame:CGRectMake(195, 700, 195, 144)];
            green.backgroundColor = UIColor.greenColor;
            UIView* bar = [[UIView alloc] initWithFrame:CGRectMake(0, 744, 390, 100)];
            bar.backgroundColor = [UIColor colorWithWhite:0 alpha:0.5];
            UIVisualEffectView* blur = [[UIVisualEffectView alloc] initWithEffect:[UIBlurEffect effectWithStyle:UIBlurEffectStyleDark]];
            blur.frame = bar.bounds;
            [bar addSubview:blur];
            for (UIView* view in @[red, green, bar]) [root.view addSubview:view];
        } else [root.view.layer addSublayer:metal];
        id<CAMetalDrawable> drawable = [metal nextDrawable];
        MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = drawable.texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = card ? MTLClearColorMake(0, 1, 0, 1) : MTLClearColorMake(0, 0, 1, 1);
        id<MTLCommandBuffer> commands = [[metal.device newCommandQueue] commandBuffer];
        [[commands renderCommandEncoderWithDescriptor:pass] endEncoding];
        [commands presentDrawable:drawable];
        [commands commit];
        printf("metal base presented\n");
    }
    return YES;
}
- (void)applicationDidBecomeActive:(UIApplication*)application {
    static BOOL presented;
    if (presented) return;
    presented = YES;
    UIAlertController* alert = [UIAlertController alertControllerWithTitle:@"Title" message:@"Message"
                                                            preferredStyle:UIAlertControllerStyleAlert];
    [alert addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
    [self.window.rootViewController presentViewController:alert animated:NO completion:^{
        const CGRect frame = [alert.view convertRect:alert.view.bounds toView:nil];
        printf("alert presented %.0f,%.0f %.0fx%.0f\n", frame.origin.x, frame.origin.y, frame.size.width,
               frame.size.height);
        if (getenv("ALERT_DUMP")) dump(self.window.layer, 0);
        fflush(stdout);
    }];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        exit(0);
    });
}
@end

int main(int argc, char** argv) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass([AlertAppDelegate class]));
    }
}
