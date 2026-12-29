#pragma once

// Owned ordinary RGBA overlays. Production input, descriptor/coverage
// rules and CPU upload helpers; software storage and source-over oracle.
// No D3D objects, GPU commands, window, screen or guest code.
#include "d3d12_surface.h"
#include "d3d12_overlay_upload.h"
#include "d3d12_overlay_blend.h"
#include "overlay_bitmap_scissor.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <stdexcept>
#include <vector>

namespace owned_overlay_motion {
namespace up=ipa::overlay_upload;
namespace sc=ipa::overlay_scissor;
namespace oc=ipa::overlay_contract;
namespace bl=ipa::overlay_blend;
using Byte=std::uint8_t;
using Bytes=std::vector<Byte>;
using Pixel=std::array<Byte,4>;
using Canvas=std::vector<Pixel>;
using Rect=D3D12_RECT;
constexpr LONG width=128,height=64;

struct Art {
    LONG w,h;
    Rect ink,coverage;
    unsigned palette;
};
enum ArtID { A0,A1,A2,B0,B1,C0,C1,E48,E80 };
constexpr Art arts[]{
    {48,24,{ 2, 3,11,11},{ 0, 2,17,12},0},
    {48,24,{28,12,37,20},{15,11,48,21},0},
    {48,24,{ 8, 5,26,17},{ 0, 4,33,18},0},
    {48,24,{16, 7,36,17},{15, 6,48,18},1},
    {48,24,{ 5, 2,20,12},{ 0, 1,33,13},1},
    {80,31,{52, 7,65,17},{47, 6,80,18},2},
    {80,31,{ 5,14,22,27},{ 0,13,33,28},2},
    {48,24,{},{},0},{80,31,{},{},0}
};
struct Placement { ArtID art; LONG x,y; };
struct Counts {
    unsigned full=0,partial=0,hits=0,empty=0;
    bool operator==(const Counts&) const=default;
};
enum class Relation { Any, Same, Different };
struct Frame {
    const char* name;
    std::vector<Placement> paint;
    Counts expected;
    Relation previous;
};
inline const Frame frames[]{
    {"seed",          {{A0,20,10},{B0,5,9}},              {2,0,0,0},Relation::Any},
    {"move-viewport", {{A0,25,14},{B0,5,9}},              {0,0,2,0},Relation::Different},
    {"move-ink",      {{A1, 0, 8},{B0,5,9}},              {0,1,1,0},Relation::Different},
    {"reverse-stack", {{B0, 5, 9},{A1,0,8}},              {0,2,0,0},Relation::Different},
    {"become-empty",  {{B0, 5, 9},{E48,0,8}},             {0,0,1,1},Relation::Different},
    {"reappear",      {{B0, 5, 9},{A2,0,8}},              {0,1,1,0},Relation::Different},
    {"stable",        {{B0, 5, 9},{A2,0,8}},              {0,0,2,0},Relation::Same},
    {"remove",        {{B0, 5, 9}},                       {0,0,1,0},Relation::Different},
    {"add-third",     {{B0, 5, 9},{A0,20,10},{C0,24,12}}, {2,0,1,0},Relation::Different},
    {"wide-move",     {{B0, 5, 9},{A0,20,10},{C1,24,11}}, {0,1,2,0},Relation::Different},
    {"reverse-mixed", {{C1,24,11},{B0,5,9},{A0,20,10}},   {2,1,0,0},Relation::Different},
    {"all-empty",     {{E80,24,11},{E48,5,9}},            {0,0,0,2},Relation::Different},
    {"restore-two",   {{C0,24,12},{B1,7,10}},             {0,2,0,0},Relation::Different},
    {"swap-disjoint", {{B1, 7,10},{C0,24,12}},            {2,0,0,0},Relation::Same},
};

inline void need(bool condition,const char* msg) { if (!condition) throw std::runtime_error(msg); }
inline bool equal(Rect a,Rect b) { return a.left==b.left && a.top==b.top && a.right==b.right && a.bottom==b.bottom; }
inline bool inside(Rect a,LONG x,LONG y) {return x>=a.left && x<a.right && y>=a.top && y<a.bottom;}
inline bool empty(Rect a) { return a.bottom==0; }
inline Rect join(Rect a,Rect b) {
    if (empty(a)) return b;
    return {(std::min)(a.left,b.left),(std::min)(a.top,b.top),(std::max)(a.right,b.right),(std::max)(a.bottom,b.bottom)};
}
inline Rect whole(const Art& a){ return {0,0,a.w,a.h}; }

inline Pixel paint(const Art& a,LONG x,LONG y) {
    if (!inside(a.ink,x,y)) return {};
    // Straightforward valid premultiplied colours, all genuinely translucent.
    unsigned p=unsigned((x*3+y*5)%13),alpha=96+p*4;
    if (a.palette==0) return {Byte(alpha-6),Byte(16+p),Byte(6+p),Byte(alpha)};
    if (a.palette==1) return {Byte(6+p),Byte(18+p),Byte(alpha-4),Byte(alpha)};
    return {Byte(10+p),Byte(alpha-3),Byte(18+p),Byte(alpha)};
}
inline Bytes bitmap(const Art& a) {
    Bytes data(std::size_t(a.w)*a.h*4);
    for(LONG y=0;y<a.h;++y) for(LONG x=0;x<a.w;++x) {
        const auto p=paint(a,x,y);
        std::memcpy(data.data()+std::size_t(y*a.w+x)*4,p.data(),p.size());
    }
    return data;
}
inline Canvas background() {
    Canvas result(std::size_t(width)*height);
    for(LONG y=0;y<height;++y) for(LONG x=0;x<width;++x)
        result[y*width+x]={Byte(11+x%19),Byte(18+y%17),Byte(25+(x+y)%13),Byte(199+(x%11))};
    return result;
}

inline Pixel expected_over(Pixel src, Pixel dst) {
    Pixel out{};
    for(unsigned c=0;c<4;++c)
        out[c]=Byte((std::min)(255u,(255u*src[c]+dst[c]*(255u-src[3])+127u)/255u));
    return out;
}
inline Canvas reference(const Frame& f) {
    auto result=background();
    for(LONG y=0;y<height;++y) for(LONG x=0;x<width;++x) {
        auto& dst=result[y*width+x];
        for(auto layer:f.paint)
            dst=expected_over(paint(arts[layer.art],x-layer.x,y-layer.y),dst);
    }
    return result;
}
inline double multiplier(D3D12_BLEND factor,double alpha) {
    if (factor==D3D12_BLEND_ONE) return 1;
    if (factor==D3D12_BLEND_INV_SRC_ALPHA) return 1-alpha;
    throw std::runtime_error("unexpected bitmap blend factor");
}
inline Pixel descriptor_over(Pixel src,Pixel dst) {
    const auto state=bl::target(bl::Pass::Bitmap);
    need(state.BlendEnable && state.RenderTargetWriteMask==D3D12_COLOR_WRITE_ENABLE_ALL &&
         state.BlendOp==D3D12_BLEND_OP_ADD && state.BlendOpAlpha==D3D12_BLEND_OP_ADD,"bitmap descriptor changed");
    const auto alpha=src[3]/255.;
    for(unsigned c=0;c<4;++c) {
        const auto s=multiplier(c==3?state.SrcBlendAlpha:state.SrcBlend,alpha);
        const auto d=multiplier(c==3?state.DestBlendAlpha:state.DestBlend,alpha);
        dst[c]=Byte(std::lround(std::clamp(src[c]*s+dst[c]*d,0.,255.)));
    }
    return dst;
}
struct Metrics {
    Counts counts;
    std::size_t dirty_bytes=0,cleared=0,padding=0,compared=0;
    unsigned clipped=0,skipped=0,heap_grows=0;
    std::uint64_t hash=14695981039346656037ull;
};
struct Slot {
    Bytes staged,texture;
    Rect visible{},uploaded{},expected_uploaded{};
    LONG w=0,h=0;
    std::uint64_t revision=0;
    bool blank=false;
    std::array<bool,2> ordinary_views{};
};

inline void update(Slot& s,const ipa::WindowOverlay& plane,const Art& a,Byte guard,Counts& stats,Metrics& tally) {
    const auto now=up::bitmap_bounds(plane.rgba,plane.width,plane.height);
    need(equal(now,a.coverage),"CPU scanner disagrees with authored conservative halo");
    if (empty(now)) {
        s.visible={};
        s.revision=plane.bitmap_revision;
        s.blank=true;
        ++stats.empty;
        return; // production retains the last physically uploaded coverage through empty revisions
    }
    const bool full=s.texture.empty() || s.w!=a.w || s.h!=a.h;
    const auto expected=full?whole(a):join(s.expected_uploaded,a.coverage);
    const auto plan=up::plan_bitmap(a.w,a.h,s.uploaded,now,full);
    need(equal(expected,plan.dirty) && plan.whole==equal(expected,whole(a)),"dirty box lost old or new authored coverage");
    if(full) {
        s.w=a.w; s.h=a.h;
        ++stats.full;
    } else ++stats.partial;
    const auto row=std::size_t(a.w)*4;
    const auto pitch=(row+255)/256*256;
    const auto n=(a.h-1)*pitch+row;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    footprint.Footprint={DXGI_FORMAT_R8G8B8A8_UNORM,UINT(a.w),UINT(a.h),1,UINT(pitch)};
    need(up::preflight_rgba_footprint(footprint,UINT(a.h),row,n,UINT(a.w),UINT(a.h))==n,"legal path footprint");
    if(full) {
        s.staged.assign(n,guard);
        s.texture.assign(row*a.h,guard);
    }
    need(s.staged.size()==n && s.texture.size()==row*a.h,"physical backing changed on a partial update");
    const auto previousStage=s.staged;
    auto cpuWrite=[&](up::Plan ready) {
        up::copy_rows(s.staged.data(),pitch,plane.rgba.data(),row,ready);
        const up::BitmapCommand command(ready);
        const auto flush=command.cpu_written(pitch);
        need(flush.Begin==std::size_t(expected.top)*pitch+4*expected.left &&
             flush.End==std::size_t(expected.bottom-1)*pitch+4*expected.right,"wrong upload written range");
        const auto* box=command.source_box();
        need(!box || (box->front==0 && box->back==1),"not an ordinary 2D copy");
        const Rect from=box ? Rect{LONG(box->left),LONG(box->top),LONG(box->right),LONG(box->bottom)} : whole(a);
        need(equal(from,expected) && command.dst_x()==UINT(expected.left) && command.dst_y()==UINT(expected.top) &&
             command.dst_z()==0 && (box==nullptr)==plan.whole,"texture copy offsets disagree with dirty plan");
        for(std::size_t i=0;i<n;++i) {
            const auto y=LONG(i/pitch),x=LONG(i%pitch);
            if(inside(expected,x/4,y)) need(s.staged[i]==plane.rgba[y*row+x],"dirty CPU bytes not filled");
            else {
                need(s.staged[i]==previousStage[i],"CPU upload wrote outside dirty region");
                if(std::size_t(x)>=row) ++tally.padding;
            }
        }
        const auto count=std::size_t(from.right-from.left)*4;
        for(LONG y=from.top;y<from.bottom;++y) {
            const auto dst=row*(command.dst_y()+y-from.top)+4*std::size_t(command.dst_x());
            const auto src=pitch*y+4*std::size_t(from.left);
            for(std::size_t i=0;i<count;i+=4) if(!full && s.texture[dst+i+3] && !s.staged[src+i+3]) ++tally.cleared;
            std::memcpy(s.texture.data()+dst,s.staged.data()+src,count);
            tally.dirty_bytes+=count;
        }
        return now;
    };
    up::publish_bitmap_when_ready(plan,cpuWrite,[&](Rect published) {
        s.visible=s.uploaded=published;
        s.expected_uploaded=a.coverage; // reference never uses the production scanner
        s.blank=false;
        s.revision=plane.bitmap_revision;
    });
    // Full backing equality catches stale edges even when this frame's
    // narrowed scissor would have hidden them from the output comparison.
    need(s.texture==plane.rgba,"reused texture still holds bytes from an earlier frame");
}

inline std::uint64_t execute(Byte guard) {
    // Publication follows the bridge's normal per-slot content revisions.
    // The fixture authors those arrays directly, with no guest bridge.
    struct Packet { Bytes bytes; LONG w=0,h=0; std::uint64_t revision=0; };
    std::vector<Packet> incoming;
    std::vector<Slot> slots;
    std::uint64_t stamp=0,tick=0;
    unsigned fakeHeap=0;
    std::size_t capacity=0;
    Metrics tally;
    Canvas last;
    for(const auto& frame:frames) {
        ipa::WindowOverlay root{};
        root.revision=++tick;
        root.display_width=width;
        root.display_height=height;
        incoming.resize(frame.paint.size());
        for(std::size_t i=0;i<frame.paint.size();++i) {
            const auto where=frame.paint[i];
            const auto& a=arts[where.art];
            auto& packet=incoming[i];
            auto data=bitmap(a);
            if(packet.w!=a.w || packet.h!=a.h || data!=packet.bytes) {
                packet={std::move(data),a.w,a.h,++stamp};
            }
            ipa::WindowOverlay plane{};
            plane.x=float(where.x)/width; plane.y=float(where.y)/height;
            plane.span_x=float(a.w)/width; plane.span_y=float(a.h)/height;
            plane.width=UINT(a.w); plane.height=UINT(a.h);
            plane.bitmap_revision=packet.revision;
            plane.rgba=packet.bytes;
            root.layers.push_back(std::move(plane));
        }
        const auto picked=oc::PresentOverlayPlanes<ipa::WindowOverlay>::check(&root);
        need(picked.planes().size()==frame.paint.size(),"normal ordered planes not preserved");
        if (oc::ensure_descriptor_heap(picked.planes().size(),2u,fakeHeap,capacity,slots,
                                       [](UINT count){return count;})) ++tally.heap_grows;
        auto pixels=background();
        Counts actual;
        const Rect fullFrame{0,0,width,height};
        Rect activeScissor=fullFrame;
        for(std::size_t i=0;i<picked.planes().size();++i) {
            const auto& plane=picked.planes()[i];
            const auto& a=arts[frame.paint[i].art];
            auto& cache=slots[i];
            need(equal(activeScissor,fullFrame),"a prior layer left its scissor active");
            if(cache.revision!=plane.bitmap_revision) update(cache,plane,a,guard,actual,tally);
            else ++actual.hits;
            if(cache.blank) {++tally.skipped; continue;}
            const sc::Viewport viewport{plane.x*width,plane.y*height,plane.span_x*width,plane.span_y*height};
            const auto& b=cache.visible;
            need(!plane.texture && !plane.masked && !plane.backdrop &&
                 viewport.width==float(a.w) && viewport.height==float(a.h) &&
                 viewport.x==frame.paint[i].x && viewport.y==frame.paint[i].y,"not a normal integer bitmap placement");
            const auto decision=sc::choose(viewport,plane.width,plane.height,plane.crop,
                                           {b.left,b.top,b.right,b.bottom},width,height);
            if(decision.action==sc::Action::Skip) {++tally.skipped; continue;}
            if(decision.action==sc::Action::Clip) {
                const auto r=decision.rect;
                activeScissor={r.left,r.top,r.right,r.bottom};
                ++tally.clipped;
            }
            const auto x0=LONG(viewport.x),y0=LONG(viewport.y);
            const Rect view{x0,y0,x0+a.w,y0+a.h};
            for(LONG y=0;y<height;++y) for(LONG x=0;x<width;++x) {
                if(!inside(view,x,y) || !inside(activeScissor,x,y)) continue;
                Pixel src{};
                const auto at=std::size_t((y-y0)*a.w+x-x0)*4;
                std::memcpy(src.data(),cache.texture.data()+at,src.size());
                pixels[y*width+x]=descriptor_over(src,pixels[y*width+x]);
            }
            if(decision.action==sc::Action::Clip) activeScissor=fullFrame;
        }
        const auto gold=reference(frame);
        if (pixels!=gold) {
            for(std::size_t i=0;i<pixels.size();++i) if(pixels[i]!=gold[i]) {
                std::fprintf(stderr,"ordinary overlay frame %s first wrong pixel %zu,%zu\n",
                             frame.name,i%width,i/width);
                break;
            }
            need(false,"composition differs from independent source-over oracle");
        }
        need(actual==frame.expected,"unexpected full/dirty/reused/skipped scheduling in ordinary sequence");
        if(frame.previous==Relation::Same) need(pixels==last,"stable or disjoint frame changed");
        if(frame.previous==Relation::Different) need(pixels!=last,"changed frame had no visible effect");
        last=pixels;
        for (const auto& p:pixels) for(Byte b:p) tally.hash=(tally.hash^b)*1099511628211ull;
        tally.compared+=pixels.size();
        tally.counts.full+=actual.full; tally.counts.partial+=actual.partial;
        tally.counts.hits+=actual.hits; tally.counts.empty+=actual.empty;
        std::printf("owned-overlay-motion-step: %s full=%u union=%u reused=%u empty=%u\n",
                    frame.name,actual.full,actual.partial,actual.hits,actual.empty);
    }
    need(tally.counts==Counts{8,8,11,3} && tally.clipped==27 && tally.skipped==3 && tally.heap_grows==2 &&
         tally.compared==14*128u*64 && tally.cleared>0 && tally.padding>0,"incomplete overlay-motion evidence");
    std::printf("owned-overlay-motion: frames=%zu pixels=%zu full=%u union=%u reused=%u empty=%u "
                "clips=%u skipped=%u heap_grows=%u cleared_texels=%zu written_bytes=%zu padding_checks=%zu hash=%016llx device=0\n",
                std::size(frames),tally.compared,tally.counts.full,tally.counts.partial,tally.counts.hits,tally.counts.empty,
                tally.clipped,tally.skipped,tally.heap_grows,tally.cleared,tally.dirty_bytes,tally.padding,
                static_cast<unsigned long long>(tally.hash));
    return tally.hash;
}

inline void run() {
    const auto a=execute(0xd3);
    const auto b=execute(0x5e);
    need(a==b,"different untouched padding changed active output");
}
} // namespace owned_overlay_motion
