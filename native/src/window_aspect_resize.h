#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

namespace ipa::window_aspect {
enum class Edge { Left=1,Right,Top,TopLeft,TopRight,Bottom,BottomLeft,BottomRight };
inline constexpr bool edge_code_valid(std::uint64_t raw) noexcept {
    return raw>=static_cast<unsigned>(Edge::Left) && raw<=static_cast<unsigned>(Edge::BottomRight);
}
struct Rect {
    std::int32_t left,top,right,bottom;
    bool operator==(const Rect&) const=default;
};
struct Metrics {
    Rect frame;
    std::int32_t client_w,client_h,bar,min_w,min_h;
    double aspect;
};

// Adjust the proposal while preserving the same Win32 anchors. All
// arithmetic that can be wider than a signed screen coordinate is widened
// first; report failure without partly changing the caller's proposal.
inline bool adjust(Edge edge,Metrics frame,Rect& proposal) noexcept {
    const double aspect=frame.aspect;
    if (!edge_code_valid(static_cast<std::uint64_t>(edge)) || !(aspect>0.) || !std::isfinite(aspect) ||
        frame.client_w<0 || frame.client_h<0 || frame.bar<0)
        return false;
    using Wide=std::int64_t;
    const Wide bw=Wide(frame.frame.right)-frame.frame.left-frame.client_w;
    const Wide bh=Wide(frame.frame.bottom)-frame.frame.top-frame.client_h+frame.bar;
    const double wanted_w=double(Wide(proposal.right)-proposal.left-bw);
    const double wanted_h=double(Wide(proposal.bottom)-proposal.top-bh);
    const bool left=edge==Edge::Left || edge==Edge::TopLeft || edge==Edge::BottomLeft;
    const bool top=edge==Edge::Top || edge==Edge::TopLeft || edge==Edge::TopRight;
    double h=wanted_h;
    if (edge==Edge::Left || edge==Edge::Right) h=wanted_w/aspect;
    else if (edge!=Edge::Top && edge!=Edge::Bottom)
        h=(aspect*wanted_w+wanted_h)/(aspect*aspect+1);
    // A negative infinite intermediate can still be corrected by the old minimum clamp.
    h=(std::max)({h,1.,double(Wide(frame.min_h)-bh),double(Wide(frame.min_w)-bw)/aspect});
    const double w=h*aspect;
    constexpr auto maximum=(std::numeric_limits<std::int32_t>::max)();
    constexpr auto minimum=(std::numeric_limits<std::int32_t>::min)();
    constexpr auto rounding_limit=double(maximum)+0.5;
    if (!std::isfinite(h)||!std::isfinite(w)||h>=rounding_limit||w>=rounding_limit) return false;
    const Wide total_w=(std::max)(Wide(1),Wide(std::llround(w)))+bw;
    const Wide total_h=Wide(std::llround(h))+bh;
    if (total_w<1||total_h<1||total_w>maximum||total_h>maximum) return false;
    const Wide x=left ? Wide(proposal.right)-total_w : Wide(proposal.left)+total_w;
    const Wide y=top ? Wide(proposal.bottom)-total_h : Wide(proposal.top)+total_h;
    if (x<minimum||y<minimum||x>maximum||y>maximum) return false;
    Rect adjusted=proposal;
    if (left) adjusted.left=std::int32_t(x); else adjusted.right=std::int32_t(x);
    if (top) adjusted.top=std::int32_t(y); else adjusted.bottom=std::int32_t(y);
    proposal=adjusted;
    return true;
}
} // namespace ipa::window_aspect
