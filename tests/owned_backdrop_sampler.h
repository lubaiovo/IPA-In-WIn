// Owned scalar window model shared only by offline experiment executables.
#pragma once
#include "d3d12_backdrop_kernel.h"
#include "d3d12_backdrop_region.h"
#include <array>
#include <cstdio>
#include <cstring>
#include <limits>
#include <vector>

namespace owned_backdrop_sampler {
using ipa::backdrop_region::gaussian_taps;
using ipa::backdrop_region::Regions;
using ipa::backdrop_region::plan;
struct Kernel { float taps[4][4]{}; };
inline Kernel taps(float sigma,UINT factor) {Kernel k; gaussian_taps(sigma,factor,k.taps);return k;}
inline void require(bool c,const char* why) {if (!c) throw std::runtime_error(why);}
struct Image {
    LONG w,h;
    std::vector<double> v;
    Image(LONG width,LONG height,double fill):w(width),h(height),v(std::size_t(width)*height,fill){}
    double at(LONG x,LONG y) const {return v[std::size_t(y)*w+x];}
    double& at(LONG x,LONG y) {return v[std::size_t(y)*w+x];}
};
struct Linear { LONG lo,hi; double weight; };
inline Linear linear_indices(double coord,LONG dim) {
    const auto t=std::clamp(coord,0.5,double(dim)-0.5)-0.5;
    const auto i=LONG(std::floor(t));
    return {i,(std::min)(i+1,dim-1),t-i};
}
inline double linear(const Image& in,double x,double y) {
    const auto a=linear_indices(x,in.w),b=linear_indices(y,in.h);
    const auto g=[&](LONG row){return std::lerp(in.at(a.lo,row),in.at(a.hi,row),a.weight);};
    return std::lerp(g(b.lo),g(b.hi),b.weight);
}
inline double average_block(const Image& src,LONG x,LONG y,LONG f) {
    double sum=0;
    for (LONG dy=0;dy<f;++dy) for (LONG dx=0;dx<f;++dx)
        sum+=src.at((std::min)(x*f+dx,src.w-1),(std::min)(y*f+dy,src.h-1));
    return sum/(f*f);
}
inline void blur(const Image& src,Image& out,D3D12_RECT area,Kernel k,bool horiz) {
    for (LONG y=area.top;y<area.bottom;++y) for (LONG x=area.left;x<area.right;++x) {
        double accum=0;
        for (const auto& t:k.taps) for (int i=0;i<4;i+=2) {
            const double a=horiz?t[i]:0.,b=horiz?0.:t[i];
            accum+=double(t[i+1])*(linear(src,x+0.5-a,y+0.5-b)+linear(src,x+0.5+a,y+0.5+b));
        }
        out.at(x,y)=accum;
    }
}
struct Passes { D3D12_RECT source,reduce,horizontal,vertical; };
inline Passes common(Regions roi) {return {roi.source,roi.reduced,roi.reduced,roi.reduced};}
inline std::vector<double> visible_passes(const Image& current,Passes roi,D3D12_RECT panel,Kernel kx,Kernel ky,LONG factor,double hist,bool patterned=false) {
    Image copied(current.w,current.h,hist);
    const auto seed=[&](Image& a,unsigned phase){
        if (patterned) for (LONG y=0;y<a.h;++y) for (LONG x=0;x<a.w;++x)
            a.at(x,y)=std::fmod(hist+double((x*13+y*17+37*phase)%61)/64.,1.);
    };
    seed(copied,1);
    for (LONG y=roi.source.top;y<roi.source.bottom;++y) for (LONG x=roi.source.left;x<roi.source.right;++x)
        copied.at(x,y)=current.at(x,y);
    const LONG sw=(current.w+factor-1)/factor,sh=(current.h+factor-1)/factor;
    Image reduced(sw,sh,hist+0.035),horiz(sw,sh,hist+0.11);
    seed(reduced,2);seed(horiz,3);
    if (factor>1) for (LONG y=roi.reduce.top;y<roi.reduce.bottom;++y) for (LONG x=roi.reduce.left;x<roi.reduce.right;++x)
        reduced.at(x,y)=average_block(copied,x,y,factor);
    blur(factor>1?reduced:copied,horiz,roi.horizontal,kx,true);
    blur(horiz,reduced,roi.vertical,ky,false);
    std::vector<double> output;
    for (LONG y=panel.top;y<panel.bottom;++y) for (LONG x=panel.left;x<panel.right;++x)
        output.push_back(linear(reduced,(x+0.5)/factor,(y+0.5)/factor));
    return output;
}
inline std::vector<double> visible(const Image& current,Regions roi,D3D12_RECT panel,Kernel kx,Kernel ky,LONG factor,double hist) {
    return visible_passes(current,common(roi),panel,kx,ky,factor,hist);
}
inline LONG support(Kernel k) {
    float last=0;
    for (const auto& t:k.taps) for (int i=0;i<4;i+=2)
        if (t[i+1]>0) last=(std::max)(last,t[i]);
    return LONG(std::ceil(last));
}
inline Regions closure_candidate(Regions old,LONG w,LONG h,D3D12_RECT panel,LONG factor,Kernel kx,Kernel ky) {
    const LONG sw=(w+factor-1)/factor,sh=(h+factor-1)/factor;
    // Include both neighbors at the terminal sampling coordinates, then the
    // maximum weighted tap radius plus one conservative reduced texel per side.
    const auto bounds=[&](LONG lo,LONG hi,LONG dim,LONG radius){
        const auto a=linear_indices((lo+0.5)/factor,dim),b=linear_indices((hi-0.5)/factor,dim);
        return std::array{(std::max)(0L,a.lo-radius-1),(std::min)(dim,b.hi+radius+2)};
    };
    const auto x=bounds(panel.left,panel.right,sw,support(kx));
    const auto y=bounds(panel.top,panel.bottom,sh,support(ky));
    const D3D12_RECT d{(std::min)(old.reduced.left,x[0]),(std::min)(old.reduced.top,y[0]),
                      (std::max)(old.reduced.right,x[1]),(std::max)(old.reduced.bottom,y[1])};
    return {{d.left*factor,d.top*factor,(std::min)(w,d.right*factor),(std::min)(h,d.bottom*factor)},d};
}
inline double max_diff(const std::vector<double>& a,const std::vector<double>& b) {
    require(a.size()==b.size()&&!a.empty(),"incompatible results");
    double d=0;
    for (std::size_t i=0;i<a.size();++i) {
        require(std::isfinite(a[i])&&std::isfinite(b[i]),"nonfinite sample");
        d=(std::max)(d,std::abs(a[i]-b[i]));
    }
    return d;
}
inline LONG area(D3D12_RECT r) {return (r.right-r.left)*(r.bottom-r.top);}

inline bool bits_equal(const std::vector<double>& a,const std::vector<double>& b) {
    return a.size()==b.size() && !std::memcmp(a.data(),b.data(),a.size()*sizeof(a[0]));
}
struct Span { LONG lo,hi; };
inline Span trace_axis(LONG lo,LONG hi,LONG dim,LONG factor,Kernel kernel) {
    Span used{dim,0};
    auto use=[&](Linear a){
        used.lo=(std::min)(used.lo,a.lo);used.hi=(std::max)(used.hi,a.lo+1);
        if (a.weight>0.) used.hi=(std::max)(used.hi,a.hi+1);
    };
    auto tap_inputs=[&](LONG pixel) {
        for (const auto& t:kernel.taps) for (unsigned j:{0,2}) if (t[j+1]>0) {
            use(linear_indices(pixel+0.5-double(t[j]),dim));
            use(linear_indices(pixel+0.5+double(t[j]),dim));
        }
    };
    for (LONG x=lo;x<hi;++x) {
        const auto pos=linear_indices((x+0.5)/factor,dim);
        tap_inputs(pos.lo);
        if (pos.weight>0.) tap_inputs(pos.hi);
    }
    return used;
}
inline bool traced_reads_inside(Regions r,D3D12_RECT panel,LONG w,LONG h,LONG f,Kernel kx,Kernel ky) {
    const auto x=trace_axis(panel.left,panel.right,(w+f-1)/f,f,kx);
    const auto y=trace_axis(panel.top,panel.bottom,(h+f-1)/f,f,ky);
    return x.lo>=r.reduced.left && x.hi<=r.reduced.right && y.lo>=r.reduced.top && y.hi<=r.reduced.bottom &&
           (std::min)(x.lo*f,panel.left)>=r.source.left && (std::min)(y.lo*f,panel.top)>=r.source.top &&
           (std::max)((std::min)(w,x.hi*f),panel.right)<=r.source.right &&
           (std::max)((std::min)(h,y.hi*f),panel.bottom)<=r.source.bottom;
}
inline double work(Regions r,LONG f) {
    return area(r.source)+double(area(r.reduced))*(32+(f>1?(f/2)*(f/2):0));
}
inline unsigned unorm8_model(double a) {
    return unsigned(std::lround(255*std::clamp(a,0.,1.)));
}
inline void impulse_golden() {
    constexpr D3D12_RECT panel{32,32,33,33};
    const Regions full{{0,0,64,64},{0,0,64,64}};
    const auto kx=taps(1.f,1),ky=taps(0.f,1);
    const auto cropped=plan(64,64,panel,1.f,0.f,1);
    const auto checked=closure_candidate(cropped,64,64,panel,1,kx,ky);
    Image a(64,64,0),b=a;
    b.at(38,32)=1;
    const auto ax=visible(a,full,panel,kx,ky,1,0);
    const auto bx=visible(b,full,panel,kx,ky,1,0);
    const auto old_a=visible(a,cropped,panel,kx,ky,1,0);
    const auto old_b=visible(b,cropped,panel,kx,ky,1,0);
    require(cropped.source.left==27 && cropped.source.right==38 && bx[0]>1e-10 &&
            bits_equal(ax,old_a) && bits_equal(old_a,old_b) &&
            bits_equal(bx,visible(b,checked,panel,kx,ky,1,0.625)) &&
            !traced_reads_inside(cropped,panel,64,64,1,kx,ky) && traced_reads_inside(checked,panel,64,64,1,kx,ky),
            "independent positive support impulse golden failed");
    std::printf("backdrop-support-cpu: impulse_x=38 impulse_weight=%.12g legacy_interval_right=38\n",bx[0]);
}

} // namespace owned_backdrop_sampler
