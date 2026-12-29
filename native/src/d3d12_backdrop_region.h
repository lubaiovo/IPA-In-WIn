#pragma once
#include "d3d12_overlay_contract.h"
#include <algorithm>
#include <cmath>

namespace ipa::backdrop_region {
struct Regions {
    D3D12_RECT source;
    D3D12_RECT reduced;
};

// The input panel is already clipped to the surface. The halo will then be
// clipped to that same surface, so any halo >= the extent covers the axis.
// Saturate before narrowing. A finite display-space sigma can scale to +inf.
inline Regions plan(UINT width,UINT height,D3D12_RECT panel,float sigma_x,float sigma_y,UINT factor) {
    if (!width || !height || width>overlay_contract::max_bitmap_dimension ||
        height>overlay_contract::max_bitmap_dimension || !factor || factor>64 || (factor&(factor-1)) ||
        !(sigma_x>=0.f) || !(sigma_y>=0.f))
        throw std::invalid_argument("invalid backdrop region metrics");
    const LONG w=LONG(width),h=LONG(height),f=LONG(factor);
    if (panel.left<0 || panel.top<0 || panel.right<=panel.left || panel.bottom<=panel.top ||
        panel.right>w || panel.bottom>h)
        throw std::invalid_argument("invalid backdrop panel bounds");

    const auto halo=[&](float sigma,LONG extent) {
        if (sigma>=float(extent)) return extent;
        return (std::min)(extent,LONG(std::ceil(3.f*sigma))+2*f);
    };
    const LONG hx=halo(sigma_x,w),hy=halo(sigma_y,h);
    const auto lower=[&](LONG value,LONG radius){return (std::max)(0L,value-radius)/f*f;};
    const auto upper=[&](LONG value,LONG radius,LONG extent){return (std::min)(extent,(value+radius+f-1)/f*f);};
    const D3D12_RECT copy{lower(panel.left,hx),lower(panel.top,hy),
                          upper(panel.right,hx,w),upper(panel.bottom,hy,h)};
    const D3D12_RECT area{copy.left/f,copy.top/f,(copy.right+f-1)/f,(copy.bottom+f-1)/f};
    return {copy,area};
}
} // namespace ipa::backdrop_region
