// Three independent producers above a moving list. Read the bars in the
// composed frames, not the enqueue counts. See tests/bench_video_pause.py.
#import <AVFoundation/AVFoundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#import <UIKit/UIKit.h>

@interface PauseProbe : UIResponder <UIApplicationDelegate> {
    CAMetalLayer *_metal;
    id<MTLCommandQueue> _commands;
    AVPlayer *_player;
    AVSampleBufferDisplayLayer *_samples;
    AVAssetReader *_reader;
    AVAssetReaderTrackOutput *_track;
    UIScrollView *_list;
    CALayer *_bars[12];
    dispatch_source_t _timer, _decoder;
    double _start;
    int _fps, _sent, _busy, _last;
}
@property(nonatomic,strong) UIWindow *window;
@end

@implementation PauseProbe
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *controller = [UIViewController new];
    self.window.rootViewController = controller;
    UIView *view = controller.view;
    view.backgroundColor = UIColor.blackColor;
    _list = [[UIScrollView alloc] initWithFrame:CGRectMake(0,224,240,136)];
    _list.contentInsetAdjustmentBehavior = UIScrollViewContentInsetAdjustmentNever;
    _list.contentSize = CGSizeMake(240, 4800);
    [view addSubview:_list];
    for (int i = 0; i < 120; ++i) {
        UILabel *row = [[UILabel alloc] initWithFrame:CGRectMake(0,40*i,240,40)];
        row.backgroundColor = i%2 ? UIColor.whiteColor : UIColor.lightGrayColor;
        row.text = [NSString stringWithFormat:@"    List item %03d",i];
        [_list addSubview:row];
    }
    for (int i = 0; i < 12; ++i) {
        _bars[i] = [CALayer layer];
        _bars[i].frame = CGRectMake(20*i,200,20,24);
        [view.layer addSublayer:_bars[i]];
    }
    [self.window makeKeyAndVisible];
    return YES;
}

- (void)applicationDidBecomeActive:(UIApplication *)app {
    if (_player) return;
    _fps = [NSProcessInfo.processInfo.environment[@"PAUSE_FPS"] intValue];
    _busy = [NSProcessInfo.processInfo.environment[@"PAUSE_MS"] intValue];
    if ((_fps != 30 && _fps != 60) || _busy < 0 || _busy > 60) exit(2);
    NSURL *url = [NSBundle.mainBundle URLForResource:[NSString stringWithFormat:@"bars%d",_fps] withExtension:@"mp4"];
    CALayer *root = self.window.rootViewController.view.layer;
    _metal = [CAMetalLayer layer];
    _metal.device = MTLCreateSystemDefaultDevice();
    _metal.frame = CGRectMake(0,32,240,56);
    _metal.drawableSize = CGSizeMake(240,56);
    _metal.framebufferOnly = NO;
    _commands = [_metal.device newCommandQueue];
    [root addSublayer:_metal];
    _player = [AVPlayer playerWithURL:url];
    _player.muted = YES;
    AVPlayerLayer *video = [AVPlayerLayer playerLayerWithPlayer:_player];
    video.frame = CGRectMake(0,88,240,56);
    video.videoGravity = AVLayerVideoGravityResize;
    [root addSublayer:video];
    _samples = [AVSampleBufferDisplayLayer layer];
    _samples.frame = CGRectMake(0,144,240,56);
    _samples.videoGravity = AVLayerVideoGravityResize;
    [root addSublayer:_samples];
    AVURLAsset *asset = [AVURLAsset assetWithURL:url];
    _reader = [AVAssetReader assetReaderWithAsset:asset error:NULL];
    _track = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:[asset tracksWithMediaType:AVMediaTypeVideo].firstObject outputSettings:nil];
    [_reader addOutput:_track];
    if (![_reader startReading]) exit(3);
    CMTimebaseRef clock = NULL;
    CMTimebaseCreateWithSourceClock(NULL,CMClockGetHostTimeClock(),&clock);
    _samples.controlTimebase = clock;
    [_player play];
    _start = CACurrentMediaTime();
    CMTimebaseSetTime(clock,kCMTimeZero);
    CMTimebaseSetRate(clock,1);
    CFRelease(clock);
    _last = -1;
    _timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,0,0,dispatch_queue_create("video source",DISPATCH_QUEUE_SERIAL));
    dispatch_source_set_event_handler(_timer, ^{ @autoreleasepool { [self feed]; } });
    dispatch_source_set_timer(_timer,DISPATCH_TIME_NOW,NSEC_PER_SEC/self->_fps,0);
    dispatch_resume(_timer);
    _decoder = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER,0,0,dispatch_queue_create("compressed source",DISPATCH_QUEUE_SERIAL));
    dispatch_source_set_event_handler(_decoder, ^{ @autoreleasepool { [self decode]; } });
    dispatch_source_set_timer(_decoder,DISPATCH_TIME_NOW,NSEC_PER_SEC/_fps,0);
    dispatch_resume(_decoder);
    CADisplayLink *link = [CADisplayLink displayLinkWithTarget:self selector:@selector(move:)];
    [link addToRunLoop:NSRunLoop.mainRunLoop forMode:NSRunLoopCommonModes];
}

- (void)feed {
    const int number = (int)lround((CACurrentMediaTime()-_start)*_fps);
    if (number > _last) {
        id<CAMetalDrawable> frame = _metal.nextDrawable;
        if (!frame) exit(4);
        id<MTLBuffer> data = [_metal.device newBufferWithLength:1024*56 options:MTLResourceStorageModeShared];
        uint32_t *pixels = data.contents;
        for (int i = 0; i < 12; ++i)
            for (int x = 20*i; x < 20*i+20; ++x)
                pixels[x] = ((1024 | number) >> i) & 1 ? 0xffffffff : 0xff000000;
        for (int y = 1; y < 56; ++y) memcpy(pixels+256*y,pixels,960);
        id<MTLCommandBuffer> cmd = [_commands commandBuffer];
        id<MTLBlitCommandEncoder> blit = [cmd blitCommandEncoder];
        [blit copyFromBuffer:data sourceOffset:0 sourceBytesPerRow:1024 sourceBytesPerImage:1024*56
                  sourceSize:MTLSizeMake(240,56,1) toTexture:frame.texture destinationSlice:0
            destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [blit endEncoding];
        [cmd presentDrawable:frame];
        [cmd commit];
        if (number > _last+1) fprintf(stderr,"source gap %d -> %d\n",_last,number);
        _last = number;
    }
}

- (void)decode {
    const int number = (int)lround((CACurrentMediaTime()-_start)*_fps);
    while (_sent < number+_fps/2 && _samples.readyForMoreMediaData) {
        CMSampleBufferRef sample = [_track copyNextSampleBuffer];
        if (!sample) break;
        [_samples enqueueSampleBuffer:sample];
        CFRelease(sample);
        ++_sent;
    }
}

- (void)move:(CADisplayLink *)link {
    const double elapsed = CACurrentMediaTime()-_start;
    if (elapsed > 8) {
        fprintf(stderr,"probe end player=%.3f sample status=%ld\n",CMTimeGetSeconds(_player.currentTime),(long)_samples.status);
        exit(_samples.status == AVQueuedSampleBufferRenderingStatusFailed || _player.error ? 5 : 0);
    }
    // Count display steps, not jitter in when the callback started.
    const int step = (int)lround((link.timestamp-_start)*60);
    if (step < 0) return;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    _list.contentOffset = CGPointMake(0,step*9);
    for (int i = 0; i < 12; ++i)
        _bars[i].backgroundColor = (((1024 | step) >> i) & 1 ? UIColor.whiteColor : UIColor.blackColor).CGColor;
    [CATransaction commit];
    // Alternate three idle and three busy seconds after warmup.
    if (step >= 180 && (step/60) % 2) {
        const double end = CACurrentMediaTime()+_busy*.001;
        while (CACurrentMediaTime() < end) {}
    }
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc,argv,nil,@"PauseProbe"); }
}
