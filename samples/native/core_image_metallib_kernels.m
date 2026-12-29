// CIKernel kernelWithFunctionName:fromMetalLibraryData: with kernels compiled
// ahead of time (-fcikernel, MTLFunctionTypeExtern): a color kernel, a sampler
// kernel, and a chain of them, which CoreImage links into one function through
// the device's compiler. The kernels are those of the system's own
// ci_filters.metallib that have no built-in twin of the same name (CoreImage
// takes those from its stitchable library instead). The expected picture is
// computed here.
#import <CoreImage/CoreImage.h>
#import <Foundation/Foundation.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

enum { W = 24, H = 16 };
typedef uint8_t Picture[H][W][4];
static Picture first, second, mask, got, expected;
static CIContext *context;

static CIImage *image(Picture p) {
    return [CIImage imageWithBitmapData:[NSData dataWithBytes:p length:sizeof(Picture)] bytesPerRow:W * 4
                                   size:CGSizeMake(W, H) format:kCIFormatRGBA8 colorSpace:nil];
}
static int check(const char *what, CIImage *out, int tolerance) {
    if (!out) { printf("FAIL %s: no image\n", what); return 1; }
    [context render:out toBitmap:got rowBytes:W * 4 bounds:CGRectMake(0, 0, W, H) format:kCIFormatRGBA8 colorSpace:nil];
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x)
            for (int c = 0; c < 4; ++c)
                if (abs(got[y][x][c] - expected[y][x][c]) > tolerance) {
                    printf("FAIL %s at %d,%d: %d %d %d %d, expected %d %d %d %d\n", what, x, y, got[y][x][0], got[y][x][1],
                           got[y][x][2], got[y][x][3], expected[y][x][0], expected[y][x][1], expected[y][x][2], expected[y][x][3]);
                    return 1;
                }
    printf("ok %s\n", what);
    return 0;
}

int main(void) {
    @autoreleasepool {
        NSError *error = nil;
        NSData *library = [NSData dataWithContentsOfFile:@"/System/Library/Frameworks/CoreImage.framework/ci_filters.metallib"];
        // float4 __select(float4 a, float4 b, float4 c): c ? b : a, by component.
        CIColorKernel *choose = (id)[CIColorKernel kernelWithFunctionName:@"__select" fromMetalLibraryData:library error:&error];
        // float4 _mvbUp(sampler src, float2 dc, float2 scale): the cubic
        // B-spline through src at dc * scale, from four filtered samples.
        CIKernel *spline = [CIKernel kernelWithFunctionName:@"_mvbUp" fromMetalLibraryData:library error:&error];
        if (![choose isKindOfClass:CIColorKernel.class] || !spline) {
            printf("FAIL kernels %s %s %s\n", choose.description.UTF8String, spline.description.UTF8String, error.description.UTF8String);
            return 1;
        }
        for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) {
            const uint8_t a[4] = {x * 10, y * 15, (x ^ y) * 8, 255}, b[4] = {255 - x * 10, 40, x * y / 2, 255};
            const uint8_t m[4] = {x & 1 ? 255 : 0, y & 1 ? 255 : 0, (x + y) % 3 ? 255 : 0, 255};
            memcpy(first[y][x], a, 4);
            memcpy(second[y][x], b, 4);
            memcpy(mask[y][x], m, 4);
        }
        context = [CIContext contextWithOptions:@{kCIContextWorkingColorSpace: NSNull.null}];
        const CGRect all = CGRectMake(0, 0, W, H);

        for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) for (int c = 0; c < 4; ++c)
            expected[y][x][c] = mask[y][x][c] ? second[y][x][c] : first[y][x][c];
        Picture chosen;
        memcpy(chosen, expected, sizeof chosen);
        CIImage *choice = [choose applyWithExtent:all arguments:@[image(first), image(second), image(mask)]];
        int failed = check("color kernel", choice, 0);

        // At the center of a pixel the spline weighs its neighbors by 1, 4, 1.
        // Core Image counts rows from the bottom: y 7.5 is row 8 from the top.
        enum { PX = 10, PY = H - 1 - 7 };
        CIVector *at = [CIVector vectorWithX:21 Y:15], *half = [CIVector vectorWithX:.5 Y:.5];
        CGRect (^whole)(int, CGRect) = ^CGRect(int index, CGRect r) { return all; };
        double one[2][4] = {0};
        for (int s = 0; s < 2; ++s) for (int c = 0; c < 4; ++c)
            for (int j = -1; j < 2; ++j) for (int i = -1; i < 2; ++i)
                one[s][c] += (s ? chosen : first)[PY + j][PX + i][c] * (i ? 1 : 4) * (j ? 1 : 4) / 36.;
        for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) for (int c = 0; c < 4; ++c)
            expected[y][x][c] = (uint8_t)lround(one[0][c]);
        failed |= check("sampler kernel", [spline applyWithExtent:all roiCallback:whole arguments:@[image(first), at, half]], 1);

        // Choose, resample the choice, and choose between that and the first.
        for (int y = 0; y < H; ++y) for (int x = 0; x < W; ++x) for (int c = 0; c < 4; ++c)
            expected[y][x][c] = mask[y][x][c] ? (uint8_t)lround(one[1][c]) : first[y][x][c];
        CIImage *smooth = [spline applyWithExtent:all roiCallback:whole arguments:@[choice, at, half]];
        failed |= check("a chain of kernels", [choose applyWithExtent:all arguments:@[image(first), smooth, image(mask)]], 1);
        if (!failed) puts("PASS Core Image kernels of a Metal library");
        return failed;
    }
}
