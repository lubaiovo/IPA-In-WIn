#include "backdrop_panel_geometry.h"
#include "d3d12_backdrop_region.h"
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <span>
#include <stdexcept>

namespace {
namespace panel = ipa::backdrop_panel;
using U = std::uint32_t;
void require(bool yes,const char* message) { if (!yes) throw std::runtime_error(message); }

// Called only on the finite small-coordinate grid: all old integer casts are defined.
std::optional<panel::Rect> old_shape(U w,U h,float x,float y,float sx,float sy) {
    const panel::Rect r{std::int32_t(std::fmax(0.f,std::floor(x*w))),
                        std::int32_t(std::fmax(0.f,std::floor(y*h))),
                        std::int32_t(std::fmin(float(w),std::ceil((x+sx)*w))),
                        std::int32_t(std::fmin(float(h),std::ceil((y+sy)*h)))};
    if (r.left>=r.right || r.top>=r.bottom) return std::nullopt;
    return r;
}
std::array<unsigned,3> compare_grid() {
    unsigned n=0,nonempty=0,borders=0;
    constexpr float origins[]{-1.25f,-.75f,-.125f,0,.125f,.5f,.875f,1.f,1.25f};
    constexpr float spans[]{0x1p-12f,.125f,.25f,.625f,1.f,2.f};
    for(U w : {1u,7u,23u,128u,16384u}) for(U h : {1u,5u,19u,64u,16383u})
        for(float x : origins) for(float y : origins) for(float sx : spans) for(float sy : spans) {
            const auto got=panel::clip(w,h,x,y,sx,sy);
            require(got==old_shape(w,h,x,y,sx,sy),"old float rounding or clipped emptiness changed");
            if (got) {
                ++nonempty;
                require(got->left>=0 && got->top>=0 && got->right<=int(w) && got->bottom<=int(h),"bounded output");
                borders += got->left==0 || got->top==0 || got->right==int(w) || got->bottom==int(h);
            }
            ++n;
        }
    require(n==72900 && nonempty>10000 && nonempty<n && borders>0,"coverage");
    return {n,nonempty,borders};
}
unsigned goldens() {
    struct Case { U w,h; float x,y,sx,sy; panel::Rect expected; };
    const Case examples[]{
        {16,12,.09375f,.125f,.3125f,.375f,{1,1,7,6}},
        {16,12,-.25f,.25f,.5f,.5f,{0,3,4,9}},
        {16,12,.75f,.25f,.5f,.5f,{12,3,16,9}},
        {16,12,.25f,-.25f,.5f,.5f,{4,0,12,3}},
        {16,12,.25f,.75f,.5f,.5f,{4,9,12,12}},
        {16,12,-.25f,-.25f,.28125f,.3125f,{0,0,1,1}},
        {37,23,.125f,.25f,.25f,.25f,{4,5,14,12}},
        {10,10,.7f,.2f,.1f,.1f,{7,2,8,3}},
        {64,32,-0x1p-6f,127.f/128,0x1p-6f+0x1p-29f,1.f/64,{0,31,1,32}},
        {64,64,.5f,.25f,std::nextafter(.25f,1.f),.25f,{32,16,48,32}},
        {64,64,std::nextafter(.5f,1.f),.25f,0x1p-26f,.25f,{32,16,33,32}},
        {2147483647u,1,0,0,1,1,{0,0,2147483647,1}} // integer bound is exact even when float(width) rounds up
    };
    for(const auto& g : examples) require(panel::clip(g.w,g.h,g.x,g.y,g.sx,g.sy)==g.expected,"independent pixel golden");
    return unsigned(std::size(examples));
}

std::array<unsigned,2> absent() {
    struct Case { U w,h; float x,y,sx,sy; };
    constexpr float huge=(std::numeric_limits<float>::max)();
    constexpr float inf=std::numeric_limits<float>::infinity(), nan=std::numeric_limits<float>::quiet_NaN();
    const Case outside[] {
        {64,32,-0x1p-6f,127.f/128,0x1p-6f,1.f/64}, {16,12,1,.25f,.5f,.5f},
        {16,12,.25f,-.5f,.5f,.5f}, {16,12,.25f,1,.5f,.5f},
        {16384,32,8000000.f,.25f,1,.5f}, {16384,32,-8000000.f,.25f,1,.5f},
        {16,16384,.25f,8000000.f,.5f,1}, {16,16384,.25f,-8000000.f,.5f,1},
        {64,64,.5f,.25f,0x1p-26f,.25f}
    };
    const Case invalid[] {
        {0,12,.25f,.25f,.5f,.5f}, {16,0,.25f,.25f,.5f,.5f}, {2147483648u,1,0,0,1,1},
        {16,12,.25f,.25f,0,.5f}, {16,12,.25f,.25f,.5f,-.5f},
        {16,12,nan,.25f,.5f,.5f}, {16,12,.25f,inf,.5f,.5f},
        {16,12,.25f,.25f,inf,.5f}, {16,12,.25f,.25f,.5f,nan},
        {16,12,.25f,.25f,huge,.5f}, {16,12,.25f,.25f,.5f,huge},
        {16,12,huge,.25f,.5f,.5f}, {16,12,.25f,-huge,.5f,.5f},
        {1,1,huge,0,huge,1} // independent finite scaled values, nonfinite far edge
    };
    unsigned followed=0;
    for (const auto& list : {std::span<const Case>(outside),std::span<const Case>(invalid)})
        for (const auto& c : list)
            if (panel::clip(c.w,c.h,c.x,c.y,c.sx,c.sy)) ++followed;
    require(!followed,"invalid, clipped-empty or unsupported projection reached a modeled planner");
    return {unsigned(std::size(outside)),unsigned(std::size(invalid))};
}
void handoff() {
    const auto g=panel::clip(16,12,.09375f,.125f,.3125f,.375f);
    require(g.has_value(),"first panel was absent");
    const auto r=ipa::backdrop_region::plan(16,12,{g->left,g->top,g->right,g->bottom},0,0,1);
    require(r.source.left==0 && r.source.top==0 && r.source.right==9 && r.source.bottom==8 &&
            r.reduced.left==0 && r.reduced.top==0 && r.reduced.right==9 && r.reduced.bottom==8,
            "accepted panel1 to existing halo");
    const auto edge=panel::clip(64,48,.9375f,.875f,.25f,.25f);
    require(edge.has_value() && *edge==panel::Rect{60,42,64,48},"second clipped panel");
    const auto e=ipa::backdrop_region::plan(64,48,{edge->left,edge->top,edge->right,edge->bottom},0,0,2);
    require(e.source.left==56 && e.source.top==38 && e.source.right==64 && e.source.bottom==48 &&
            e.reduced.left==28 && e.reduced.top==19 && e.reduced.right==32 && e.reduced.bottom==24,
            "accepted panel2 to existing halo and reduction");
}
} // namespace

int main() {
    try {
        const auto [n,nonempty,borders]=compare_grid();
        const auto exact=goldens();
        const auto [outside,invalid]=absent();
        handoff();
        std::printf("backdrop-panel-cpu: exact_legacy=%u nonempty=%u border=%u anchors=%u outside=%u invalid=%u halo_handoffs=2\n",
            n,nonempty,borders,exact,outside,invalid);
        std::puts("backdrop-panel-cpu: generated CPU coordinates only; no undefined legacy casts, devices, draws or windows");
    } catch(const std::exception& e) {
        std::fprintf(stderr,"backdrop-panel-cpu: %s\n",e.what()); return 1;
    }
}
