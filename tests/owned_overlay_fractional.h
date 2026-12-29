#pragma once
#include "d3d12_surface.h"
#include "d3d12_overlay_blend.h"
#include "d3d12_overlay_contract.h"
#include "d3d12_overlay_upload.h"
#include "overlay_bitmap_scissor.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>

namespace owned_overlay_fractional {
namespace oc=ipa::overlay_contract;
namespace sc=ipa::overlay_scissor;
namespace bl=ipa::overlay_blend;

using Pixel=std::array<std::uint8_t,4>;
using Image=std::array<Pixel,16>;
using Color=std::array<double,4>;
constexpr int W=16,H=8;
using Canvas=std::array<Pixel,W*H>;
constexpr Pixel clear{0,0,0,0};
constexpr Image warm{
    clear,clear,clear,clear,
    clear,Pixel{118,32,9,160},Pixel{96,44,7,124},Pixel{32,10,6,64},
    clear,Pixel{29,12,41,82},Pixel{130,68,22,200},Pixel{68,6,20,110},
    clear,clear,clear,clear
};
constexpr Image cool{
    Pixel{11,40,49,75},Pixel{28,74,91,115},clear,clear,
    Pixel{5,19,23,38},Pixel{22,107,81,144},Pixel{48,165,109,204},clear,
    clear,Pixel{8,66,71,93},Pixel{16,56,120,158},Pixel{3,28,62,80},
    clear,clear,Pixel{20,47,80,103},Pixel{24,51,61,72}
};
constexpr Pixel ground(int x,int y) {
    return {std::uint8_t(12+2*x),std::uint8_t(17+y),std::uint8_t(11+x+y),
            std::uint8_t(108+2*x+y)};
}
void require(bool ok,const char* message) {
    if (!ok) throw std::runtime_error(message);
}

struct Setup {
    const Image* texels;
    sc::Viewport view;
    float crop[4];
    sc::Action expected;
};
constexpr std::array setups{
    Setup{&warm,{-1.25f,-.25f,8.f,4.f},{.25f,0,.5f,1},sc::Action::Full},
    Setup{&cool,{12.25f,4.25f,8.f,4.f},{0,.25f,1,.5f},sc::Action::Full},
    Setup{&cool,{2.75f,1.25f,8.f,8.f},{0,.25f,1,.5f},sc::Action::Full},
    Setup{&warm,{12.25f,4.25f,8.f,4.f},{.25f,0,.5f,1},sc::Action::Full},
    Setup{&warm,{2.f,2.f,4.f,4.f},{0,0,1,1},sc::Action::Clip}
};
struct Frame { const char* label; int first,second=-1; };
constexpr std::array frames{
    Frame{"left-top",0},Frame{"right-bottom",1},Frame{"overlap",0,2},
    Frame{"overlap-reversed",2,0},Frame{"moved",3,2},Frame{"native-then-fractional",4,2}
};

ipa::WindowOverlay layer(const Setup& a,unsigned revision) {
    ipa::WindowOverlay out{};
    out.width=out.height=4;
    out.bitmap_revision=revision;
    out.x=a.view.x/W; out.y=a.view.y/H;
    out.span_x=a.view.width/W; out.span_y=a.view.height/H;
    std::memcpy(out.crop,a.crop,sizeof out.crop);
    for (const auto& p:*a.texels) {
        require(p[0]<=p[3] && p[1]<=p[3] && p[2]<=p[3],"premultiplied fixture");
        out.rgba.insert(out.rgba.end(),p.begin(),p.end());
    }
    return out;
}

enum class Contrast { None, Point, Rebase, IgnoreCrop, DoubleAlpha, KeepPreviousScissor };
struct Shape {
    sc::Viewport viewport;
    sc::Rect bounds;
    oc::BackdropConstants constants;
    sc::Action action;
};
Shape prepare(const ipa::WindowOverlay& input,const Setup& expected) {
    Shape out{};
    out.viewport={input.x*W,input.y*H,input.span_x*W,input.span_y*H};
    const auto bits=ipa::overlay_upload::bitmap_bounds(input.rgba,input.width,input.height);
    std::memcpy(out.constants.crop,input.crop,sizeof input.crop);
    const auto decision=sc::choose(out.viewport,input.width,input.height,out.constants.crop,
                                  {bits.left,bits.top,bits.right,bits.bottom},W,H);
    require(decision.action==expected.expected && decision.action!=sc::Action::Skip,"production scissor policy");
    out.action=decision.action;
    out.bounds=out.action==sc::Action::Clip ? decision.rect : sc::Rect{0,0,W,H};
    if (out.action==sc::Action::Clip)
        require(out.bounds==sc::Rect{2,2,6,6},"native exact bounds");
    return out;
}
double blend_factor(D3D12_BLEND value,double alpha) {
    if (value==D3D12_BLEND_ONE) return 1;
    if (value==D3D12_BLEND_INV_SRC_ALPHA) return 1-alpha;
    throw std::runtime_error("unexpected blend factor");
}
Color fetch(const ipa::WindowOverlay& input,int x,int y) {
    const auto i=std::size_t(4*(std::clamp(y,0,3)*4+std::clamp(x,0,3)));
    Color p{};
    for (int c=0;c<4;++c) p[c]=input.rgba[i+c]/255.;
    return p;
}
Color shader_model(const ipa::WindowOverlay& input,float u,float v,Contrast contrast) {
    if (contrast==Contrast::Point) return fetch(input,int(std::floor(u*4)),int(std::floor(v*4)));
    const double sx=u*4.-.5,sy=v*4.-.5;
    const int x=int(std::floor(sx)),y=int(std::floor(sy));
    const auto a=fetch(input,x,y),b=fetch(input,x+1,y),c=fetch(input,x,y+1),d=fetch(input,x+1,y+1);
    const auto dx=sx-x,dy=sy-y;
    Color result{};
    for (int k=0;k<4;++k)
        result[k]=(a[k]+dx*(b[k]-a[k]))*(1-dy)+(c[k]+dx*(d[k]-c[k]))*dy;
    if (contrast==Contrast::DoubleAlpha)
        for (int k=0;k<3;++k) result[k]*=result[3];
    return result;
}

Canvas render(Frame frame,Contrast contrast) {
    const oc::RootLayout layout;
    const auto root=layout.description();
    require(root.NumStaticSamplers==1 &&
            root.pStaticSamplers[0].Filter==D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT &&
            root.pStaticSamplers[0].AddressU==D3D12_TEXTURE_ADDRESS_MODE_CLAMP &&
            root.pStaticSamplers[0].AddressV==D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
            "production sampler contract");
    const auto blend=bl::target(bl::Pass::Bitmap);
    require(blend.BlendEnable && blend.BlendOp==D3D12_BLEND_OP_ADD &&
            blend.BlendOpAlpha==D3D12_BLEND_OP_ADD,"production ordinary blend");
    ipa::WindowOverlay overlay{};
    overlay.revision=1;
    overlay.layers.push_back(layer(setups[frame.first],1));
    if (frame.second>=0) overlay.layers.push_back(layer(setups[frame.second],2));
    const auto planes=oc::PresentOverlayPlanes<ipa::WindowOverlay>::check(&overlay).planes();

    Canvas canvas{};
    for (int y=0;y<H;++y) for (int x=0;x<W;++x) canvas[y*W+x]=ground(x,y);
    sc::Rect previous{0,0,W,H};
    for (std::size_t n=0;n<planes.size();++n) {
        const auto& in=planes[n];
        const auto shape=prepare(in,setups[n==0?frame.first:frame.second]);
        auto scissor=shape.bounds;
        if (contrast==Contrast::KeepPreviousScissor && n && shape.action==sc::Action::Full) scissor=previous;
        previous=shape.bounds;
        const auto v=shape.viewport;
        auto map=v;
        if (contrast==Contrast::Rebase) {
            const float x0=(std::max)(0.f,v.x),y0=(std::max)(0.f,v.y);
            map={x0,y0,(std::min)(float(W),v.x+v.width)-x0,(std::min)(float(H),v.y+v.height)-y0};
        }
        for (int y=scissor.top;y<scissor.bottom;++y) for (int x=scissor.left;x<scissor.right;++x) {
            const auto cx=float(x)+.5f,cy=float(y)+.5f;
            if (cx<v.x || cy<v.y || cx>=v.x+v.width || cy>=v.y+v.height) continue;
            const auto u=(cx-map.x)/map.width, w=(cy-map.y)/map.height;
            const auto& crop=shape.constants.crop;
            const auto s=shader_model(in,contrast==Contrast::IgnoreCrop?u:crop[0]+u*crop[2],
                                         contrast==Contrast::IgnoreCrop?w:crop[1]+w*crop[3],contrast);
            auto& pixel=canvas[y*W+x];
            for (int k=0;k<4;++k) if ((blend.RenderTargetWriteMask>>k)&1u) {
                const bool alpha=k==3;
                // Ideal UNORM8 CPU target; compensate only double error at exact half ties.
                const auto val=255*s[k]*blend_factor(alpha?blend.SrcBlendAlpha:blend.SrcBlend,s[3])+
                    pixel[k]*blend_factor(alpha?blend.DestBlendAlpha:blend.DestBlend,s[3]);
                require(val>=0 && val<=255,"ordinary blend code range");
                pixel[k]=std::uint8_t(std::floor(val+.5+1e-10));
            }
        }
    }
    return canvas;
}

// Independent reference: explicit lists of covered output pixels and their
// source texel-center positions, in sixteenths of a texel. No viewport,
// crop, scissor or blend descriptors are consulted by this oracle.
struct Axis {
    int first,count;
    std::array<int,8> taps;
};
struct Reference { const Image* image; Axis x,y; };
constexpr std::array refs{
    Reference{&warm,{0,7,{15,19,23,27,31,35,39}}, {0,4,{4,20,36,52}}},
    Reference{&cool,{12,4,{-6,2,10,18}},         {4,4,{10,18,26,34}}},
    Reference{&cool,{3,8,{-2,6,14,22,30,38,46,54}}, {1,7,{9,13,17,21,25,29,33}}},
    Reference{&warm,{12,4,{9,13,17,21}},         {4,4,{-4,12,28,44}}},
    Reference{&warm,{2,4,{0,16,32,48}},         {2,4,{0,16,32,48}}}
};
int weight(int texel,int center) {
    return (std::max)(0,16-std::abs(16*texel-std::clamp(center,0,48)));
}
struct Counts {
    unsigned pixels=0,changed=0,draw_samples=0,clamp_samples=0,two_axis_samples=0,visible_blends=0;
    unsigned point=0,rebase=0,crop=0,double_alpha=0,stale=0;
};
void reference_over(Canvas& canvas,int index,Counts& count) {
    const auto& input=refs[index];
    for (int j=0;j<input.y.count;++j) for (int i=0;i<input.x.count;++i) {
        const auto sx=input.x.taps[i],sy=input.y.taps[j];
        ++count.draw_samples;
        if (sx<0 || sy<0 || sx>48 || sy>48) ++count.clamp_samples;
        if (sx>0 && sx<48 && sx%16 && sy>0 && sy<48 && sy%16) ++count.two_axis_samples;
        std::array<unsigned,4> codes256{};
        for (int v=0;v<4;++v) for (int u=0;u<4;++u) {
            const auto w=unsigned(weight(u,sx)*weight(v,sy));
            for (int k=0;k<4;++k) codes256[k]+=w*(*input.image)[4*v+u][k];
        }
        if (codes256[3]>0 && codes256[3]<255*256) ++count.visible_blends;
        auto& p=canvas[(input.y.first+j)*W+input.x.first+i];
        constexpr std::uint64_t denom=255*256;
        for (int k=0;k<4;++k)
            p[k]=std::uint8_t((255ull*codes256[k]+p[k]*(denom-codes256[3])+denom/2)/denom);
    }
}
unsigned differences(const Canvas& a,const Canvas& b) {
    unsigned n=0;
    for (std::size_t i=0;i<a.size();++i) if (a[i]!=b[i]) ++n;
    return n;
}

void run() {
    Counts sum{};
    Canvas forward{},reverse{};
    std::uint64_t hash=14695981039346656037ull;
    for (std::size_t i=0;i<frames.size();++i) {
        const auto f=frames[i];
        Canvas base{};
        for (int y=0;y<H;++y) for (int x=0;x<W;++x) base[y*W+x]=ground(x,y);
        auto expected=base;
        Counts c{};
        reference_over(expected,f.first,c);
        if (f.second>=0) reference_over(expected,f.second,c);
        const auto actual=render(f,Contrast::None);
        require(actual==expected,f.label);
        c.pixels=unsigned(actual.size());
        c.changed=differences(actual,base);
        c.point=differences(actual,render(f,Contrast::Point));
        c.rebase=differences(actual,render(f,Contrast::Rebase));
        c.crop=differences(actual,render(f,Contrast::IgnoreCrop));
        c.double_alpha=differences(actual,render(f,Contrast::DoubleAlpha));
        c.stale=differences(actual,render(f,Contrast::KeepPreviousScissor));
        if (i==2) forward=actual;
        if (i==3) reverse=actual;
        require(c.changed && c.visible_blends && c.point && c.crop && c.double_alpha,"visible case discriminators");
        require(i==5 ? c.stale>0 : c.stale==0,"previous scissor should only matter in clip-then-full control");
        sum.pixels+=c.pixels; sum.changed+=c.changed; sum.draw_samples+=c.draw_samples;
        sum.clamp_samples+=c.clamp_samples; sum.two_axis_samples+=c.two_axis_samples; sum.visible_blends+=c.visible_blends;
        sum.point+=c.point; sum.rebase+=c.rebase; sum.crop+=c.crop; sum.double_alpha+=c.double_alpha; sum.stale+=c.stale;
        for (const auto& p:actual) for (auto x:p) { hash^=x; hash*=1099511628211ull; }
        std::printf("owned-overlay-fractional-case: %s pixels=%u visible=%u samples=%u clamp=%u xy=%u source_over=%u rebase_diff=%u\n",
                    f.label,c.pixels,c.changed,c.draw_samples,c.clamp_samples,c.two_axis_samples,c.visible_blends,c.rebase);
    }
    const auto order=differences(forward,reverse);
    require(order && sum.rebase && sum.clamp_samples && sum.two_axis_samples,"motion, clipping and interpolation sensitivity");
    std::printf("owned-overlay-fractional: frames=%zu pixels=%u visible=%u samples=%u clamp=%u xy=%u source_over=%u "
                "point_diff=%u rebase_diff=%u crop_diff=%u double_alpha_diff=%u stale_scissor_diff=%u order_diff=%u hash=%016llx device=0\n",
                frames.size(),sum.pixels,sum.changed,sum.draw_samples,sum.clamp_samples,sum.two_axis_samples,sum.visible_blends,
                sum.point,sum.rebase,sum.crop,sum.double_alpha,sum.stale,order,static_cast<unsigned long long>(hash));
}
} // namespace owned_overlay_fractional
