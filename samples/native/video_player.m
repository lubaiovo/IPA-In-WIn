// AVPlayer video the two ways games show it: an AVPlayerLayer in the window
// (cutscenes, splash videos) and AVPlayerItemVideoOutput pixel buffers made
// into Metal textures through CVMetalTextureCache (Unity's VideoPlayer and
// other engine video players). VIDEO_PATH names the movie, VIDEO_MODE is
// "layer" or "output". Prints the item's status, the presentation size, and for
// "output" the frames received, the first buffer's format and the texture
// made from it.
#import <AVFoundation/AVFoundation.h>
#import <CoreVideo/CoreVideo.h>
#import <Metal/Metal.h>
#import <UIKit/UIKit.h>
#include <stdio.h>

@interface VideoPlayerDelegate : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@property(nonatomic, strong) AVPlayer *player;
@property(nonatomic, strong) AVPlayerItemVideoOutput *output;
@property(nonatomic, strong) CADisplayLink *link;
@property(nonatomic) CVMetalTextureCacheRef cache;
@property(nonatomic) int frames;
@property(nonatomic) CFTimeInterval started;
@end

@implementation VideoPlayerDelegate
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    NSDictionary<NSString *, NSString *> *environment = NSProcessInfo.processInfo.environment;
    NSString *path = environment[@"VIDEO_PATH"], *mode = environment[@"VIDEO_MODE"];
    if (!path || !mode) { puts("usage: VIDEO_PATH=movie VIDEO_MODE=layer|output"); exit(2); }
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *controller = [UIViewController new];
    // Grey, so the capture shows where the video layer covers the view.
    controller.view.backgroundColor = [UIColor colorWithWhite:0.25 alpha:1];
    self.window.rootViewController = controller;
    [self.window makeKeyAndVisible];

    NSURL *url = [NSURL fileURLWithPath:path];
#ifdef VIDEO_CLIP_PROBE
    if ([path hasPrefix:@"http://127.0.0.1:"]) url = [NSURL URLWithString:path];
#endif
    AVPlayerItem *item = [AVPlayerItem playerItemWithURL:url];
    self.player = [AVPlayer playerWithPlayerItem:item];
    self.player.muted = YES;
#ifdef VIDEO_CLIP_PROBE
    if (environment[@"VIDEO_AUDIO"]) self.player.muted = NO;
#endif
    if ([mode isEqualToString:@"layer"]) {
        AVPlayerLayer *layer = [AVPlayerLayer playerLayerWithPlayer:self.player];
        layer.frame = controller.view.bounds;
        layer.videoGravity = AVLayerVideoGravityResizeAspect;
        [controller.view.layer addSublayer:layer];
    } else {
        self.output = [[AVPlayerItemVideoOutput alloc] initWithPixelBufferAttributes:@{
            (id)kCVPixelBufferPixelFormatTypeKey: @(kCVPixelFormatType_32BGRA),
            (id)kCVPixelBufferMetalCompatibilityKey: @YES}];
        [item addOutput:self.output];
        CVMetalTextureCacheRef cache = NULL;
        CVReturn made = CVMetalTextureCacheCreate(NULL, NULL, MTLCreateSystemDefaultDevice(), NULL, &cache);
        printf("texture cache %d\n", made);
        self.cache = cache;
    }
    [self.player play];
    self.started = CACurrentMediaTime();
    self.link = [CADisplayLink displayLinkWithTarget:self selector:@selector(tick:)];
    [self.link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
    return YES;
}

- (void)tick:(CADisplayLink *)link {
    AVPlayerItem *item = self.player.currentItem;
    if (self.output) {
        CMTime time = [self.output itemTimeForHostTime:CACurrentMediaTime()];
        if ([self.output hasNewPixelBufferForItemTime:time]) {
            CVPixelBufferRef buffer = [self.output copyPixelBufferForItemTime:time itemTimeForDisplay:NULL];
            if (buffer) {
                if (!self.frames++) [self describe:buffer];
#ifdef VIDEO_CLIP_PROBE
                [self summarize:buffer];
#else
                if (self.frames == 1 || self.frames == 60) [self summarize:buffer];
#endif
                CVPixelBufferRelease(buffer);
            }
        }
    }
#ifdef VIDEO_CLIP_PROBE
    // The bundled sample has a six-second media timeline. Startup time
    // varies with the load on the host and is not part of that timeline.
    BOOL done = CMTimeGetSeconds(item.currentTime) >= 5.95 || CACurrentMediaTime() - self.started > 20;
#else
    BOOL done = CACurrentMediaTime() - self.started > 6;
#endif
    if (item.status == AVPlayerItemStatusFailed || done) {
        [self.link invalidate];
        NSError *error = item.error;
        printf("item status %ld error %s %ld\n", (long)item.status,
               error ? error.domain.UTF8String : "none", (long)error.code);
        // AVErrorUnknown wraps the media server's OSStatus. Bound the walk
        // even if a provider returns a cyclic or malformed error chain.
        for (int depth = 0; error && depth < 8; ++depth) {
            error = error.userInfo[NSUnderlyingErrorKey];
            if (![error isKindOfClass:NSError.class]) break;
            printf("underlying %s %ld\n", error.domain.UTF8String, (long)error.code);
        }
        printf("presentation %.0fx%.0f time %.2f rate %.1f\n", item.presentationSize.width,
               item.presentationSize.height, CMTimeGetSeconds(item.currentTime), self.player.rate);
        if (self.output) printf("frames %d\n", self.frames);
        if (getenv("VIDEO_TREE")) [self dump:self.window.layer depth:0];
        fflush(stdout);
        // The last frame stays on screen for the capture.
#if defined(VIDEO_CLIP_PROBE) && defined(VIDEO_EXTRA_HOLD_SECONDS)
        // Independent variable for service lifetime tests. The runner's
        // launchd deadline and the player's media timeline are unchanged.
        printf("extra hold %d seconds\n", VIDEO_EXTRA_HOLD_SECONDS);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (1 + VIDEO_EXTRA_HOLD_SECONDS) * (int64_t)NSEC_PER_SEC),
                       dispatch_get_main_queue(), ^{ exit(0); });
#else
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{ exit(0); });
#endif
    }
}

// Mean of each BGRA channel and the share of non-black pixels: decoded
// pictures differ from an all-zero buffer.
- (void)summarize:(CVPixelBufferRef)buffer {
    CVPixelBufferLockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly);
    const uint8_t *base = CVPixelBufferGetBaseAddress(buffer);
    const size_t width = CVPixelBufferGetWidth(buffer), height = CVPixelBufferGetHeight(buffer);
    const size_t row = CVPixelBufferGetBytesPerRow(buffer);
    double sum[4] = {0};
    size_t lit = 0;
    for (size_t y = 0; y < height; ++y)
        for (size_t x = 0; x < width; ++x) {
            const uint8_t *p = base + y * row + x * 4;
            for (int c = 0; c < 4; ++c) sum[c] += p[c];
            lit += p[0] > 16 || p[1] > 16 || p[2] > 16;
        }
    CVPixelBufferUnlockBaseAddress(buffer, kCVPixelBufferLock_ReadOnly);
    const double n = (double)(width * height);
    printf("frame %d mean b %.0f g %.0f r %.0f a %.0f lit %.0f%%\n", self.frames, sum[0] / n, sum[1] / n,
           sum[2] / n, sum[3] / n, 100.0 * lit / n);
}

- (void)dump:(CALayer *)layer depth:(int)depth {
    id contents = layer.contents;
    NSString *extra = @"";
    if ([layer respondsToSelector:NSSelectorFromString(@"contextId")])
        extra = [NSString stringWithFormat:@" contextId %@", [layer valueForKey:@"contextId"]];
    printf("%*s%s %.0fx%.0f hidden %d contents %s%s\n", depth * 2, "", NSStringFromClass(layer.class).UTF8String,
           layer.bounds.size.width, layer.bounds.size.height, layer.hidden,
           contents ? [[NSString stringWithFormat:@"%@", contents] UTF8String] : "nil", extra.UTF8String);
    for (CALayer *sublayer in layer.sublayers) [self dump:sublayer depth:depth + 1];
}

- (void)describe:(CVPixelBufferRef)buffer {
    const size_t width = CVPixelBufferGetWidth(buffer), height = CVPixelBufferGetHeight(buffer);
    const OSType format = CVPixelBufferGetPixelFormatType(buffer);
    printf("buffer %zux%zu format %c%c%c%c iosurface %d\n", width, height, (char)(format >> 24),
           (char)(format >> 16), (char)(format >> 8), (char)format, CVPixelBufferGetIOSurface(buffer) != NULL);
    CVMetalTextureRef texture = NULL;
    CVReturn made = CVMetalTextureCacheCreateTextureFromImage(NULL, self.cache, buffer, NULL,
                                                              MTLPixelFormatBGRA8Unorm, width, height, 0, &texture);
    id<MTLTexture> metal = texture ? CVMetalTextureGetTexture(texture) : nil;
    printf("metal texture %d %lux%lu format %lu\n", made, (unsigned long)metal.width, (unsigned long)metal.height,
           (unsigned long)metal.pixelFormat);
    if (texture) CFRelease(texture);
}
@end

int main(int argc, char *argv[]) {
    @autoreleasepool {
        return UIApplicationMain(argc, argv, nil, NSStringFromClass(VideoPlayerDelegate.class));
    }
}
