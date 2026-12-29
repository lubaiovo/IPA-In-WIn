// Test-only experiment. Do not use for production before exact and timing gates.
#pragma once
#include "d3d12_overlay_upload.h"

namespace owned_overlay_experiment {
inline D3D12_RECT vertical_zero_bands(std::span<const std::uint8_t> rgba,UINT width,UINT height) {
    using ipa::overlay_upload::bitmap_bounds;
    if (width <= 64 || width > 8192 || height < 6) return bitmap_bounds(rgba,width,height);
    ipa::overlay_contract::preflight_rgba_bitmap(width,height,rgba.size());
    if (rgba.empty()) return {};
    constexpr LONG block=16;
    static constexpr std::uint8_t zeros[4*block]{};
    static constexpr std::uint8_t zero_slab[64*1024]{};
    const LONG w=LONG(width),h=LONG(height);
    const auto row_bytes=std::size_t(w)*4;
    const LONG rows_per_band=(std::min)(16L,LONG(sizeof zero_slab/row_bytes));
    D3D12_RECT bounds{w,h,0,0};
    auto scan=[&](LONG y) {
        const auto* row=rgba.data()+std::size_t(y)*row_bytes;
        for (LONG x=0; x<w; x+=block) {
            const LONG end=(std::min)(x+block,w);
            if (std::memcmp(row+4*x,zeros,4*(end-x))) {
                bounds.left=(std::min)(bounds.left,x);
                bounds.right=(std::max)(bounds.right,end);
                bounds.top=(std::min)(bounds.top,y);
                bounds.bottom=(std::max)(bounds.bottom,y+1);
                return true;
            }
        }
        return false;
    };
    auto edge=[&]<LONG Step>(LONG y,LONG end) {
        for (LONG i=0; i<2 && y!=end; ++i,y+=Step) if (scan(y)) return;
        while (y!=end) {
            const LONG count=(std::min)((end-y)*Step,rows_per_band);
            const LONG first=Step>0 ? y : y-(count-1);
            if (count>1 && !std::memcmp(rgba.data()+std::size_t(first)*row_bytes,zero_slab,std::size_t(count)*row_bytes)) {
                y+=Step*count;
                continue;
            }
            for (LONG i=0; i<count; ++i,y+=Step) if (scan(y)) return;
        }
    };
    edge.template operator()<1>(0,h);
    if (!bounds.bottom) return {};
    edge.template operator()<-1>(h-1,bounds.bottom-1);
    for (LONG y=bounds.top; y<bounds.bottom && (bounds.left || bounds.right<w); ++y) {
        const auto* row = rgba.data() + size_t(y)*w*4;
        for (LONG x=0; x<bounds.left; x+=block)
            if (std::memcmp(row+4*x,zeros,4*block)) { bounds.left=x; break; }
        for (LONG x=w; x>bounds.right; x-=block)
            if (std::memcmp(row+4*(x-block),zeros,4*block)) { bounds.right=x; break; }
    }
    return {(std::max)(0L,bounds.left-1),(std::max)(0L,bounds.top-1),
            (std::min)(w,bounds.right+1),(std::min)(h,bounds.bottom+1)};
}
}
