// SceneKit as a 3D game uses it: an SCNView renders a lit, rotating box with
// its own render loop, the renderer delegate runs every frame, and
// -snapshot reads the frame back to count the box's red pixels.
#import <UIKit/UIKit.h>
#import <SceneKit/SceneKit.h>
#include <stdio.h>
#include <stdlib.h>

@interface ProbeDelegate : UIResponder <UIApplicationDelegate, SCNSceneRendererDelegate>
@property(nonatomic, strong) UIWindow *window;
@property(nonatomic, strong) SCNView *view;
@property(atomic) NSUInteger updates;
@end

static unsigned count_red(UIImage *picture, size_t *pixels) {
    CGImageRef image = picture.CGImage;
    if (!image) return 0;
    const size_t w = CGImageGetWidth(image), h = CGImageGetHeight(image);
    uint8_t *data = calloc(w * h, 4);
    CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
    CGContextRef context = CGBitmapContextCreate(data, w, h, 8, w * 4, space,
                                                 kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGContextDrawImage(context, CGRectMake(0, 0, w, h), image);
    unsigned red = 0;
    for (size_t i = 0; i < w * h; ++i) {
        const uint8_t *p = data + i * 4;
        if (p[0] > 80 && p[0] > 3 * p[1] && p[0] > 3 * p[2]) ++red;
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
    self.view = [[SCNView alloc] initWithFrame:CGRectMake(0, 0, 200, 200) options:nil];
    self.view.backgroundColor = UIColor.blackColor;
    self.view.preferredFramesPerSecond = 30;
    self.view.rendersContinuously = YES;
    self.view.delegate = self;

    SCNScene *scene = [SCNScene scene];
    SCNBox *box = [SCNBox boxWithWidth:1 height:1 length:1 chamferRadius:0];
    box.firstMaterial.diffuse.contents = UIColor.redColor;
    SCNNode *node = [SCNNode nodeWithGeometry:box];
    [node runAction:[SCNAction repeatActionForever:[SCNAction rotateByX:0 y:1 z:0 duration:1]]];
    [scene.rootNode addChildNode:node];

    SCNNode *camera = [SCNNode node];
    camera.camera = [SCNCamera camera];
    camera.position = SCNVector3Make(0, 0, 3);
    [scene.rootNode addChildNode:camera];
    SCNNode *light = [SCNNode node];
    light.light = [SCNLight light];
    light.light.type = SCNLightTypeOmni;
    light.position = SCNVector3Make(0, 2, 4);
    [scene.rootNode addChildNode:light];
    SCNNode *ambient = [SCNNode node];
    ambient.light = [SCNLight light];
    ambient.light.type = SCNLightTypeAmbient;
    ambient.light.color = [UIColor colorWithWhite:0.4 alpha:1];
    [scene.rootNode addChildNode:ambient];

    self.view.scene = scene;
    self.view.pointOfView = camera;
    [controller.view addSubview:self.view];
    self.window.rootViewController = controller;
    [self.window makeKeyAndVisible];
    return YES;
}
// The first frames compile SceneKit's shaders (seconds on the emulated CPU,
// cached afterwards): the sample ends at the 30th update, or 20 s after the first.
- (void)renderer:(id<SCNSceneRenderer>)renderer updateAtTime:(NSTimeInterval)time {
    const NSUInteger n = ++self.updates;
    if (n == 1 || n == 30)
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, n == 1 ? 20 * NSEC_PER_SEC : 0), dispatch_get_main_queue(), ^{ [self finish]; });
}
- (void)finish {
    static BOOL done;
    if (done) return;
    done = YES;
    size_t pixels = 0;
    const unsigned red = count_red([self.view snapshot], &pixels);
    printf("SceneKit updates %lu, red %u of %zu\n", (unsigned long)self.updates, red, pixels);
    const BOOL ok = self.updates >= 30 && red >= pixels / 20;
    if (ok) printf("scenekit verified\n");
    exit(ok ? 0 : 1);
}
@end

int main(int argc, char **argv) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass(ProbeDelegate.class));
    }
}
