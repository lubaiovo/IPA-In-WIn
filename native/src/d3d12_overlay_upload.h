#pragma once
#include "d3d12_overlay_contract.h"
#include <span>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <utility>

namespace ipa::overlay_upload {
// For premultiplied source-over only (0,0,0,0) is guaranteed to leave
// the destination untouched. Work in blocks at either edge and stop
// checking an axis once its bounds are known. The common dense case
// needs just the corners, not another full pass through the image.
inline D3D12_RECT bitmap_bounds(std::span<const std::uint8_t> rgba,UINT width,UINT height) {
    overlay_contract::preflight_rgba_bitmap(width,height,rgba.size());
    if (rgba.empty()) return {};
    constexpr LONG block = 16;
    static constexpr uint8_t zeros[4*block]{};
    const LONG w = LONG(width), h = LONG(height);
    D3D12_RECT bounds{w,h,0,0};
    auto scan = [&](LONG y) {
        const auto* row = rgba.data() + size_t(y)*w*4;
        for (LONG x=0; x<w; x+=block) {
            const LONG end = (std::min)(x+block,w);
            if (std::memcmp(row+4*x,zeros,4*(end-x))) {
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
            if (std::memcmp(row+4*x,zeros,4*block)) { bounds.left=x; break; }
        for (LONG x=w; x>bounds.right; x-=block)
            if (std::memcmp(row+4*(x-block),zeros,4*block)) { bounds.right=x; break; }
    }
    // Leave one texel for linear filtering at each edge.
    return {(std::max)(0L,bounds.left-1),(std::max)(0L,bounds.top-1),
            (std::min)(w,bounds.right+1),(std::min)(h,bounds.bottom+1)};
}

// This overlay copies one RGBA8 subresource at base offset zero. Last-row
// padding is not required in the allocation; check the final active byte.
inline std::size_t preflight_rgba_footprint(const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& layout,
                                            UINT rows,UINT64 active_row,UINT64 bytes,UINT width,UINT height) {
    const auto& f=layout.Footprint;
    const auto row=UINT64(width)*4;
    if (!width || !height || width>overlay_contract::max_bitmap_dimension || height>overlay_contract::max_bitmap_dimension ||
        layout.Offset || f.Format!=DXGI_FORMAT_R8G8B8A8_UNORM || f.Width!=width || f.Height!=height ||
        f.Depth!=1 || rows!=height || active_row!=row || f.RowPitch<row ||
        f.RowPitch%D3D12_TEXTURE_DATA_PITCH_ALIGNMENT || !bytes || bytes==UINT64_MAX ||
        bytes>(std::numeric_limits<std::size_t>::max)())
        throw std::invalid_argument("invalid UIKit upload footprint");
    const auto required=UINT64(height-1)*f.RowPitch+row;
    if (bytes<required) throw std::invalid_argument("invalid UIKit upload footprint");
    return static_cast<std::size_t>(required);
}

// Dirty bounds describe CPU bytes to fill and the texture area to copy.
class Plan {
    Plan(D3D12_RECT region,bool complete) noexcept : dirty(region),whole(complete) {}
    friend Plan plan_bitmap(LONG width,LONG height,D3D12_RECT old,D3D12_RECT next,bool replacement);
public:
    const D3D12_RECT dirty;
    const bool whole;
};

inline Plan plan_bitmap(LONG width,LONG height,D3D12_RECT old,D3D12_RECT next,bool replacement) {
    const auto fits=[&](D3D12_RECT r) {
        return r.left>=0 && r.top>=0 && r.right>r.left && r.bottom>r.top &&
               r.right<=width && r.bottom<=height;
    };
    if (!fits(next)) throw std::invalid_argument("UIKit overlay bitmap region");
    D3D12_RECT dirty{0,0,width,height};
    if (!replacement && fits(old)) {
        dirty={(std::min)(old.left,next.left),(std::min)(old.top,next.top),
               (std::max)(old.right,next.right),(std::max)(old.bottom,next.bottom)};
    }
    return {dirty,!dirty.left && !dirty.top && dirty.right==width && dirty.bottom==height};
}

inline void copy_rows(std::uint8_t* dst,std::size_t pitch,const std::uint8_t* src,std::size_t row,Plan plan) {
    const auto r=plan.dirty;
    const auto offset=std::size_t(r.left)*4,length=std::size_t(r.right-r.left)*4;
    for (LONG y=r.top;y<r.bottom;++y)
        std::memcpy(dst+std::size_t(y)*pitch+offset,src+std::size_t(y)*row+offset,length);
}

inline D3D12_RANGE written_range(std::size_t pitch,Plan plan) {
    const auto r=plan.dirty;
    return {std::size_t(r.top)*pitch+std::size_t(r.left)*4,
            std::size_t(r.bottom-1)*pitch+std::size_t(r.right)*4};
}

// The CPU flush and the copy arguments are derived from the same validated plan.
class BitmapCommand {
    Plan plan_;
    D3D12_BOX box_;
public:
    explicit BitmapCommand(Plan plan) noexcept
        : plan_(plan),box_{UINT(plan.dirty.left),UINT(plan.dirty.top),0,
                           UINT(plan.dirty.right),UINT(plan.dirty.bottom),1} {}
    UINT dst_x() const noexcept { return box_.left; }
    UINT dst_y() const noexcept { return box_.top; }
    UINT dst_z() const noexcept { return box_.front; }
    bool whole() const noexcept { return plan_.whole; }
    const D3D12_BOX* source_box() const & noexcept { return whole()?nullptr:&box_; }
    const D3D12_BOX* source_box() const && = delete;
    D3D12_RANGE cpu_written(std::size_t pitch) const { return written_range(pitch,plan_); }
};

// Prepare is responsible for mapping, filling and recording with local
// candidate resources. Its failure must not publish texture/coverage state.
template<class Prepare,class Publish>
void publish_bitmap_when_ready(Plan plan,Prepare&& prepare,Publish&& publish) {
    auto ready=std::forward<Prepare>(prepare)(plan);
    std::forward<Publish>(publish)(ready);
}
} // namespace ipa::overlay_upload
