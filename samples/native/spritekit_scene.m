// SpriteKit as a 2D game uses it: an SKView presents a scene, update: runs
// every frame, an SKAction completes, and the rendered scene is read back
// with textureFromNode: to count the sprite's red pixels.
#import <UIKit/UIKit.h>
#import <SpriteKit/SpriteKit.h>
#include <stdio.h>
#include <stdlib.h>

@interface ProbeScene : SKScene
@property(nonatomic) NSUInteger updates;
@end
@implementation ProbeScene
- (void)update:(NSTimeInterval)currentTime { ++self.updates; }
@end

@interface ProbeDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@property(nonatomic, strong) SKView *view;
@property(nonatomic, strong) ProbeScene *scene;
@property(nonatomic) BOOL moved;
@end

static unsigned count_red(CGImageRef image, size_t *pixels) {
    const size_t w = CGImageGetWidth(image), h = CGImageGetHeight(image);
    uint8_t *data = calloc(w * h, 4);
    CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
    CGContextRef context = CGBitmapContextCreate(data, w, h, 8, w * 4, space,
                                                 kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGContextDrawImage(context, CGRectMake(0, 0, w, h), image);
    unsigned red = 0;
    for (size_t i = 0; i < w * h; ++i) {
        const uint8_t *p = data + i * 4;
        if (p[0] > 200 && p[1] < 40 && p[2] < 40) ++red;
    }
    CGContextRelease(context);
    CGColorSpaceRelease(space);
    free(data);
    *pixels = w * h;
    return red;
}

@implementation ProbeDelegate
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *controller = [UIViewController new];
    self.view = [[SKView alloc] initWithFrame:CGRectMake(0, 0, 200, 200)];
    self.view.preferredFramesPerSecond = 30;
    self.scene = [[ProbeScene alloc] initWithSize:CGSizeMake(200, 200)];
    self.scene.backgroundColor = UIColor.blackColor;
    SKSpriteNode *sprite = [SKSpriteNode spriteNodeWithColor:UIColor.redColor size:CGSizeMake(40, 40)];
    sprite.position = CGPointMake(50, 100);
    sprite.name = @"sprite";
    [self.scene addChild:sprite];
    [controller.view addSubview:self.view];
    self.window.rootViewController = controller;
    [self.window makeKeyAndVisible];
    [self.view presentScene:self.scene];
    [sprite runAction:[SKAction moveTo:CGPointMake(100, 100) duration:0.3] completion:^{ self.moved = YES; }];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{ [self finish]; });
    return YES;
}
- (void)finish {
    SKNode *sprite = [self.scene childNodeWithName:@"sprite"];
    printf("SpriteKit updates %lu, action %d at (%.0f,%.0f)\n", (unsigned long)self.scene.updates,
           self.moved, sprite.position.x, sprite.position.y);
    // argv "--texture": also read the scene back through textureFromNode:
    // (CoreImage renders it into a bitmap the client allocated).
    if ([NSProcessInfo.processInfo.arguments containsObject:@"--texture"]) {
        CGImageRef image = [self.view textureFromNode:self.scene].CGImage;
        size_t pixels = 0;
        const unsigned red = image ? count_red(image, &pixels) : 0;
        printf("SpriteKit texture red %u of %zu\n", red, pixels);
        if (red < 1600) exit(2); // 40x40 points, at least the 1x area
    }
    const BOOL ok = self.scene.updates >= 10 && self.moved && sprite.position.x == 100;
    if (ok) printf("spritekit verified\n");
    exit(ok ? 0 : 1);
}
@end

int main(int argc, char **argv) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass(ProbeDelegate.class));
    }
}
