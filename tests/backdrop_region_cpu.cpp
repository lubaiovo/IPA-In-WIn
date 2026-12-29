// Owned rectangle and Gaussian parameters; no shader/device/renderer is created.
#include "d3d12_backdrop_region.h"

#include <array>
#include <cstdio>
#include <initializer_list>
#include <limits>
#include <string_view>

namespace {
using ipa::backdrop_region::Regions;
using ipa::backdrop_region::plan;
void require(bool okay,const char* why) {if (!okay) throw std::runtime_error(why);}
bool same(D3D12_RECT a,D3D12_RECT b) {return a.left==b.left&&a.top==b.top&&a.right==b.right&&a.bottom==b.bottom;}
bool inside(D3D12_RECT r,LONG w,LONG h) {
    return r.left>=0 && r.top>=0 && r.left<r.right && r.top<r.bottom && r.right<=w && r.bottom<=h;
}
Regions legacy_model(LONG w,LONG h,D3D12_RECT panel,float sx,float sy,LONG f) {
    // Only called with old-valid input. Check that even the old *intermediate*
    // integer addition is representable, without executing out-of-range casts.
    const double x=std::ceil(3.f*sx),y=std::ceil(3.f*sy);
    constexpr auto max=(std::numeric_limits<LONG>::max)();
    require(x>=0 && y>=0 && x+2*f+panel.right+f-1<=max && y+2*f+panel.bottom+f-1<=max,
            "old behavior undefined for this input, do not use comparison");
    const LONG bx=static_cast<LONG>(x)+2*f,by=static_cast<LONG>(y)+2*f;
    const D3D12_RECT source{(std::max)(0L,panel.left-bx)/f*f,(std::max)(0L,panel.top-by)/f*f,
        (std::min)(w,(panel.right+bx+f-1)/f*f),(std::min)(h,(panel.bottom+by+f-1)/f*f)};
    return {source,{source.left/f,source.top/f,(source.right+f-1)/f,(source.bottom+f-1)/f}};
}

unsigned ordinary() {
    unsigned total=0;
    for (LONG w:{1L,3L,7L,17L,63L,64L,65L,255L,1080L,16384L}) for (LONG h:{1L,3L,17L,63L,64L,65L,299L,720L,1081L,16384L}) {
        const std::array<D3D12_RECT,4> panels{{
            {0,0,w,h},{w-1,h-1,w,h},{0,0,(std::min)(w,2L),(std::min)(h,3L)},
            {w/3,h/4,(std::max)(w/3+1,2*w/3),(std::max)(h/4+1,3*h/4)},
        }};
        const std::array<float,8> s{0.f,0.33333334f,1.2f,12.125f,1023.3f,16'384.f,1.0e6f,700'000'000.f};
        for (LONG f:{1L,2L,4L,8L,16L,32L,64L}) for (auto panel:panels) for (std::size_t i=0;i<s.size();++i) {
            const auto a=legacy_model(w,h,panel,s[i],s[s.size()-i-1],f);
            const auto b=plan(UINT(w),UINT(h),panel,s[i],s[s.size()-i-1],UINT(f));
            require(same(a.source,b.source) && same(a.reduced,b.reduced),"well-defined legacy rectangle changed");
            require(inside(b.source,w,h) && inside(b.reduced,(w+f-1)/f,(h+f-1)/f),"bounded projection escaped");
            ++total;
        }
    }
    require(total==22400,"ordinary sweep count");
    return total;
}

void extremes() {
    static_assert(sizeof(LONG)==4);
    constexpr float before_add=715'827'840.f;
    constexpr float before_round=715'827'904.f;
    constexpr float before_align=715'827'776.f;
    constexpr double max=(std::numeric_limits<LONG>::max)();
    constexpr UINT f=64;
    constexpr D3D12_RECT panel{107,180,129,211};
    const auto q=[](float v){return double(std::ceil(3.f*v));};
    require(q(before_round)>max && q(before_add)<=max && q(before_add)+2*f>max,
            "failed to establish old conversion and halo addition domains");
    require(q(before_align)+2*f<=max && q(before_align)+2*f+panel.right+f-1>max,
            "failed to establish old align arithmetic domain");

    for (const float s:{before_round,before_add,before_align,
                        (std::numeric_limits<float>::max)(),std::numeric_limits<float>::infinity()}) {
        const auto out=plan(257,513,panel,s,0.f,f);
        require(same(out.source,{0,0,257,384}) && same(out.reduced,{0,0,5,6}),
                "overflowing horizontal halo failed to cover only bounded source");
    }
    const auto both=plan(16384,16384,{901,813,902,814},before_add,before_round,f);
    require(same(both.source,{0,0,16384,16384}) && same(both.reduced,{0,0,256,256}),"bounded two-axis saturation mismatch");
    const auto vertical=plan(513,257,{180,107,211,129},0.f,before_add,f);
    require(same(vertical.source,{0,0,384,257}) && same(vertical.reduced,{0,0,6,5}),"vertical symmetry of anisotropic saturation");
    constexpr D3D12_RECT sharp{100,160,200,192};
    const float pixel_a=699'050.f*1024.f,pixel_b=699'051.f*1024.f;
    require(q(pixel_a)==2'147'481'600. && q(pixel_b)==2'147'484'672. && q(pixel_a)<max && q(pixel_b)>max,
            "normalized threshold fixture no longer straddles LONG range");
    const auto a=plan(1024,480,sharp,pixel_a,0.f,f),b=plan(1024,480,sharp,pixel_b,0.f,f);
    const auto legacy=legacy_model(1024,480,sharp,pixel_a,0.f,f);
    require(same(a.source,{0,0,1024,320}) && same(a.source,b.source) && same(a.source,legacy.source) &&
            same(a.reduced,{0,0,16,5}) && same(a.reduced,b.reduced) && same(a.reduced,legacy.reduced),
            "normalization/axis threshold behavior differs");
    std::puts("backdrop-region-cpu: extreme_cases=9 former_unsafe_conversion=1 former_unsafe_add=1 former_unsafe_align=1 anisotropic_preserved=1 no_legacy_ub_executed=1");
}

void goldens() {
    const auto odd=plan(37,23,{27,5,35,12},0.f,9.f,4);
    require(same(odd.source,{16,0,37,23})&&same(odd.reduced,{4,0,10,6}),"unaligned surface edge changed");
    const auto rounding=plan(37,23,{8,7,15,13},0.33333334f,0.f,1);
    require(same(rounding.source,{5,5,18,15})&&same(rounding.reduced,{5,5,18,15}),"legacy float multiplication rounding lost");
    std::puts("backdrop-region-cpu: odd_surface_golden=1 float_rounding_golden=1");
}

void bad_input() {
    const auto check=[](UINT w,UINT h,D3D12_RECT r,float x,float y,UINT f){
        bool bad=false;
        try {(void)plan(w,h,r,x,y,f);}
        catch(const std::invalid_argument& e) {
            const std::string_view what=e.what();
            bad=what=="invalid backdrop region metrics" || what=="invalid backdrop panel bounds";
        }
        require(bad,"bad bounded plan metadata accepted");
    };
    constexpr D3D12_RECT valid{0,0,1,1};
    check(0,10,valid,0,0,1);
    check(10,16385,valid,0,0,1);
    check(10,10,valid,0,0,0);
    check(10,10,valid,0,0,3);
    check(10,10,valid,0,0,128);
    check(10,10,valid,-1.f,0,1);
    check(10,10,valid,0,std::numeric_limits<float>::quiet_NaN(),1);
    check(10,10,{-1,0,1,1},0,0,1);
    check(10,10,{1,0,1,1},0,0,1);
    check(10,10,{0,0,11,1},0,0,1);
    std::puts("backdrop-region-cpu: invalid_metadata_cases=10 device=0");
}
}
int main() {
    try {
        std::printf("backdrop-region-cpu: exact_legacy_cases=%u\n",ordinary());
        extremes();
        goldens();
        bad_input();
        return 0;
    } catch(const std::exception& e) {
        std::fprintf(stderr,"backdrop-region-cpu failure: %s\n",e.what());
        return 1;
    }
}
