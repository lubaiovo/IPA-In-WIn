// QuartzCore's own CARenderer draws a layer tree into a Metal texture. The
// reference is -renderInContext: except where 21D61 uses different filters
// or interpolation in its Metal renderer.
// Prints one line per kind of content and "layer renderer verified".
#import <Foundation/Foundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <QuartzCore/QuartzCore.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>

enum { W = 320, H = 240 };
static CGColorRef rgb(CGFloat r, CGFloat g, CGFloat b, CGFloat a) {
    static CGColorSpaceRef space;
    if (!space) space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGFloat c[4] = {r,g,b,a};
    return (CGColorRef)CFAutorelease(CGColorCreate(space,c));
}
static CGContextRef canvas(size_t w, size_t h, void *data) {
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef c = CGBitmapContextCreate(data,w,h,8,w*4,space,kCGImageAlphaPremultipliedFirst|kCGBitmapByteOrder32Little);
    CGColorSpaceRelease(space);
    return c;
}
static void pixel(uint8_t *q, size_t x, size_t y, size_t w, size_t h) {
    q[0] = x*255/w; q[1] = y*255/h; q[2] = (x/8+y/8)%2*200; q[3] = 255;
}
static CGImageRef picture(size_t w, size_t h) {
    CGContextRef c = canvas(w,h,NULL);
    uint8_t *p = CGBitmapContextGetData(c);
    for (size_t y=0; y<h; ++y) for (size_t x=0; x<w; ++x) {
        pixel(p+(y*w+x)*4,x,y,w,h);
    }
    CGImageRef image = CGBitmapContextCreateImage(c);
    CGContextRelease(c);
    return (CGImageRef)CFAutorelease(image);
}
// CALayer's default minification and magnification filters are both linear.
// Sample at pixel centers, clamping at the edges. CG's image resampler uses
// a different kernel, especially when reducing the checkerboard by 3x.
static void scaled(uint8_t *dst, int left, int top, int width, int height, int w, int h) {
    for (int y=0; y<height; ++y) for (int x=0; x<width; ++x) {
        double u = fmin(w-1,fmax(0,(x+.5)*w/width-.5));
        double v = fmin(h-1,fmax(0,(y+.5)*h/height-.5));
        double dx = u-floor(u), dy = v-floor(v);
        uint8_t a[4], b[4], c[4], d[4];
        pixel(a,floor(u),floor(v),w,h); pixel(b,ceil(u),floor(v),w,h);
        pixel(c,floor(u),ceil(v),w,h); pixel(d,ceil(u),ceil(v),w,h);
        uint8_t *q = dst+((top+y)*W+left+x)*4;
        for (int i=0; i<4; ++i)
            q[i] = lround((a[i]*(1-dx)+b[i]*dx)*(1-dy)+(c[i]*(1-dx)+d[i]*dx)*dy);
    }
}
static CALayer *box(CALayer *parent, CGRect frame, CGColorRef color) {
    CALayer *l = [CALayer layer];
    l.frame = frame; l.backgroundColor = color;
    [parent addSublayer:l];
    return l;
}
static void build(int kind, CALayer *root) {
    root.backgroundColor = rgb(1,1,1,1);
    if (kind == 0) {
        box(root,CGRectMake(10,20,100,50),rgb(.9,.1,.2,1));
        box(root,CGRectMake(60,40,100,90),rgb(.1,.4,.8,.5));
    } else if (kind == 1) {
        CALayer *l = box(root,CGRectMake(20,30,64,48),NULL); l.contents = (__bridge id)picture(64,48);
    } else if (kind == 2) {
        CALayer *l = box(root,CGRectMake(20,30,200,150),NULL); l.contents = (__bridge id)picture(64,48);
        l = box(root,CGRectMake(230,30,40,30),NULL); l.contents = (__bridge id)picture(120,90);
    } else if (kind == 3) {
        CALayer *l = box(root,CGRectMake(20,20,120,80),rgb(.2,.6,.3,1)); l.cornerRadius = 16; l.masksToBounds = YES;
        CALayer *i = box(l,CGRectMake(20,20,120,80),NULL); i.contents = (__bridge id)picture(120,80);
        l = box(root,CGRectMake(170,30,100,100),rgb(.2,.2,.7,1)); l.cornerRadius = 50; l.borderWidth = 4; l.borderColor = rgb(1,.6,0,1);
    } else if (kind == 4) {
        CALayer *l = box(root,CGRectMake(40,40,120,80),NULL); l.opacity = .5;
        box(l,CGRectMake(0,0,80,60),rgb(1,0,0,1)); box(l,CGRectMake(40,20,80,60),rgb(0,0,1,1));
    } else if (kind == 5) {
        CAGradientLayer *g = [CAGradientLayer layer]; g.frame = CGRectMake(20,20,200,120);
        g.colors = @[(__bridge id)rgb(1,0,0,1),(__bridge id)rgb(0,1,0,1),(__bridge id)rgb(0,0,1,1)];
        [root addSublayer:g];
    } else if (kind == 6) {
        CALayer *l = box(root,CGRectMake(60,50,120,80),rgb(1,1,1,1));
        l.shadowColor = rgb(0,0,0,1); l.shadowOpacity = .5; l.shadowRadius = 6; l.shadowOffset = CGSizeMake(0,4);
    } else if (kind == 7) {
        CAShapeLayer *s = [CAShapeLayer layer]; s.frame = CGRectMake(0,0,W,H);
        CGMutablePathRef p = CGPathCreateMutable();
        CGPathMoveToPoint(p,NULL,30,200); CGPathAddCurveToPoint(p,NULL,80,10,200,220,280,40); CGPathAddLineToPoint(p,NULL,280,200); CGPathCloseSubpath(p);
        s.path = p; CGPathRelease(p);
        s.fillColor = rgb(.9,.8,.2,1); s.strokeColor = rgb(.1,.1,.1,1); s.lineWidth = 3;
        [root addSublayer:s];
    } else if (kind == 8) {
        CALayer *l = box(root,CGRectMake(60,50,160,100),NULL); l.contents = (__bridge id)picture(160,100);
        CALayer *m = [CALayer layer]; m.frame = CGRectMake(20,10,100,70); m.backgroundColor = rgb(0,0,0,1); m.cornerRadius = 20;
        l.mask = m;
    } else {
        CALayer *l = box(root,CGRectMake(80,60,120,80),rgb(.3,.7,.6,1)); l.transform = CATransform3DMakeRotation(.3,0,0,1);
    }
}

static void reference(int kind, CALayer *root, uint8_t *expected) {
    if (kind == 2) {
        memset(expected,255,W*H*4);
        scaled(expected,20,30,200,150,64,48);
        scaled(expected,230,30,40,30,120,90);
    } else if (kind == 5) {
        // CA::Render::GradientLayer::color_map (21D61 0x1894caa34)
        // interpolates the stop components, here opaque sRGB. The CG path
        // (-_renderBackgroundInContext:) makes a separate CGGradient.
        memset(expected,255,W*H*4);
        for (int y=0; y<120; ++y) for (int x=0; x<200; ++x) {
            uint8_t *q = expected+((20+y)*W+20+x)*4;
            int t = lround((y%60+.5)*255/60);
            q[0] = y<60 ? 0 : t;
            q[1] = y<60 ? t : 255-t;
            q[2] = y<60 ? 255-t : 0;
        }
    } else {
        // CG shadows in a bitmap context use device space even with a
        // flipped CTM. Positive layer y goes down in the rendered texture.
        CALayer *shadow = kind == 6 ? root.sublayers.firstObject : nil;
        CGSize offset = shadow.shadowOffset;
        if (shadow) shadow.shadowOffset = CGSizeMake(offset.width,-offset.height);
        CGContextRef c = canvas(W,H,expected);
        CGContextTranslateCTM(c,0,H); CGContextScaleCTM(c,1,-1);
        [root renderInContext:c];
        CGContextRelease(c);
        if (shadow) shadow.shadowOffset = offset;
    }
}

int main(int argc, char **argv) {
    @autoreleasepool {
        setvbuf(stdout,NULL,_IOLBF,0);
        static const char *names[] = {"solid","image","scaled image","rounded","group opacity","gradient","shadow","shape","mask","rotated"};
        const int only = argc > 1 ? atoi(argv[1]) : -1;
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        id<MTLCommandQueue> queue = [device newCommandQueue];
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:W height:H mipmapped:NO];
        d.usage = MTLTextureUsageRenderTarget|MTLTextureUsageShaderRead; d.storageMode = MTLStorageModeShared;
        id<MTLTexture> texture = [device newTextureWithDescriptor:d];
        fprintf(stderr,"device %s texture %p\n",device.name.UTF8String,texture);
        CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CARenderer *renderer = [CARenderer rendererWithMTLTexture:texture options:@{
            kCARendererMetalCommandQueue:queue, kCARendererColorSpace:(__bridge id)space}];
        fprintf(stderr,"renderer %p\n",renderer);
        if (!renderer) return 2;
        renderer.bounds = CGRectMake(0,0,W,H);
        int bad = 0;
        for (int kind=0; kind<10; ++kind) {
            if (only >= 0 && kind != only) continue;
            CALayer *root = [CALayer layer];
            [CATransaction begin]; [CATransaction setDisableActions:YES];
            root.frame = CGRectMake(0,0,W,H);
            build(kind,root);
            uint8_t *expected = calloc(W*H,4), *seen = calloc(W*H,4);
            reference(kind,root,expected);
            // Match WindowRenderer.m: turn contents upright while keeping
            // the sublayer frames in their original top-down positions.
            root.geometryFlipped = YES;
            root.transform = CATransform3DMakeScale(1,-1,1);
            [CATransaction commit];
            CFTimeInterval start = CACurrentMediaTime();
            renderer.layer = root;
            [CATransaction flush];
            [renderer beginFrameAtTime:CACurrentMediaTime() timeStamp:NULL];
            [renderer addUpdateRect:renderer.bounds];
            [renderer render];
            [renderer endFrame];
            id<MTLCommandBuffer> last = [queue commandBuffer]; [last commit]; [last waitUntilCompleted];
            const double ms = (CACurrentMediaTime()-start)*1e3;
            [texture getBytes:seen bytesPerRow:W*4 fromRegion:MTLRegionMake2D(0,0,W,H) mipmapLevel:0];
            size_t flipped=0;
            for (size_t y=0; y<H; ++y) for (size_t x=0; x<W*4; ++x) flipped += abs(expected[(H-1-y)*W*4+x]-seen[y*W*4+x]) > 16;
            size_t above2=0, above16=0; int most=0, painted=0;
            for (size_t i=0; i<W*H*4; ++i) { const int e = abs(expected[i]-seen[i]); above2 += e>2; above16 += e>16; if (e>most) most=e; painted += seen[i] != 0 && seen[i] != 255; }
            printf("%s: above2=%zu above16=%zu most=%d flipped16=%zu partial=%d ms=%.1f\n",names[kind],above2,above16,most,flipped,painted,ms);
            bad += above16 > W*H*4/100;
            if (argc > 2) { // the two pictures, for a look at them
                for (int part=0; part<2; ++part) {
                    printf("picture %d %d ",kind,part);
                    const uint8_t *q = part ? seen : expected;
                    for (size_t i=0; i<W*H*4; ++i) if (i%4!=3) printf("%02x",q[i]);
                    printf("\n");
                }
            }
            free(expected); free(seen);
        }
        if (bad) { printf("%d kinds differ\n",bad); return 1; }
        printf("layer renderer verified\n");
    }
    return 0;
}
