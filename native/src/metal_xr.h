#pragma once
#include "metal_wide.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace ipa {
// BGR10_XR (see metal_bgr10_xr) against the half-float RGBA texels that
// stand for it. Every code is a normal half after rounding to nearest even;
// a texel the GPU wrote rounds to the nearest code within 0-1023 (NaN to 0.0).
// Ordinary RGB XR codes are the rational lattice (code - 384)/510.
// Every nonzero legal code maps to a normal half; no midpoint is reachable.
constexpr uint16_t xr_rgb_half(unsigned code) {
    const int centered=int(code&1023u)-384;
    if (!centered) return 0;
    unsigned magnitude=unsigned(centered<0?-centered:centered);
    unsigned biased_exp=15;
    while (magnitude<510u) { magnitude<<=1; --biased_exp; }
    // Use nearest rounding on the exact rational significand. The numerator
    // is even and the halfway remainder 255 is odd, so ties cannot occur.
    const unsigned significand=(magnitude*1024u+255u)/510u;
    return uint16_t((centered<0?0x8000u:0u) | (biased_exp<<10) | (significand-1024u));
}
// Explicit alpha is linear UNORM. Normalize exact n/255 with integer
// arithmetic; an odd denominator makes an exact halfway impossible.
constexpr uint16_t xr_alpha_half(unsigned code) {
    unsigned magnitude=code&255u;
    if (!magnitude) return 0;
    unsigned biased_exp=15;
    while (magnitude<255u) { magnitude<<=1; --biased_exp; }
    const unsigned significand=(magnitude*1024u+127u)/255u;
    return uint16_t((biased_exp<<10) | (significand-1024u));
}
template<bool Alpha>
inline uint16_t xr_half(unsigned code) {
    static const auto table = [] {
        std::array<uint16_t, Alpha ? 256 : 1024> out{};
        for (unsigned n = 0; n < out.size(); ++n) {
            if constexpr (Alpha) out[n] = xr_alpha_half(n);
            else out[n] = xr_rgb_half(n);
        }
        return out;
    }();
    return table[code & (table.size()-1)];
}
inline double xr_half_value(uint16_t half) {
    const unsigned exponent = half >> 10 & 0x1f, fraction = half & 0x3ff;
    double value = exponent == 31 ? (fraction ? std::nan("") : HUGE_VAL) :
        exponent ? std::ldexp(double(fraction | 0x400), int(exponent) - 25) : std::ldexp(double(fraction), -24);
    if (half & 0x8000) value = -value;
    return std::isnan(value) ? 0.0 : value;
}
// Readback color uses exact nearest-even on the binary16 lattice. Only
// lookup construction uses this arithmetic, never the per-pixel hot loop.
constexpr uint16_t xr_rgb_code(uint16_t half) {
    const unsigned exponent=(half>>10)&31u, fraction=half&1023u;
    const bool negative=(half&0x8000u)!=0;
    if (exponent==31) return fraction?384u:(negative?0u:1023u);
    constexpr int64_t step=int64_t{1}<<24; // every finite half is integral here
    const int64_t magnitude=exponent?(int64_t{1024u+fraction}<<(exponent-1)):fraction;
    const int64_t scaled=(negative?-magnitude:magnitude)*510+384*step;
    if (scaled<=0) return 0;
    if (scaled>=1023*step) return 1023;
    const auto code=scaled/step, remainder=scaled%step;
    return uint16_t(code+(remainder>step/2 || (remainder==step/2 && (code&1))));
}
// For positive values below one, magnitude is in [0, 2^24); the scaled
// numerator fits uint32_t. Clamp sign/special/exponent before multiplying.
constexpr uint8_t xr_alpha_code(uint16_t half) {
    if (half&0x8000u) return 0;
    const unsigned exponent=(half>>10)&31u, fraction=half&1023u;
    if (exponent==31u) return fraction?0u:255u;
    if (exponent>=15u) return 255;
    constexpr uint32_t step=uint32_t{1}<<24;
    const uint32_t magnitude=exponent?(uint32_t{1024u+fraction}<<(exponent-1)):fraction;
    const uint32_t scaled=magnitude*255u;
    const auto code=scaled/step, remainder=scaled%step;
    return uint8_t(code+(remainder>step/2 || (remainder==step/2 && (code&1))));
}
// BGR10_XR_sRGB: (code - 384)/510 is on the sRGB curve, continued beyond 0-1
// by symmetry about zero; the texels hold linear light.
inline double xr_srgb_to_linear(double v) {
    const double a = std::fabs(v);
    return std::copysign(a <= 0.04045 ? a / 12.92 : std::pow((a + 0.055) / 1.055, 2.4), v);
}
inline double xr_linear_to_srgb(double v) {
    const double a = std::fabs(v);
    return std::copysign(a <= 0.0031308 ? a * 12.92 : 1.055 * std::pow(a, 1 / 2.4) - 0.055, v);
}
// Independent of the thread's current floating point rounding mode.
inline double xr_nearest_even(double x) {
    const double lower = std::floor(x);
    const double fraction = x - lower;
    return lower + (fraction > 0.5 || (fraction == 0.5 && (int(lower) & 1)));
}
inline uint16_t xr_nearest_half(double value) { // of a code: within -0.6 to 1.6
    const double a = std::fabs(value);
    if (a < std::ldexp(1.0, -24)) return 0;
    const int exponent = std::max(std::ilogb(a), -14);
    const auto steps = unsigned(xr_nearest_even(std::ldexp(a, 10 - exponent))); // 1024 to 2048, less for a subnormal
    return uint16_t((value < 0 ? 0x8000u : 0u) + (unsigned(exponent + 14) << 10) + steps);
}
inline uint16_t xr_srgb_half(unsigned code) {
    static const auto table = [] {
        std::array<uint16_t, 1024> out{};
        for (unsigned n = 0; n < out.size(); ++n) out[n] = xr_nearest_half(xr_srgb_to_linear((int(n) - 384) / 510.0));
        return out;
    }();
    return table[code & 1023];
}
inline uint16_t xr_srgb_code(uint16_t half) {
    const double value = xr_half_value(half);
    if (std::isinf(value)) return value < 0 ? 0 : 1023;
    return uint16_t(xr_nearest_even(std::clamp(xr_linear_to_srgb(value) * 510 + 384, 0.0, 1023.0)));
}
// Build only on first XR readback. A full phone surface needs over
// fourteen million conversions per frame; avoid ldexp in the pixel loop.
struct XRCodeTables {
    std::array<uint16_t, 65536> color;
    std::array<uint8_t, 65536> alpha;
    explicit XRCodeTables(bool srgb) {
        for (unsigned i = 0; i < color.size(); ++i) {
            color[i] = srgb ? xr_srgb_code(uint16_t(i)) : xr_rgb_code(uint16_t(i));
            alpha[i] = xr_alpha_code(uint16_t(i));
        }
    }
};
inline void xr_unpack(const uint8_t* words, uint8_t* texels, size_t width, const uint8_t* alpha, bool srgb = false) {
    for (size_t x = 0; x < width; ++x) {
        uint32_t word;
        std::memcpy(&word, words + 4*x, 4);
        if (srgb) {
            const uint16_t linear[4] = {xr_srgb_half(word >> 20), xr_srgb_half(word >> 10), xr_srgb_half(word), alpha ? xr_half<true>(alpha[x]) : uint16_t(0x3c00)};
            std::memcpy(texels + 8*x, linear, 8);
            continue;
        }
        const uint16_t rgba[4] = {xr_half<false>(word >> 20), xr_half<false>(word >> 10),
                                  xr_half<false>(word), alpha ? xr_half<true>(alpha[x]) : uint16_t(0x3c00)};
        std::memcpy(texels + 8*x, rgba, 8);
    }
}
inline const XRCodeTables& xr_codes(bool srgb) {
    if (srgb) {
        static const XRCodeTables curved(true);
        return curved;
    }
    static const XRCodeTables plain(false);
    return plain;
}
inline void xr_pack(const uint8_t* texels, uint8_t* words, size_t width, uint8_t* alpha, bool srgb = false) {
    const auto& codes = xr_codes(srgb);
    for (size_t x = 0; x < width; ++x) {
        uint16_t rgba[4];
        std::memcpy(rgba, texels + 8*x, 8);
        const uint32_t word = codes.color[rgba[2]] | codes.color[rgba[1]] << 10 | codes.color[rgba[0]] << 20;
        std::memcpy(words + 4*x, &word, 4);
        if (alpha) alpha[x] = codes.alpha[rgba[3]];
    }
}

// 'l10r' <-> R10G10B10A2. The exchange is its own inverse.
inline void swap_bgr10a2(const uint8_t* src, uint8_t* dst, size_t width) {
    for (size_t x = 0; x < width; ++x) {
        uint32_t p;
        std::memcpy(&p, src + 4*x, 4);
        p = (p & 0xc00ffc00u) | ((p & 1023u) << 20) | ((p >> 20) & 1023u);
        std::memcpy(dst + 4*x, &p, 4);
    }
}

// 'w30r' uses B:G:R at bits 0:10:20. 'w40a' and 'w40m' use the
// high ten bits of each little-endian B,G,R,A word, INCLUDING the
// XR bias on alpha. Only RGB follows the extended sRGB curve.
inline void wide_unpack(uint32_t f, const uint8_t* src, uint8_t* dst, size_t width, const uint8_t* alpha) {
    if (f == metal_bgr10a2) return swap_bgr10a2(src, dst, width);
    const bool curve = metal_xr_srgb(f);
    if (!metal_xr_64(f)) return xr_unpack(src, dst, width, alpha, curve);
    const auto color = [curve](unsigned word) {
        return curve ? xr_srgb_half(word >> 6) : xr_half<false>(word >> 6);
    };
    for (size_t x = 0; x < width; ++x) {
        uint16_t p[4];
        std::memcpy(p, src + 8*x, 8);
        const uint16_t rgba[] = {color(p[2]), color(p[1]), color(p[0]), xr_half<false>(p[3] >> 6)};
        std::memcpy(dst + 8*x, rgba, 8);
    }
}
inline void wide_pack(uint32_t f, const uint8_t* src, uint8_t* dst, size_t width, uint8_t* alpha) {
    if (f == metal_bgr10a2) return swap_bgr10a2(src, dst, width);
    const bool curve = metal_xr_srgb(f);
    if (!metal_xr_64(f)) return xr_pack(src, dst, width, alpha, curve);
    const auto& rgb = xr_codes(curve).color;
    const auto& linear = xr_codes(false).color;
    for (size_t x = 0; x < width; ++x) {
        uint16_t p[4];
        std::memcpy(p, src + 8*x, 8);
        const uint16_t bgra[] = {uint16_t(rgb[p[2]] << 6), uint16_t(rgb[p[1]] << 6),
                                 uint16_t(rgb[p[0]] << 6), uint16_t(linear[p[3]] << 6)};
        std::memcpy(dst + 8*x, bgra, 8);
    }
}

// Quantize before the FP16 clear. Rounding to half first can cross a
// code boundary, and subsequent sampling must see the clamped value.
inline std::array<float,4> xr_clear(uint32_t f, const float* rgba) {
    std::array<float,4> out{};
    for (unsigned i = 0; i < 4; ++i) {
        double v = std::isnan(rgba[i]) ? 0.0 : rgba[i];
        if (i == 3 && !metal_xr_64(f)) {
            out[i] = metal_xr_dual(f) ? float(xr_nearest_even(std::clamp(v, 0., 1.) * 255) / 255) : 1.f;
            continue;
        }
        const bool curve = i < 3 && metal_xr_srgb(f);
        if (curve) v = xr_linear_to_srgb(v);
        const auto code = unsigned(xr_nearest_even(std::clamp(v * 510 + 384, 0., 1023.)));
        out[i] = float(xr_half_value(curve ? xr_srgb_half(code) : xr_rgb_half(code)));
    }
    return out;
}
} // namespace ipa
