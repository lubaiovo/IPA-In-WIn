#pragma once
#include <cstddef>
#include <cstdint>

namespace ipa {
// MTLPixelFormat.h. Expand to RGBA on the GPU. Only R and RG use an
// sRGB view. 4:2:2 has two independent Y values and one Cb/Cr pair.
inline constexpr uint32_t metal_r8_srgb = 11, metal_rg8_srgb = 31;
inline constexpr uint32_t metal_gbgr422 = 240, metal_bgrg422 = 241;
constexpr bool metal_422(uint32_t f) { return f == metal_gbgr422 || f == metal_bgrg422; }
constexpr bool metal_short_srgb(uint32_t f) { return f == metal_r8_srgb || f == metal_rg8_srgb; }
constexpr bool metal_compact(uint32_t f) { return metal_short_srgb(f) || metal_422(f); }
constexpr unsigned compact_bytes(uint32_t f) { return f == metal_r8_srgb ? 1 : 2; }

// MTLPixelFormatGBGR422 is Y0,Cb,Y1,Cr. BGRG422 is Cb,Y0,Cr,Y1.
// Sampling yields (Cr,Y,Cb,1) without an implicit YUV conversion.
// Both directions operate on whole pairs, even for a subregion.
inline void compact_unpack(uint32_t f, const uint8_t* src, uint8_t* dst, size_t width) {
    if (metal_422(f)) {
        const unsigned y = f == metal_bgrg422;
        for (; width >= 2; width -= 2, src += 4, dst += 8) {
            dst[0] = dst[4] = src[3-y];
            dst[1] = src[y];
            dst[5] = src[y+2];
            dst[2] = dst[6] = src[1-y];
            dst[3] = dst[7] = 255;
        }
    } else {
        const unsigned step = compact_bytes(f);
        for (size_t x = 0; x < width; ++x, src += step, dst += 4) {
            dst[0] = src[0];
            dst[1] = step == 2 ? src[1] : 0;
            dst[2] = 0;
            dst[3] = 255;
        }
    }
}
inline void compact_pack(uint32_t f, const uint8_t* src, uint8_t* dst, size_t width) {
    if (metal_422(f)) {
        const unsigned y = f == metal_bgrg422;
        for (; width >= 2; width -= 2, src += 8, dst += 4) {
            dst[y] = src[1];
            dst[1-y] = src[2];
            dst[y+2] = src[5];
            dst[3-y] = src[0];
        }
    } else if (f == metal_rg8_srgb) {
        for (size_t x = 0; x < width; ++x) {
            dst[2*x] = src[4*x];
            dst[2*x+1] = src[4*x+1];
        }
    } else for (size_t x = 0; x < width; ++x) dst[x] = src[4*x];
}
} // namespace ipa
