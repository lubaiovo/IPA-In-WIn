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
    float radius;
    BOOL normalize;
} IPABackdropMatrixDescription;

// 0 means no enabled matrix, 1 is the supported sequence, -1 is an explicit
// unsupported matrix or sequence. This function never changes a filter.
static inline int ipa_describe_backdrop_matrix(NSArray *filters,
        IPABackdropMatrixDescription *out, const char **reason) {
    memset(out, 0, sizeof(*out));
    *reason = "CABackdropLayer colorMatrix parameters";
    @try {
        NSUInteger enabledCount = 0, matrixCount = 0;
        id first = nil, second = nil, matrix = nil;
        for (id filter in filters) {
            if ([filter respondsToSelector:@selector(isEnabled)] &&
                !((BOOL (*)(id, SEL))objc_msgSend)(filter, @selector(isEnabled))) continue;
            if (!enabledCount) first = filter;
            else if (enabledCount == 1) second = filter;
            ++enabledCount;
            if ([[filter valueForKey:@"type"] isEqual:@"colorMatrix"]) {
                matrix = filter;
                ++matrixCount;
            }
        }
        if (!matrixCount) return 0;
        if (matrixCount != 1 || enabledCount > 2 ||
            (enabledCount == 2 && (second != matrix ||
             ![[first valueForKey:@"type"] isEqual:@"gaussianBlur"]))) {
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
        // For this alpha-preserving specialization shader 18/19 selection
        // is independent of the flag. No unpremultiplication is performed.
        for (unsigned i = 0; i < 20; ++i) if (!isfinite(m[i])) return -1;
        if (m[3] != 0 || m[8] != 0 || m[13] != 0 || m[15] != 0 ||
            m[16] != 0 || m[17] != 0 || m[18] != 1 || m[19] != 0) {
            *reason = "CABackdropLayer colorMatrix alpha-changing form";
            return -1;
        }
        for (unsigned row = 0; row < 3; ++row) {
            for (unsigned col = 0; col < 3; ++col) out->rows[row*4+col] = m[row*5+col];
            out->rows[row*4+3] = m[row*5+4];
        }
        if (enabledCount == 2) {
            id radius = [first valueForKey:@"inputRadius"];
            if (radius && ![radius isKindOfClass:NSNumber.class]) return -1;
            out->radius = radius ? [radius floatValue] : 0;
            if (!isfinite(out->radius) || out->radius < 0) return -1;
            id normalize = [first valueForKey:@"inputNormalizeEdges"];
            if (normalize && ![normalize isKindOfClass:NSNumber.class]) return -1;
            out->normalize = [normalize boolValue];
        }
        return 1;
    } @catch (NSException *exception) {
        (void)exception;
        return -1;
    }
}
