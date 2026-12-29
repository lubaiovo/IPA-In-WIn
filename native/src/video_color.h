#pragma once
#include "media_decoder.h"
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <type_traits>
#if defined(_M_X64) && !defined(_M_ARM64EC)
#include <intrin.h>
#include <smmintrin.h>
#endif

namespace ipa::video_color {
struct Colr {
    int matrix=0;
    bool full_range=false;
};

inline std::optional<Colr> read_colr(std::span<const uint8_t> body) {
    if (body.size()<10 || body[0]!='n' || body[1]!='c' || body[2]!='l') return {};
    const bool nclx=body[3]=='x';
    if (!nclx && body[3]!='c') return {};
    // QuickTime nclc carries the same matrix field but no full-range bit.
    // Keep the existing limited-range default when range is not declared.
    return Colr{int(unsigned(body[8])*256+body[9]),nclx && body.size()>=11 && (body[10]&0x80)!=0};
}

inline uint8_t clamp8(int v) { return uint8_t(v < 0 ? 0 : v > 255 ? 255 : v); }

#if defined(_M_X64) && !defined(_M_ARM64EC)
// Four CbCr pairs for eight pixels. Keep both callers' fixed-point
// coefficients and round only once. Even with 16 fractional bits, the
// products and sums for 8-bit samples fit comfortably in signed 32 bits.
template<int Shift, bool BGRA>
inline size_t convert_pairs(const uint8_t* y, const uint8_t* uv, size_t width, uint8_t* dst,
                            int black, int ry, int rv, int gu, int gv, int bu) {
    static const bool sse41 = [] {
        int info[4];
        __cpuid(info, 1);
        return (info[2] & (1 << 19)) != 0;
    }();
    if (!sse41) return 0;
    const auto mul = [](__m128i v, int k) { return _mm_mullo_epi32(v, _mm_set1_epi32(k)); };
    const auto mask = _mm_set1_epi32(255), center = _mm_set1_epi32(128);
    const auto bias = _mm_set1_epi32((1 << (Shift - 1)) - black * ry);
    size_t x = 0;
    for (; x + 8 <= width; x += 8) {
        const auto pairs = _mm_cvtepu16_epi32(_mm_loadl_epi64(reinterpret_cast<const __m128i*>(uv + x)));
        const auto u = _mm_sub_epi32(_mm_and_si128(pairs, mask), center);
        const auto v = _mm_sub_epi32(_mm_srli_epi32(pairs, 8), center);
        const auto ys = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(y + x));
        const auto lo = _mm_add_epi32(mul(_mm_cvtepu8_epi32(ys), ry), bias);
        const auto hi = _mm_add_epi32(mul(_mm_cvtepu8_epi32(_mm_srli_si128(ys, 4)), ry), bias);
        const auto channel = [&](__m128i delta) {
            const auto a = _mm_add_epi32(lo, _mm_unpacklo_epi32(delta, delta));
            const auto b = _mm_add_epi32(hi, _mm_unpackhi_epi32(delta, delta));
            return _mm_packs_epi32(_mm_srai_epi32(a, Shift), _mm_srai_epi32(b, Shift));
        };
        const auto r = channel(mul(v, rv)), b = channel(mul(u, bu));
        const auto g = channel(_mm_add_epi32(mul(u, -gu), mul(v, -gv)));
        const auto rb = _mm_packus_epi16(BGRA ? b : r, BGRA ? r : b);
        const auto ga = _mm_packus_epi16(g, _mm_set1_epi16(255));
        const auto first = _mm_unpacklo_epi8(rb, ga), last = _mm_unpackhi_epi8(rb, ga);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + 4*x), _mm_unpacklo_epi16(first, last));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + 4*x + 16), _mm_unpackhi_epi16(first, last));
    }
    return x;
}
#endif

// Caller owns the destination span and negotiates its extent and row pitch.
// Preserve the original fixed-point SDR conversion and the original choice
// of full decoded height (not the cropped destination) for the fallback.
inline void nv12_to_bgra(const HostVideoDecoder::Frame& frame,uint32_t w,uint32_t h,uint8_t* destination,
                         uint64_t pitch,Colr color) {
    const bool full_range=color.full_range;
    const bool bt709 = color.matrix == 1 || (!color.matrix && frame.height > 576);
    const int ry = full_range ? 256 : 298, offset_y = full_range ? 0 : 16;
    const int rv = bt709 ? (full_range ? 403 : 459) : (full_range ? 359 : 409);
    const int gu = bt709 ? (full_range ? 48 : 55) : (full_range ? 88 : 100);
    const int gv = bt709 ? (full_range ? 120 : 136) : (full_range ? 183 : 208);
    const int bu = bt709 ? (full_range ? 475 : 541) : (full_range ? 454 : 516);
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t* luma = frame.y_data() + uint64_t(frame.stride) * y;
        const uint8_t* chroma = frame.uv_data() + uint64_t(frame.stride) * (y / 2);
        uint8_t* row = destination + pitch * y;
        uint32_t x = 0;
#if defined(_M_X64) && !defined(_M_ARM64EC)
        x = uint32_t(convert_pairs<8, true>(luma, chroma, w, row, offset_y, ry, rv, gu, gv, bu));
#endif
        for (; x < w; ++x) {
            const int c = (luma[x] - offset_y) * ry, u = chroma[x & ~1u] - 128, v = chroma[(x & ~1u) + 1] - 128;
            row[4 * x + 0] = clamp8((c + bu * u + 128) >> 8);
            row[4 * x + 1] = clamp8((c - gu * u - gv * v + 128) >> 8);
            row[4 * x + 2] = clamp8((c + rv * v + 128) >> 8);
            row[4 * x + 3] = 255;
        }
    }
}

// The private Metal formats of one texture over the two planes of a video
// picture. RGB8_420_2P and the like (540 to 545) hold the components as they
// are, YCBCR8_420_2P and the like (500 to 507, 520 to 527 for _sRGB) are
// converted by the texture unit.
struct PlanarFormat {
    unsigned bits, across, down; // of a component; luma samples per chroma sample
    bool converted, linear;
};
inline std::optional<PlanarFormat> planar_format(uint32_t format) {
    const bool converted = format < 540, linear = format >= 520 && converted;
    if (linear) format -= 20;
    if (!converted) {
        if (format > 545) return {};
        const unsigned kind = (format - 540) % 3;
        return PlanarFormat{format < 543 ? 8u : 10u, kind == 2 ? 1u : 2u, kind ? 1u : 2u, false, false};
    }
    switch (format) {
    case 500: case 505: return PlanarFormat{format == 500 ? 8u : 10u, 2, 2, true, linear};
    case 502: case 506: return PlanarFormat{format == 502 ? 8u : 10u, 2, 1, true, linear};
    case 503: case 507: return PlanarFormat{format == 503 ? 8u : 10u, 1, 1, true, linear};
    }
    return {};
}

// One row of them as the texture unit samples it, with the
// MTLTextureColorSpaceConversionMatrix numbers BT601Video, BT709Video,
// BT601Full, BT709Full, BT2020Video, BT2020Full = 1 to 6; for 0 the
// components as (Cr, Y, Cb). 21D61 VideoToolbox reads (Y, Cb, Cr) as .gbr.
// Ten bits are the upper ones of 16. `put` gets x and three values of `Bits` bits.
template <unsigned Bits, class Sample, class Put>
void planar_row(const Sample* luma, const Sample* chroma, size_t width, unsigned across, uint32_t matrix, Put&& put,
                uint8_t* rgba = nullptr) {
    static_assert(Bits == 8 || Bits == 10);
    constexpr int top = (1 << Bits) - 1, unit = 1 << (Bits - 8), drop = int(sizeof(Sample)) * 8 - int(Bits);
    if (!matrix) {
        for (size_t x = 0; x < width; ++x) {
            const Sample* pair = chroma + x / across * 2;
            put(x, pair[1] >> drop, luma[x] >> drop, pair[0] >> drop);
        }
        return;
    }
    static constexpr double weights[3][2] = {{0.299, 0.114}, {0.2126, 0.0722}, {0.2627, 0.0593}}; // Kr, Kb
    const auto& [kr, kb] = weights[matrix >= 5 ? 2 : matrix == 2 || matrix == 4 ? 1 : 0];
    const bool full = matrix == 3 || matrix == 4 || matrix == 6;
    const double kg = 1 - kr - kb, one = 65536 * (full ? 1.0 : double(top) / (219 * unit)), c = 65536 * (full ? 1.0 : double(top) / (224 * unit));
    const auto fixed = [](double v) { return int64_t(v + 0.5); };
    const auto held = [](int64_t v) { return int(v < 0 ? 0 : v > top ? top : v); };
    const int64_t ry = fixed(one), black = full ? 0 : 16 * unit, rv = fixed(2 * (1 - kr) * c), bu = fixed(2 * (1 - kb) * c),
                  gu = fixed(2 * (1 - kb) * kb / kg * c), gv = fixed(2 * (1 - kr) * kr / kg * c);
    size_t x = 0;
#if defined(_M_X64) && !defined(_M_ARM64EC)
    if constexpr (Bits == 8 && std::is_same_v<Sample, uint8_t>) {
        if (rgba && across == 2)
            x = convert_pairs<16, false>(luma, chroma, width, rgba, int(black), int(ry), int(rv), int(gu), int(gv), int(bu));
    }
#endif
    for (; x < width; x += across) {
        const Sample* pair = chroma + x / across * 2;
        const int64_t u = (pair[0] >> drop) - 128 * unit, v = (pair[1] >> drop) - 128 * unit;
        const int64_t r = rv * v + 32768, g = 32768 - gu * u - gv * v, b = bu * u + 32768;
        for (size_t i = x; i < x + across && i < width; ++i) {
            const int64_t y = ((luma[i] >> drop) - black) * ry;
            put(i, held((y + r) >> 16), held((y + g) >> 16), held((y + b) >> 16));
        }
    }
}
inline void planar_row_to_rgba8(const uint8_t* luma, const uint8_t* chroma, size_t width, unsigned across, uint32_t matrix, uint8_t* rgba) {
    planar_row<8>(luma, chroma, width, across, matrix, [&](size_t x, int r, int g, int b) {
        rgba[4 * x] = uint8_t(r);
        rgba[4 * x + 1] = uint8_t(g);
        rgba[4 * x + 2] = uint8_t(b);
        rgba[4 * x + 3] = 255;
    }, rgba);
}
// RGB10A2Unorm, or with `linear` RGBA16Float without the sRGB transfer function.
inline void planar_row_to_rgb10(const uint16_t* luma, const uint16_t* chroma, size_t width, unsigned across, uint32_t matrix, bool linear, uint8_t* out) {
    if (!linear) return planar_row<10>(luma, chroma, width, across, matrix, [&](size_t x, int r, int g, int b) {
        const uint32_t texel = uint32_t(r) | uint32_t(g) << 10 | uint32_t(b) << 20 | 3u << 30;
        std::memcpy(out + 4 * x, &texel, 4);
    });
    static const auto table = [] {
        std::array<uint16_t, 1024> t{};
        for (int i = 1; i < 1024; ++i) {
            const double v = i / 1023.0, l = v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4);
            int e = 0;
            const double m = std::frexp(l, &e); // l = m * 2^e, 0.5 <= m < 1
            t[i] = uint16_t(((e + 14) << 10) + int((m * 2 - 1) * 1024 + 0.5)); // 1/13230 and above: normal numbers
        }
        return t;
    }();
    planar_row<10>(luma, chroma, width, across, matrix, [&](size_t x, int r, int g, int b) {
        const uint16_t texel[4] = {table[r], table[g], table[b], 0x3c00};
        std::memcpy(out + 8 * x, texel, 8);
    });
}
} // namespace ipa::video_color
