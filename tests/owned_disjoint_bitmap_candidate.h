#pragma once
// Test-only byte/command-count hypothesis. Never linked into the present path.
#include "d3d12_overlay_upload.h"
#include <array>
#include <cstdint>

namespace owned_bitmap_split {
struct Choice { std::array<D3D12_RECT,2> rects; unsigned count; std::uint64_t bytes, baseline_bytes; };
inline std::uint64_t bytes(D3D12_RECT r) {
    return std::uint64_t(r.right-r.left)*(r.bottom-r.top)*4;
}
inline Choice choose(LONG width,LONG height,D3D12_RECT uploaded,D3D12_RECT next,bool replacement) {
    const auto legacy=ipa::overlay_upload::plan_bitmap(width,height,uploaded,next,replacement);
    const auto reference=bytes(legacy.dirty);
    const auto one=Choice{{legacy.dirty,{}},1,reference,reference};
    if (legacy.whole || uploaded.left<0 || uploaded.top<0 || uploaded.left>=uploaded.right ||
        uploaded.top>=uploaded.bottom || uploaded.right>width || uploaded.bottom>height) return one;
    const bool disjoint=uploaded.right<=next.left || next.right<=uploaded.left || uploaded.bottom<=next.top || next.bottom<=uploaded.top;
    if (!disjoint) return one;
    const auto split=bytes(uploaded)+bytes(next);
    if (reference-split<4096u || split*4>reference*3) return one;
    return {{uploaded,next},2,split,reference};
}
} // namespace owned_bitmap_split
