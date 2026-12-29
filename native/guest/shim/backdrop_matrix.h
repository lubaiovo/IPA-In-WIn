#pragma once
#import <Foundation/Foundation.h>
#import <objc/message.h>
#include <math.h>
#include <string.h>

// 21D61 QuartzCore ColorMatrix::is_alpha_identity (0x189461804) and
// OGL shader 19 (0x189716c9f). See docs/analysis/color-matrix-plan.md.
// The NSValue is 4 x 5 row-major floats. Shader rows contain RGB and bias.
typedef struct {
    float rows[12];
    float alpha[2]; // form 2: the scale and the bias of alpha
    float radius;
    BOOL normalize;
} IPABackdropMatrixDescription;

// 0 means no enabled matrix, 1 a matrix that leaves alpha unchanged, 2 one that
// scales and offsets alpha (shader 20, 0x1896e881e), -1 is an explicit
// unsupported matrix or sequence. This function never changes a filter.
//
// Supported is a gaussianBlur, then colorSaturate, then the matrix; each of the
// first two may be missing. The dark keyboard of 21D61 has all three. Saturation
// is linear in RGB and does not touch alpha, so it becomes part of the matrix.
static inline int ipa_describe_backdrop_matrix(NSArray *filters,
        IPABackdropMatrixDescription *out, const char **reason) {
    memset(out, 0, sizeof(*out));
    *reason = "CABackdropLayer colorMatrix parameters";
    @try {
        NSUInteger matrixCount = 0;
        id blur = nil, matrix = nil;
        float saturation = 1;
        BOOL ordered = YES, colored = NO;
        for (id filter in filters) {
            if ([filter respondsToSelector:@selector(isEnabled)] &&
                !((BOOL (*)(id, SEL))objc_msgSend)(filter, @selector(isEnabled))) continue;
            NSString *type = [filter valueForKey:@"type"];
            if (matrix) ordered = NO;
            if ([type isEqual:@"colorMatrix"]) {
                matrix = filter;
                ++matrixCount;
            } else if ([type isEqual:@"gaussianBlur"] && !blur && !colored) blur = filter;
            else if ([type isEqual:@"colorSaturate"]) {
                id amount = [filter valueForKey:@"inputAmount"];
                if (amount && ![amount isKindOfClass:NSNumber.class]) ordered = NO;
                else if (amount) saturation *= [amount floatValue];
                colored = YES;
            } else ordered = NO;
        }
        if (!matrixCount) return 0;
        if (matrixCount != 1 || !ordered) {
            *reason = "CABackdropLayer colorMatrix filter order";
            return -1;
        }
        float m[20] = {0};
        m[0] = m[6] = m[12] = m[18] = 1;
        id value = [matrix valueForKey:@"inputColorMatrix"];
        if (value) {
            // Reject NSNumber (an NSValue subclass), unrelated structs and
            // malformed encodings before copying the fixed-size value.
            if (![value isKindOfClass:NSValue.class] || [value isKindOfClass:NSNumber.class]) return -1;
            const char *encoding = [value objCType];
            if (!encoding || strcmp(encoding, "{CAColorMatrix=ffffffffffffffffffff}")) return -1;
            NSUInteger size = 0;
            NSGetSizeAndAlignment(encoding, &size, NULL);
            if (size != sizeof(m)) return -1;
            [value getValue:m size:sizeof(m)];
        }
        id flag = [matrix valueForKey:@"inputPremultipliedValues"];
        if (flag && (![flag isKindOfClass:NSNumber.class] || !isfinite([flag doubleValue]))) return -1;
        for (unsigned i = 0; i < 20; ++i) if (!isfinite(m[i])) return -1;
        if (!isfinite(saturation)) return -1;
        // For the alpha-preserving specialization shader 18/19 selection
        // is independent of the flag. No unpremultiplication is performed.
        // The other form is shader 20 only while the flag is false.
        const BOOL alphaKept = m[18] == 1 && m[19] == 0;
        if (m[3] != 0 || m[8] != 0 || m[13] != 0 || m[15] != 0 ||
            m[16] != 0 || m[17] != 0 || (!alphaKept && [flag boolValue])) {
            *reason = "CABackdropLayer colorMatrix alpha-changing form";
            return -1;
        }
        // The Rec. 709 weights of QuartzCore's saturation matrix.
        const float weight[3] = {0.2126f, 0.7152f, 0.0722f};
        for (unsigned row = 0; row < 3; ++row) {
            const float *in = m + row*5, sum = in[0] + in[1] + in[2];
            for (unsigned col = 0; col < 3; ++col)
                out->rows[row*4+col] = saturation == 1 ? in[col] : saturation*in[col] + (1-saturation)*weight[col]*sum;
            out->rows[row*4+3] = in[4];
        }
        out->alpha[0] = m[18]; out->alpha[1] = m[19];
        if (blur) {
            id radius = [blur valueForKey:@"inputRadius"];
            if (radius && ![radius isKindOfClass:NSNumber.class]) return -1;
            out->radius = radius ? [radius floatValue] : 0;
            if (!isfinite(out->radius) || out->radius < 0) return -1;
            id normalize = [blur valueForKey:@"inputNormalizeEdges"];
            if (normalize && ![normalize isKindOfClass:NSNumber.class]) return -1;
            out->normalize = [normalize boolValue];
        }
        return alphaKept ? 1 : 2;
    } @catch (NSException *exception) {
        (void)exception;
        return -1;
    }
}
