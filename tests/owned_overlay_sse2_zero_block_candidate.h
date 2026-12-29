#pragma once
// Standalone CPU candidate derived from production bitmap_bounds. Never linked into the renderer.
#include "d3d12_overlay_upload.h"
#if !defined(_M_X64) || defined(_M_ARM64EC)
#error This opt-in benchmark requires native Windows x64 SSE2.
#endif
#include <emmintrin.h>

namespace owned_overlay_sse2 {
inline bool nonzero64(const std::uint8_t* p) noexcept {
    const auto a=_mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
    const auto b=_mm_loadu_si128(reinterpret_cast<const __m128i*>(p+16));
    const auto c=_mm_loadu_si128(reinterpret_cast<const __m128i*>(p+32));
    const auto d=_mm_loadu_si128(reinterpret_cast<const __m128i*>(p+48));
    const auto any=_mm_or_si128(_mm_or_si128(a,b),_mm_or_si128(c,d));
    return _mm_movemask_epi8(_mm_cmpeq_epi8(any,_mm_setzero_si128()))!=0xffff;
}
inline D3D12_RECT blockwise(std::span<const std::uint8_t> rgba,UINT width,UINT height) {
    ipa::overlay_contract::preflight_rgba_bitmap(width,height,rgba.size());
    if (rgba.empty()) return {};
    constexpr LONG block = 16;
    static constexpr uint8_t zeros[4*block]{};
    const LONG w = LONG(width), h = LONG(height);
    D3D12_RECT bounds{w,h,0,0};
    auto scan = [&](LONG y) {
        const auto* row = rgba.data() + size_t(y)*w*4;
        for (LONG x=0; x<w; x+=block) {
            const LONG end = (std::min)(x+block,w);
            if (end-x==block ? nonzero64(row+4*x) : std::memcmp(row+4*x,zeros,4*(end-x))!=0) {
                bounds.left = (std::min)(bounds.left,x);
                bounds.right = (std::max)(bounds.right,end);
                bounds.top = (std::min)(bounds.top,y);
                bounds.bottom = (std::max)(bounds.bottom,y+1);
                break;
            }
        }
    };
    for (LONG y=0; y<h && !bounds.bottom; ++y) scan(y);
    if (!bounds.bottom) return {};
    for (LONG y=h-1; y>=bounds.bottom; --y) scan(y);
    for (LONG y=bounds.top; y<bounds.bottom && (bounds.left || bounds.right<w); ++y) {
        const auto* row = rgba.data() + size_t(y)*w*4;
        for (LONG x=0; x<bounds.left; x+=block)
            if (nonzero64(row+4*x)) { bounds.left=x; break; }
        for (LONG x=w; x>bounds.right; x-=block)
            if (nonzero64(row+4*(x-block))) { bounds.right=x; break; }
    }
    // Leave one texel for linear filtering at each edge.
    return {(std::max)(0L,bounds.left-1),(std::max)(0L,bounds.top-1),
            (std::min)(w,bounds.right+1),(std::min)(h,bounds.bottom+1)};
}

} // namespace owned_overlay_sse2
