// A window's layer tree drawn once by renderInContext:, and once recorded in a
// CGDisplayList and replayed in bands by several threads, as IPAShim's
// CAContext.m (beginBands) does. For each kind of content:
//   undivided  one replay must give the same bytes as direct drawing;
//   divided    each band draws a margin of rows more than it keeps. Content
//              without resampling or slanted edges must be equal, and the rest
//              may only differ by what cannot be seen.
#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>
#include <dispatch/dispatch.h>
#include <stdio.h>
#include <string.h>

typedef struct CGDisplayList *CGDisplayListRef;
extern CGDisplayListRef CGDisplayListCreateWithRect(CFDictionaryRef info, CGRect);
extern CGContextRef CGDisplayListContextCreate(CGDisplayListRef);
extern void CGDisplayListDrawInContext(CGDisplayListRef, CGContextRef);

enum { width = 390, height = 844, scale = 3, w = width * scale, h = height * scale, bands = 12, margin = 8 };
static CGColorSpaceRef rgb;

static CGContextRef canvas(void *data, size_t rows) {
    return CGBitmapContextCreate(data, w, rows, 8, w * 4, rgb, kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
}
static void place(CGContextRef c) {
    CGContextTranslateCTM(c, 0, h);
    CGContextScaleCTM(c, scale, -scale);
}
static UIImage *picture(unsigned side) {
    uint8_t *p = malloc(side * side * 4);
    for (unsigned i = 0; i < side * side; i++) {
        const double x = i % side, y = i / side;
        p[i * 4] = 128 + 100 * sin(x * .11 + y * .03); p[i * 4 + 1] = 128 + 100 * sin(y * .17);
        p[i * 4 + 2] = 128 + 90 * cos((x + y) * .07); p[i * 4 + 3] = 255;
    }
    CGContextRef c = CGBitmapContextCreate(p, side, side, 8, side * 4, rgb, kCGImageAlphaPremultipliedLast);
    CGImageRef image = CGBitmapContextCreateImage(c);
    UIImage *result = [UIImage imageWithCGImage:image];
    CGImageRelease(image); CGContextRelease(c); free(p);
    return result;
}

static const struct { const char *name; int most; } kinds[] = {
    {"solid", 0}, {"gradient", 1}, {"text", 1}, {"rotated", 12}, {"group", 0}, {"mask", 1},
    {"shadow", 0}, {"scaled image", 4}, {"image", 0}, {"pattern", 0}, {"rounded image", 4},
};

static UIView *window(int kind) {
    UIView *all = [[UIView alloc] initWithFrame:CGRectMake(0, 0, width, height)];
    all.backgroundColor = UIColor.whiteColor;
    for (int i = 0; i < 10; i++) {
        UIView *v = [[UIView alloc] initWithFrame:CGRectMake(8 + i % 2 * 189, 7.33 + i / 2 * 171.5, 183, 163)];
        v.backgroundColor = [UIColor colorWithHue:i / 10. saturation:.6 brightness:.8 alpha:1];
        v.layer.cornerRadius = kind < 7 || kind == 10 ? 9 : 0;
        if (kind == 1) {
            CAGradientLayer *g = [CAGradientLayer layer];
            g.frame = v.bounds;
            g.colors = @[(id)UIColor.clearColor.CGColor, (id)UIColor.blackColor.CGColor];
            [v.layer addSublayer:g];
        } else if (kind == 2) {
            UILabel *label = [[UILabel alloc] initWithFrame:v.bounds];
            label.numberOfLines = 0;
            label.font = [UIFont systemFontOfSize:13];
            label.text = [@"" stringByPaddingToLength:150 withString:@"商品横带并行绘制 price 99 " startingAtIndex:0];
            [v addSubview:label];
        } else if (kind == 3) v.transform = CGAffineTransformMakeRotation(.13);
        else if (kind == 4) {
            v.alpha = .6;
            UIView *inner = [[UIView alloc] initWithFrame:CGRectMake(20, 20, 100, 130)];
            inner.backgroundColor = UIColor.redColor;
            [v addSubview:inner];
        } else if (kind == 5) {
            CAShapeLayer *mask = [CAShapeLayer layer];
            mask.path = [UIBezierPath bezierPathWithOvalInRect:v.bounds].CGPath;
            v.layer.mask = mask;
        } else if (kind == 6) {
            v.layer.shadowOpacity = .35; v.layer.shadowRadius = 5;
        } else if (kind == 7 || kind == 10) {
            v.layer.contents = (id)picture(220 + i * 47).CGImage;
            v.clipsToBounds = kind == 10;
        } else if (kind == 8) { // one image pixel per screen pixel
            v.frame = CGRectMake(8 + i % 2 * 189, 7 + i / 2 * 171, 183, 163);
            v.layer.contents = (id)picture(700).CGImage;
            v.layer.contentsScale = scale;
            v.layer.contentsGravity = kCAGravityTopLeft;
            v.clipsToBounds = YES;
        } else if (kind == 9) v.backgroundColor = [UIColor colorWithPatternImage:picture(13)];
        [all addSubview:v];
    }
    [all layoutIfNeeded];
    return all;
}

int main(void) {
    int failed = 0;
    double serial = 0, divided = 0;
    @autoreleasepool {
        rgb = CGColorSpaceCreateDeviceRGB();
        uint8_t *whole = malloc(h * w * 4), *parts = malloc(h * w * 4), *again = malloc(h * w * 4);
        for (int kind = 0; kind < (int)(sizeof kinds / sizeof *kinds); kind++) {
            UIView *view = window(kind);
            [CATransaction flush];
            memset(whole, 0x55, h * w * 4); memset(parts, 0x55, h * w * 4); memset(again, 0x55, h * w * 4);
            double t = CACurrentMediaTime();
            CGContextRef c = canvas(whole, h);
            place(c);
            [view.layer renderInContext:c];
            CGContextRelease(c);
            serial += CACurrentMediaTime() - t;

            t = CACurrentMediaTime();
            CGDisplayListRef list = CGDisplayListCreateWithRect(NULL, CGRectMake(0, 0, w, h));
            c = CGDisplayListContextCreate(list);
            if (!list || !c) return 2;
            place(c);
            [view.layer renderInContext:c];
            CGContextRelease(c);
            uint8_t *kept[bands], **strips = kept;
            dispatch_queue_t queue = dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0);
            dispatch_apply(bands, queue, ^(size_t i) { @autoreleasepool {
                const size_t low = h * i / bands, high = h * (i + 1) / bands; // rows from the top
                const size_t top = low < margin ? 0 : low - margin, end = MIN((size_t)h, high + margin);
                strips[i] = malloc((end - top) * w * 4);
                memcpy(strips[i], parts + top * w * 4, (end - top) * w * 4);
                CGContextRef band = canvas(strips[i], end - top);
                CGContextTranslateCTM(band, 0, -(CGFloat)(h - end));
                CGDisplayListDrawInContext(list, band);
                CGContextRelease(band);
            }});
            dispatch_apply(bands, queue, ^(size_t i) {
                const size_t low = h * i / bands, high = h * (i + 1) / bands, top = low < margin ? 0 : low - margin;
                memcpy(parts + low * w * 4, strips[i] + (low - top) * w * 4, (high - low) * w * 4);
                free(strips[i]);
            });
            divided += CACurrentMediaTime() - t;
            c = canvas(again, h);
            CGDisplayListDrawInContext(list, c);
            CGContextRelease(c);
            size_t different = 0; int most = 0;
            for (size_t i = 0; i < h * w * 4; i++) if (whole[i] != parts[i]) {
                different++;
                most = MAX(most, abs(whole[i] - parts[i]));
            }
            const BOOL same = !memcmp(whole, again, h * w * 4), ok = same && most <= kinds[kind].most;
            printf("%-13s undivided %s, divided %zu bytes differ by at most %d%s\n", kinds[kind].name,
                   same ? "equal" : "DIFFERENT", different, most, ok ? "" : "  FAILED");
            failed += !ok;
            CFRelease(list);
        }
    }
    printf("direct %.0f ms, recorded and divided %.0f ms\nbanded drawing %s\n", serial * 1e3, divided * 1e3,
           failed ? "failed" : "verified");
    return failed != 0;
}
