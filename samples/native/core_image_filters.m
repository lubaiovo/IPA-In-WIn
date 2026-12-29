// Every built-in Core Image filter, drawn from the same two pictures. A filter
// that stops the process is named by the last "begin" line; start again after
// it with its index. (kCIContextUseSoftwareRenderer is no second opinion: on
// iOS 17 that context draws with Metal too.)
//   core_image_filters [first index] [only this filter | -] [pixels]
#import <CoreImage/CoreImage.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { kSize = 64, kStride = kSize * 4 };

// A smooth picture with an edge, a bright spot and a translucent corner.
static CIImage *picture(unsigned variant, CGColorSpaceRef space) {
    static uint8_t pixels[kSize * kStride];
    for (int y = 0; y < kSize; ++y) for (int x = 0; x < kSize; ++x) {
        uint8_t *p = pixels + y * kStride + 4 * x;
        const int edge = x > 40 && y > 20 && y < 50, spot = (x - 18) * (x - 18) + (y - 40) * (y - 40) < 36;
        double r = 0.15 + 0.7 * x / kSize, g = 0.2 + 0.6 * y / kSize, b = 0.5 + 0.3 * sin((x + 2 * y) * 0.12);
        if (variant) { const double t = r; r = b; b = g; g = t; }
        if (edge) { r *= 0.4; g = 0.8; }
        if (spot) r = g = b = 0.97;
        const double a = variant && x < 16 && y < 16 ? 0.5 : 1; // premultiplied
        p[0] = (uint8_t)lround(r * a * 255); p[1] = (uint8_t)lround(g * a * 255); p[2] = (uint8_t)lround(b * a * 255);
        p[3] = (uint8_t)lround(a * 255);
    }
    return [CIImage imageWithBitmapData:[NSData dataWithBytes:pixels length:sizeof pixels] bytesPerRow:kStride
                                   size:CGSizeMake(kSize, kSize) format:kCIFormatRGBA8 colorSpace:space];
}

static NSData *cube(unsigned n) {
    NSMutableData *data = [NSMutableData dataWithLength:n * n * n * 16];
    float *p = data.mutableBytes;
    for (unsigned b = 0; b < n; ++b) for (unsigned g = 0; g < n; ++g) for (unsigned r = 0; r < n; ++r, p += 4) {
        const float d = n - 1;
        p[0] = 1 - r / d; p[1] = g / d * 0.5f; p[2] = b / d; p[3] = 1;
    }
    return data;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0);
        const int first = argc > 1 ? atoi(argv[1]) : 0;
        NSString *only = argc > 2 && strcmp(argv[2], "-") ? @(argv[2]) : nil;
        const bool dump = argc > 3;
        CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        CIContext *context = [CIContext contextWithMTLDevice:device options:nil];
        NSArray<NSString *> *names = [[CIFilter filterNamesInCategory:kCICategoryBuiltIn] sortedArrayUsingSelector:@selector(compare:)];
        printf("%lu filters\n", (unsigned long)names.count);
        for (int i = first; i < (int)names.count; ++i) @autoreleasepool {
            NSString *name = names[i];
            if (only && ![name isEqual:only]) continue;
            // Asks Vision for a mask, which a phone's neural engine makes.
            if (!only && [name isEqual:@"CIPersonSegmentation"]) { printf("skip %s needs the neural engine\n", name.UTF8String); continue; }
            printf("begin %d %s\n", i, name.UTF8String);
            CIFilter *filter = [CIFilter filterWithName:name];
            [filter setDefaults];
            unsigned images = 0;
            for (NSString *key in filter.inputKeys) {
                NSDictionary *about = filter.attributes[key];
                NSString *class = [about isKindOfClass:NSDictionary.class] ? about[kCIAttributeClass] : nil;
                if ([class isEqual:@"CIImage"]) [filter setValue:picture(images++, space) forKey:key];
                else if ([key isEqual:@"inputCubeData"] || [key isEqual:@"inputCube0Data"] || [key isEqual:@"inputCube1Data"]) {
                    [filter setValue:@8 forKey:@"inputCubeDimension"];
                    [filter setValue:cube(8) forKey:key];
                    if ([filter.inputKeys containsObject:@"inputColorSpace"]) [filter setValue:(__bridge id)space forKey:@"inputColorSpace"];
                } else if ([key isEqual:@"inputMessage"])
                    [filter setValue:[name containsString:@"Barcode"] || [name containsString:@"Code"] ? [@"12345678" dataUsingEncoding:NSASCIIStringEncoding] : nil forKey:key];
                else if ([key isEqual:@"inputText"]) [filter setValue:@"Text" forKey:key];
                // The defaults are for pictures of some hundred pixels.
                else if ([key isEqual:@"inputCenter"]) [filter setValue:[CIVector vectorWithX:kSize / 2 Y:kSize / 2] forKey:key];
                else if ([key isEqual:@"inputRadius"] && [[filter valueForKey:key] doubleValue] > 24) [filter setValue:@24 forKey:key];
                else if ([key isEqual:@"inputWidth"] && [[filter valueForKey:key] doubleValue] > 20) [filter setValue:@20 forKey:key];
            }
            CIImage *output = nil;
            @try { output = filter.outputImage; } @catch (NSException *e) { printf("skip %s exception %s\n", name.UTF8String, e.reason.UTF8String); continue; }
            if (!output) { printf("skip %s no output\n", name.UTF8String); continue; }
            CGRect extent = output.extent;
            CGRect bounds = CGRectIsInfinite(extent) || CGRectContainsRect(extent, CGRectMake(0, 0, kSize, kSize))
                ? CGRectMake(0, 0, kSize, kSize) : CGRectIntegral(CGRectIntersection(extent, CGRectMake(floor(extent.origin.x), floor(extent.origin.y), kSize, kSize)));
            if (CGRectIsEmpty(bounds)) { printf("skip %s empty\n", name.UTF8String); continue; }
            static uint8_t pixels[kSize * kStride];
            memset(pixels, 0, sizeof pixels);
            [context render:output toBitmap:pixels rowBytes:kStride bounds:bounds format:kCIFormatRGBA8 colorSpace:space];
            const unsigned w = (unsigned)bounds.size.width, h = (unsigned)bounds.size.height;
            unsigned drawn = 0;
            for (unsigned y = 0; y < h; ++y) for (unsigned x = 0; x < w; ++x) drawn += pixels[y * kStride + 4 * x + 3] != 0;
            printf("drew %s %ux%u, %.3f of it\n", name.UTF8String, w, h, (double)drawn / (w * h));
            if ([name isEqual:@"CIColorCubeWithColorSpace"]) {
                // The cube is linear in each channel: red is reversed, green halved.
                static uint8_t from[kSize * kStride];
                [context render:picture(0, space) toBitmap:from rowBytes:kStride bounds:bounds format:kCIFormatRGBA8 colorSpace:space];
                int worst = 0;
                for (unsigned k = 0; k < kSize * kStride; k += 4) {
                    const int want[4] = {255 - from[k], (from[k + 1] + 1) / 2, from[k + 2], 255};
                    for (int c = 0; c < 4; ++c) worst = MAX(worst, abs(want[c] - pixels[k + c]));
                }
                printf("color cube %s, off by %d of 255 at most\n", worst <= 2 ? "verified" : "WRONG", worst);
            }
            if (dump) printf("pixels %s %s\n", name.UTF8String,
                             [[NSData dataWithBytes:pixels length:sizeof pixels] base64EncodedStringWithOptions:0].UTF8String);
        }
        puts("filters done");
    }
    return 0;
}
