// Genuine CAFilter and CABackdropLayer pixel fixture. Host tests assert captured pixels.
// Reuses alert_app.m's software/Metal mode and metal_window_overlay.m's
// exact uploaded pixels. This app makes genuine QuartzCore objects.
// It never calls an IPAShim bridge and does not compute the displayed output.
#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>
#import <Metal/Metal.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Same local declaration as samples/native/color_matrix_parameters.m.
// Matrix row/column interpretation is explicitly tested by asymmetric input.
typedef struct CAColorMatrix {
    float m11,m12,m13,m14,m15;
    float m21,m22,m23,m24,m25;
    float m31,m32,m33,m34,m35;
    float m41,m42,m43,m44,m45;
} CAColorMatrix;
_Static_assert(sizeof(CAColorMatrix) == 80, "CAColorMatrix size");
@interface NSValue (ColorMatrixRender86)
+ (NSValue *)valueWithCAColorMatrix:(CAColorMatrix)matrix;
- (CAColorMatrix)CAColorMatrixValue;
@end

// Only valid premultiplied inputs. The zero-alpha row has zero RGB.
// Data bytes are identical in software and Metal modes.
static const uint8_t sources[3][4][4] = {
    {{160,32,16,255},{32,144,48,255},{32,64,160,255},{64,96,128,255}},
    {{80,16,8,128},{16,72,24,128},{16,32,80,128},{32,48,64,128}},
    {{0,0,0,0},{0,0,0,0},{0,0,0,0},{0,0,0,0}}
};

static void fail(const char *what) {
    fprintf(stderr,"matrix_render_error %s\n",what);
    fflush(stderr);
    exit(20);
}
static CAColorMatrix identityMatrix(void) {
    CAColorMatrix m = {0};
    m.m11=m.m22=m.m33=m.m44=1;
    return m;
}
static CAColorMatrix asymmetricMatrix(void) {
    CAColorMatrix m = identityMatrix();
    m.m11=.5f;   m.m12=.25f;  m.m13=.125f; m.m15=.03125f;
    m.m21=.125f; m.m22=.5f;   m.m23=.25f;  m.m25=.0625f;
    m.m31=.25f;  m.m32=.125f; m.m33=.5f;   m.m35=.09375f;
    return m;
}
static CAColorMatrix biasMatrix(void) {
    CAColorMatrix m = identityMatrix();
    m.m15=.0625f; m.m25=.125f; m.m35=.1875f;
    return m;
}
static id newFilter(NSString *type) {
    Class cls=NSClassFromString(@"CAFilter");
    SEL create=NSSelectorFromString(@"filterWithType:");
    if (!cls || ![cls respondsToSelector:create]) fail("CAFilter factory unavailable");
    id filter=((id (*)(id,SEL,id))objc_msgSend)(cls,create,type);
    if (!filter) fail("CAFilter creation returned nil");
    SEL defaults=NSSelectorFromString(@"setDefaults");
    if (![filter respondsToSelector:defaults]) fail("CAFilter setDefaults unavailable");
    ((void (*)(id,SEL))objc_msgSend)(filter,defaults);
    return filter;
}
static void assignMatrix(id filter, CAColorMatrix m) {
    // Keep the same CAFilter instance across dynamic phases.
    NSValue *value=[NSValue valueWithCAColorMatrix:m];
    if (!value) fail("matrix boxing returned nil");
    [filter setValue:value forKey:@"inputColorMatrix"];
    NSValue *read=[filter valueForKey:@"inputColorMatrix"];
    if (![read respondsToSelector:@selector(CAColorMatrixValue)]) fail("matrix readback type");
    CAColorMatrix received=read.CAColorMatrixValue;
    if (memcmp(&m,&received,sizeof(m))) fail("matrix property roundtrip mismatch");
}
static void printLayerTree(CALayer *layer, unsigned depth) {
    if (depth>12) fail("unexpected layer tree depth");
    CGRect f=layer.frame;
    printf("matrix_render_layer depth=%u class=%s frame=%.9g,%.9g,%.9g,%.9g opaque=%d opacity=%.9g hidden=%d contents=%s background=",
        depth,object_getClassName(layer),(double)f.origin.x,(double)f.origin.y,
        (double)f.size.width,(double)f.size.height,layer.opaque,(double)layer.opacity,layer.hidden,
        layer.contents ? object_getClassName(layer.contents) : "nil");
    CGColorRef color=layer.backgroundColor;
    if(color) {
        const CGFloat *v=CGColorGetComponents(color);
        size_t count=CGColorGetNumberOfComponents(color);
        for(size_t i=0;i<count;++i) printf("%s%.9g",i ? "," : "",(double)v[i]);
    } else printf("nil");
    printf(" filters=");
    for(id filter in layer.filters) printf("[%s]",[[filter valueForKey:@"type"] UTF8String]);
    putchar('\n');
    // This fixture leaves zPosition equal to zero. Array order is painter order.
    for(CALayer *child in layer.sublayers) printLayerTree(child,depth+1);
}
static void printMatrix(CAColorMatrix matrix, unsigned phase) {
    const float *p=(const float *)&matrix;
    printf("matrix_render_coefficients phase=%u",phase);
    for(unsigned i=0;i<20;++i) printf(" %a",(double)p[i]);
    putchar('\n');
}

@interface MatrixRender86Delegate : UIResponder <UIApplicationDelegate>
@property(nonatomic,strong) UIWindow *window;
- (void)beginProbe;
- (void)setPhase:(unsigned)phase;
@end
@implementation MatrixRender86Delegate {
    CALayer *_source;
    CAMetalLayer *_metal;
    CALayer *_backdrop;
    CALayer *_otherBackdrop;
    unsigned _phaseCount;
    id _matrixFilter;
    NSArray *_filters;
    NSString *_caseName;
    BOOL _useMetal;
    BOOL _hasBlur;
    BOOL _dynamic;
    BOOL _started;
    CGFloat _coverage;
    CGFloat _scale;
    size_t _width, _height;
    CGRect _bounds;
    CGRect _panel;
}
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)options {
    (void)application; (void)options;
    const char *mode=getenv("MATRIX_MODE");
    if (mode && strcmp(mode,"software") && strcmp(mode,"metal")) fail("unknown MATRIX_MODE");
    _useMetal=mode && !strcmp(mode,"metal");
    const char *name=getenv("MATRIX_CASE");
    _caseName=[NSString stringWithUTF8String:name ? name : "asymmetric"];
    NSArray *cases=@[@"none",@"identity",@"asymmetric",@"bias",@"blur-bias",@"coverage-identity",@"coverage-bias",@"swap",@"negative",@"overrange",@"nil",@"flag-true",@"keyboard",@"dynamic",@"toggle",@"background",@"shared",@"reset",@"saturate",@"dark-keyboard"];
    if (![cases containsObject:_caseName]) fail("unknown MATRIX_CASE");
    _hasBlur=[@[@"blur-bias",@"dark-keyboard"] containsObject:_caseName];
    _dynamic=[@[@"dynamic",@"toggle",@"background",@"shared",@"reset"] containsObject:_caseName];
    _phaseCount=[_caseName isEqual:@"shared"] ? 5 : 4;
    _coverage=[_caseName isEqual:@"overrange"] ? .25 : ([_caseName hasPrefix:@"coverage-"] ? .5 : 1);
    self.window=[[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.opaque=NO;
    self.window.backgroundColor=UIColor.clearColor;
    UIViewController *root=[UIViewController new];
    root.view.opaque=NO;
    root.view.backgroundColor=UIColor.clearColor;
    self.window.rootViewController=root;
    [self.window makeKeyAndVisible];
    return YES;
}
- (void)applicationDidBecomeActive:(UIApplication *)application {
    (void)application;
    if (_started) return;
    _started=YES;
    @try { [self beginProbe]; }
    @catch (NSException *e) {
        fprintf(stderr,"matrix_render_exception %s %s\n",e.name.UTF8String,e.reason.UTF8String);
        exit(21);
    }
}
- (void)beginProbe {
    _bounds=self.window.rootViewController.view.bounds;
    _scale=self.window.screen.scale;
    _width=(size_t)llround(_bounds.size.width*_scale);
    _height=(size_t)llround(_bounds.size.height*_scale);
    if (!_width || !_height || _width>16384 || _height>16384) fail("invalid source dimensions");
    NSMutableData *data=[NSMutableData dataWithLength:_width*_height*4];
    uint8_t *bytes=data.mutableBytes;
    for(size_t y=0;y<_height;++y) for(size_t x=0;x<_width;++x) {
        unsigned row=(unsigned)(y*3/_height), col=(unsigned)(x*4/_width);
        memcpy(bytes+(y*_width+x)*4,sources[row][col],4);
    }
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    if (_useMetal) {
        _metal=[CAMetalLayer layer];
        _metal.device=MTLCreateSystemDefaultDevice();
        if (!_metal.device) fail("Metal device unavailable");
        printf("matrix_render_adapter name=%s registry=0x%llx\n",_metal.device.name.UTF8String,
               (unsigned long long)_metal.device.registryID);
        _metal.pixelFormat=MTLPixelFormatRGBA8Unorm;
        _metal.framebufferOnly=NO;
        _metal.opaque=NO;
        _metal.frame=_bounds;
        _metal.contentsScale=_scale;
        _metal.drawableSize=CGSizeMake(_width,_height);
        [self.window.rootViewController.view.layer addSublayer:_metal];
        id<CAMetalDrawable> drawable=_metal.nextDrawable;
        if (!drawable) fail("no Metal drawable");
        MTLTextureDescriptor *desc=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
            width:_width height:_height mipmapped:NO];
        desc.storageMode=MTLStorageModeShared;
        id<MTLTexture> source=[_metal.device newTextureWithDescriptor:desc];
        if (!source) fail("source texture allocation");
        [source replaceRegion:MTLRegionMake2D(0,0,_width,_height) mipmapLevel:0 withBytes:bytes bytesPerRow:_width*4];
        id<MTLCommandBuffer> command=[[_metal.device newCommandQueue] commandBuffer];
        if (!command) fail("Metal command buffer");
        id<MTLBlitCommandEncoder> blit=command.blitCommandEncoder;
        if (!blit) fail("Metal blit encoder");
        [blit copyFromTexture:source sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
            sourceSize:MTLSizeMake(_width,_height,1) toTexture:drawable.texture destinationSlice:0
            destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [blit endEncoding];
        [command presentDrawable:drawable];
        [command commit];
        [command waitUntilCompleted];
        if (command.status==MTLCommandBufferStatusError) fail("Metal upload failed");
    } else {
        CGDataProviderRef provider=CGDataProviderCreateWithCFData((__bridge CFDataRef)data);
        CGColorSpaceRef space=CGColorSpaceCreateDeviceRGB();
        CGImageRef image=CGImageCreate(_width,_height,8,32,_width*4,space,
            kCGImageAlphaPremultipliedLast|kCGBitmapByteOrder32Big,provider,NULL,NO,kCGRenderingIntentDefault);
        if (!image) fail("source CGImage allocation");
        _source=[CALayer layer];
        _source.frame=_bounds;
        _source.opaque=NO;
        _source.contentsScale=_scale;
        _source.contentsGravity=kCAGravityResize;
        _source.minificationFilter=kCAFilterNearest;
        _source.magnificationFilter=kCAFilterNearest;
        _source.contents=(__bridge id)image;
        [self.window.rootViewController.view.layer addSublayer:_source];
        CGImageRelease(image); CGColorSpaceRelease(space); CGDataProviderRelease(provider);
    }
    _panel=CGRectInset(_bounds,8,24);
    if (![_caseName isEqualToString:@"none"]) {
        Class cls=NSClassFromString(@"CABackdropLayer");
        if (!cls || ![cls isSubclassOfClass:CALayer.class]) fail("CABackdropLayer unavailable");
        _backdrop=[cls layer];
        _backdrop.frame=_panel;
        _backdrop.contentsScale=_scale;
        _backdrop.opacity=_coverage;
        _backdrop.opaque=NO;
        _matrixFilter=newFilter(@"colorMatrix");
        // Do not change inputPremultipliedValues. This probes the default
        // colorMatrix specialization confirmed by the parent agent.
        id premultiplied=[_matrixFilter valueForKey:@"inputPremultipliedValues"];
        printf("matrix_render_filter class=%s premultiplied_default=%s\n",
            object_getClassName(_matrixFilter),[[premultiplied description] UTF8String] ?: "nil");
        if (_hasBlur) {
            id blur=newFilter(@"gaussianBlur");
            [blur setValue:@4.0 forKey:@"inputRadius"];
            [blur setValue:@YES forKey:@"inputNormalizeEdges"];
            _filters=@[blur,_matrixFilter];
        } else _filters=@[_matrixFilter];
        if ([@[@"saturate",@"dark-keyboard"] containsObject:_caseName]) {
            id saturate=newFilter(@"colorSaturate");
            [saturate setValue:@1.8 forKey:@"inputAmount"];
            NSMutableArray *filters=[_filters mutableCopy];
            [filters insertObject:saturate atIndex:filters.count-1];
            _filters=filters;
            puts("matrix_render_saturation 1.8");
        }
        _backdrop.filters=_filters;
        [self.window.rootViewController.view.layer addSublayer:_backdrop];
        if ([_caseName isEqual:@"shared"]) {
            CGRect left=_panel, right=_panel;
            left.size.width=CGRectGetMidX(_bounds)-CGRectGetMinX(_panel);
            right.origin.x=CGRectGetMidX(_bounds);
            right.size.width=CGRectGetMaxX(_panel)-right.origin.x;
            _backdrop.frame=left;
            _otherBackdrop=[cls layer];
            _otherBackdrop.frame=right;
            _otherBackdrop.contentsScale=_scale;
            _otherBackdrop.opacity=_coverage;
            _otherBackdrop.opaque=NO;
            _otherBackdrop.filters=_filters;
            [self.window.rootViewController.view.layer addSublayer:_otherBackdrop];
        }
    }
    [CATransaction commit];
    printf("matrix_render_begin mode=%s case=%s width=%zu height=%zu scale=%.9g backdrop=%s coverage=%.9g blur=%d\n",
        _useMetal ? "metal" : "software",_caseName.UTF8String,_width,_height,(double)_scale,
        _backdrop ? object_getClassName(_backdrop) : "none",(double)_coverage,_hasBlur);
    puts("matrix_render_input nominal_rgba_bytes_require_none_mode_capture_calibration");
    printf("matrix_render_order mode=%s base=%s then=CABackdropLayer root_clear=%d window_clear=%d\n",
        _useMetal ? "metal" : "software",_useMetal ? "CAMetalLayer" : "CALayer.contents",
        CGColorGetAlpha(self.window.rootViewController.view.backgroundColor.CGColor)==0,
        CGColorGetAlpha(self.window.backgroundColor.CGColor)==0);
    printLayerTree(self.window.layer,0);
    [self setPhase:0];
    if (_dynamic) {
        // Seed on the main thread before scheduling a single serialized writer.
        // A synchronous dispatch can execute inline on the calling thread.
        dispatch_queue_t updates=[_caseName isEqual:@"background"]
            ? dispatch_queue_create("matrix.fixture.updates",DISPATCH_QUEUE_SERIAL)
            : dispatch_get_main_queue();
        for(unsigned phase=1;phase<_phaseCount;++phase) {
            unsigned next=phase;
            dispatch_after(dispatch_time(DISPATCH_TIME_NOW,(int64_t)phase*NSEC_PER_SEC),updates,^{
                @try { [self setPhase:next]; }
                @catch(NSException *e) { fprintf(stderr,"matrix_render_exception %s\n",e.reason.UTF8String); exit(22); }
            });
        }
    }
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,(_dynamic ? _phaseCount+1 : 3)*NSEC_PER_SEC),dispatch_get_main_queue(),^{
        puts("matrix_render_complete lifecycle_only_no_pixel_assertion");
        fflush(stdout);
        exit(0);
    });
}
- (void)setPhase:(unsigned)phase {
    CAColorMatrix m=identityMatrix();
    if ([@[@"asymmetric",@"saturate"] containsObject:_caseName] || (_dynamic && (phase==0 || phase==3))) m=asymmetricMatrix();
    else if ([_caseName isEqualToString:@"bias"] || _hasBlur || [_caseName isEqualToString:@"coverage-bias"] ||
        (_dynamic && phase==1)) m=biasMatrix();
    // Only shared changes the filter array. No visible phase marker is drawn.
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    if ([_caseName isEqual:@"swap"]) { m.m11=m.m22=m.m33=0; m.m13=m.m21=m.m32=1; }
    if ([_caseName isEqual:@"negative"]) { m.m11=-.5f; m.m15=.25f; m.m22=1.5f; m.m25=-.125f; }
    if ([_caseName isEqual:@"overrange"]) { m.m11=m.m22=m.m33=4; }
    if ([_caseName isEqual:@"dark-keyboard"]) {
        // 73% of black over the blurred, saturated picture, as the 21D61 UIKit keyboard does it.
        m=identityMatrix();
        m.m11=m.m22=m.m33=m.m44=.27f; m.m45=.73f;
    }
    if ([_caseName isEqual:@"keyboard"]) {
        // Values read from the unmodified 21D61 UIKit keyboard. No layer or
        // application-specific branch exists in the production implementation.
        m=(CAColorMatrix){0x1.236e2ep-3f,-0x1.902dep-4f,-0x1.374bc6p-6f,0,0x1.961e5p-1f,
            -0x1.97f62cp-5f,0x1.8240b8p-4f,-0x1.35a858p-6f,0,0x1.9be76cp-1f,
            -0x1.97f62cp-5f,-0x1.902dep-4f,0x1.62824p-3f,0,0x1.a786c2p-1f,0,0,0,1,0};
    }
    if ([_caseName isEqual:@"flag-true"]) { m=asymmetricMatrix(); [_matrixFilter setValue:@YES forKey:@"inputPremultipliedValues"]; }
    CAColorMatrix secondary=m;
    if ([_caseName isEqual:@"reset"]) {
        m=phase==0 ? asymmetricMatrix() : phase==2 ? biasMatrix() : identityMatrix();
        if (phase%2) {
            ((void (*)(id,SEL))objc_msgSend)(_matrixFilter,NSSelectorFromString(@"setDefaults"));
            if ([_matrixFilter valueForKey:@"inputColorMatrix"]!=nil) fail("setDefaults retained explicit matrix");
            if ([_matrixFilter valueForKey:@"inputPremultipliedValues"]!=nil) fail("setDefaults retained explicit flag");
            BOOL enabled=((BOOL (*)(id,SEL))objc_msgSend)(_matrixFilter,NSSelectorFromString(@"isEnabled"));
            if (!enabled) fail("setDefaults changed enabled state");
        } else {
            assignMatrix(_matrixFilter,m);
            [_matrixFilter setValue:@YES forKey:@"inputPremultipliedValues"];
        }
    } else if ([_caseName isEqual:@"toggle"]) {
        m=phase%2 ? identityMatrix() : asymmetricMatrix();
        if (phase==0) assignMatrix(_matrixFilter,asymmetricMatrix());
        ((void (*)(id,SEL,BOOL))objc_msgSend)(_matrixFilter,NSSelectorFromString(@"setEnabled:"),phase%2==0);
        BOOL enabled=((BOOL (*)(id,SEL))objc_msgSend)(_matrixFilter,NSSelectorFromString(@"isEnabled"));
        if (enabled!=(phase%2==0)) fail("toggle getter disagrees with requested value");
    } else if ([_caseName isEqual:@"shared"]) {
        secondary=phase==1 || phase==2 ? biasMatrix() : asymmetricMatrix();
        m=phase==2 || phase==3 ? identityMatrix() : secondary;
        if (phase==0 || phase==1 || phase==3) assignMatrix(_matrixFilter,secondary);
        if (phase==2) _backdrop.filters=nil;
        if (phase==4) _backdrop.filters=_filters;
        if (phase==2 || phase==3) {
            if (_backdrop.filters.count) fail("primary filter removal failed");
        } else if (_backdrop.filters.firstObject!=_matrixFilter) fail("primary lost shared filter");
        if (_otherBackdrop.filters.firstObject!=_matrixFilter) fail("secondary lost shared filter");
    } else if ([_caseName isEqual:@"background"]) {
        BOOL main=[NSThread isMainThread];
        if (main!=(phase==0)) fail("unexpected thread for matrix update");
        assignMatrix(_matrixFilter,m);
        printf("matrix_render_thread phase=%u main=%d\n",phase,(int)main);
    } else if (_matrixFilter && ![_caseName isEqual:@"nil"]) assignMatrix(_matrixFilter,m);
    [CATransaction commit];
    [CATransaction flush];
    printf("matrix_render_phase phase=%u time=%.9f filter=%p\n",phase,CACurrentMediaTime(),(__bridge void *)_matrixFilter);
    printMatrix(m,phase);
    if (_otherBackdrop) {
        const float *v=(const float *)&secondary;
        printf("matrix_render_secondary_coefficients phase=%u",phase);
        for(unsigned i=0;i<20;++i) printf(" %a",(double)v[i]);
        putchar('\n');
    }
    const float *a=(const float *)&m;
    for(unsigned row=0;row<3;++row) for(unsigned col=0;col<4;++col) {
        const uint8_t *p=sources[row][col];
        // Centers are far from the grid edges and the panel edge, including
        // the 4-point blur halo. expected_nominal_255 is mathematical and unrounded. The host test
        // must substitute calibrated no-filter capture RGBA for these bytes.
        size_t x=(size_t)(((double)col+.5)*(double)_width/4.0);
        size_t y=(size_t)(((double)row+.5)*(double)_height/3.0);
        if (!CGRectContainsPoint(_panel,CGPointMake(((double)x+.5)/_scale,((double)y+.5)/_scale)))
            fail("sample center outside backdrop");
        double expected[4]={p[0],p[1],p[2],p[3]};
        if (_matrixFilter) {
            for(unsigned channel=0;channel<3;++channel) {
                const float *coeff=(_otherBackdrop && col>=2) ? (const float *)&secondary : a;
                double q=coeff[channel*5]*p[0]+coeff[channel*5+1]*p[1]+coeff[channel*5+2]*p[2]+coeff[channel*5+4]*p[3];
                expected[channel]=(1.0-_coverage)*p[channel]+_coverage*q;
            }
        }
        printf("matrix_render_expect phase=%u row=%u col=%u pixel=%zu,%zu nominal_source=%u,%u,%u,%u expected_nominal_255=%.9g,%.9g,%.9g,%.9g\n",
            phase,row,col,x,y,p[0],p[1],p[2],p[3],expected[0],expected[1],expected[2],expected[3]);
    }
    fflush(stdout);
}
@end

int main(int argc,char **argv) {
    setvbuf(stdout,NULL,_IONBF,0);
    @autoreleasepool { return UIApplicationMain(argc,argv,nil,NSStringFromClass(MatrixRender86Delegate.class)); }
}
