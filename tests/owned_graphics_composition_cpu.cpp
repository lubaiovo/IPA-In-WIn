#include "d3d12_overlay_upload.h"
#include "frame_capture_rows.h"
#include "frame_scene_samples.h"
#include "overlay_bitmap_scissor.h"
#include "texture_copy_subresource.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <stdexcept>
#include <utility>
#include <vector>

namespace {
namespace tc = ipa::texture_copy;
namespace os = ipa::overlay_scissor;
namespace fs = ipa::frame_scene;
using Byte = std::uint8_t;
using Pixel = std::array<Byte,4>;
using U = std::uint32_t;
constexpr U w=64,h=32;
constexpr tc::Endpoint source_a{{4,5},{1,2,2,2},{1,1}};
constexpr tc::Endpoint source_b{{4,5},{1,2,2,2},{1,0}};
constexpr tc::Endpoint destination{{3,3},{1,1,1,1},{0,0}};
void require(bool ok,const char* what) { if (!ok) throw std::runtime_error(what); }

struct Image {
    U width,height;
    std::vector<Byte> bytes;
    Image(U width,U height) : width(width),height(height),bytes(std::size_t(width)*height*4) {}
    bool operator==(const Image&) const = default;
};
Pixel pixel(const Image& image,U x,U y) {
    const auto n=(std::size_t(y)*image.width+x)*4;
    return {image.bytes[n],image.bytes[n+1],image.bytes[n+2],image.bytes[n+3]};
}
void put(Image& image,U x,U y, Pixel value) {
    const auto n=(std::size_t(y)*image.width+x)*4;
    std::copy(value.begin(),value.end(),image.bytes.begin()+n);
}
Pixel base_pixel(U x,U y,bool variant) {
    Pixel p{Byte(16+(x*3+y)%97),Byte(32+(x+y*5)%71),Byte(64+(x*7+y*3)%109),255};
    if (variant && x==24 && y==12) p[0]+=7; // sampled by the post-overlay scene lattice
    if (variant && x==23 && y==12) p[1]+=3; // outside that lattice, still real in packed bytes
    return p;
}
std::vector<Image> bank(U width,U height,U levels,U slices,bool source) {
    std::vector<Image> images;
    for (U j=0;j<slices;++j) for (U k=0;k<levels;++k) {
        const auto index=images.size();
        auto& tile=images.emplace_back(width>>k,height>>k);
        for(U y=0;y<tile.height;++y) for(U x=0;x<tile.width;++x) {
            if (source && (index==14 || index==10)) put(tile,x,y,base_pixel(x,y,index==10));
            else if (source) put(tile,x,y,{Byte(0xd0+index),Byte((17*x+y)%200),Byte((index*37)%128),165});
            else put(tile,x,y,{Byte(0x80+index),Byte(x),Byte(y),91});
        }
    }
    return images;
}

struct Layer {
    Image rgba;
    os::Rect content;
};
Layer layer(U dot_x) {
    Image rgba(37,5);
    put(rgba,dot_x,2,{80,32,0,128});
    const auto b=ipa::overlay_upload::bitmap_bounds(rgba.bytes,rgba.width,rgba.height);
    return {std::move(rgba),{b.left,b.top,b.right,b.bottom}};
}
Pixel source_over(Pixel src,Pixel dst) {
    for (unsigned i=0;i<4;++i)
        dst[i]=Byte((std::min)(255u,unsigned(src[i])+(unsigned(dst[i])*(255u-src[3])+127)/255u));
    return dst;
}
// Only the selection/bounds logic is actual shared code. This pixel loop models native 1:1 render.
os::Action raster(Image& target,const Layer& layer,int dx,int dy) {
    const float identity[]{0,0,1,1};
    const auto decision=os::choose({float(dx),float(dy),float(layer.rgba.width),float(layer.rgba.height)},
        layer.rgba.width,layer.rgba.height,identity,layer.content,target.width,target.height);
    if (decision.action==os::Action::Skip) return decision.action;
    for (int y=0;y<int(target.height);++y) for (int x=0;x<int(target.width);++x) {
        const int bx=x-dx, by=y-dy;
        if (bx<0 || by<0 || bx>=int(layer.rgba.width) || by>=int(layer.rgba.height)) continue;
        const auto b=decision.rect;
        if (decision.action==os::Action::Clip && (x<b.left || x>=b.right || y<b.top || y>=b.bottom)) continue;
        put(target,U(x),U(y),source_over(pixel(layer.rgba,U(bx),U(by)),pixel(target,U(x),U(y))));
    }
    return decision.action;
}
Image expected(bool variant,int drawn_x) {
    // The two visible color constants are calculated independently from source-over.
    const Pixel at16{116,76,45,255},at20{122,78,59,255};
    Image frame(w,h);
    for(U y=0;y<h;++y) for(U x=0;x<w;++x) put(frame,x,y,base_pixel(x,y,variant));
    if (drawn_x>=0) put(frame,U(drawn_x),8,drawn_x==16?at16:at20);
    return frame;
}

enum class Mode { Full, Retained, Compact };
struct Staging { std::vector<Byte> bytes; std::size_t pitch; };
Staging stage_bytes(const Image& image,Mode mode) {
    const bool full=mode==Mode::Full;
    const U width=full?w:32,height=full?h:16;
    const U x0=full?0:16,y0=full?0:8;
    const std::size_t pitch=mode==Mode::Compact?256:512, row=width*4;
    const std::size_t end=full?16128:mode==Mode::Retained?7808:3968;
    require((height-1)*pitch+row==end,"owned exact last active byte");
    Staging stage{std::vector<Byte>(end,0xa7),pitch};
    for(U y=0;y<height;++y) for(U x=0;x<width;++x) {
        const auto rgba=pixel(image,x+x0,y+y0);
        std::copy(rgba.begin(),rgba.end(),stage.bytes.begin()+y*pitch+x*4);
    }
    for(U y=0;y<height-1;++y) for(std::size_t x=row;x<pitch;++x)
        require(stage.bytes[y*pitch+x]==0xa7,"row padding not written");
    return stage;
}

struct Work {
    std::vector<Image> images;
    std::vector<fs::Rgb8> history;
    std::vector<Byte> packed;
    unsigned accepted=0,copies=0,bitmaps=0,captures=0,samples=0,empty_overlays=0;
    bool operator==(const Work&) const = default;
};
struct Step { bool accepted; std::optional<double> delta; };
Step attempt(Work& work,const std::vector<Image>& sources, const tc::Endpoint& from,const tc::Endpoint& to,
    const Layer& paint,int dx,Mode mode,bool do_sample,bool variant,int drawn_x) {
    const auto picked=tc::resolve_pair(from,to);
    if (!picked) return {}; // zero modeled copy/raster/publish work on either invalid endpoint
    require(picked->source == tc::Selection{2,variant?2u:3u,variant?10u:14u} &&
            picked->destination == tc::Selection{1,1,4},"only intended physical source/destination tiles");
    const auto& source=sources.at(picked->source.index);
    auto& dst=work.images.at(picked->destination.index);
    require(source.width==w && source.height==h && dst.width==w && dst.height==h,"same selected mip extent");
    dst.bytes=source.bytes; // disjoint generated CPU arrays, not Metal or D3D12
    ++work.copies;
    auto frame=dst;
    if (raster(frame,paint,dx,6)==os::Action::Skip) ++work.empty_overlays;
    else ++work.bitmaps;
    const auto reference=expected(variant,drawn_x);
    require(frame==reference,"isolated reference expected exact whole image bytes");
    const auto stage=stage_bytes(frame,mode);
    const bool full=mode==Mode::Full;
    if (full) {
        const auto pack=ipa::PackedCaptureRows::checked(w,h,4,stage.pitch,stage.bytes.size());
        work.packed.resize(pack.packed_bytes());
        pack.copy_to(work.packed.data(),stage.bytes.data());
        require(work.packed.size()==8192 && work.packed==reference.bytes,"exact packed capture model");
        ++work.captures;
    }
    std::optional<double> delta;
    if (do_sample) {
        const auto region=fs::center(w,h);
        const auto plan=fs::layout(region,full,stage.pitch,4,stage.bytes.size(),0);
        require(plan && plan->count==32 && plan->columns==8 && plan->rows==4,"actual center lattice size");
        const std::size_t first=full?4160:0, end=full?11968:mode==Mode::Retained?7808:3968;
        const std::size_t last=full?10416:mode==Mode::Retained?6256:3184;
        require(plan->first==first && plan->read_end==end && plan->first+12*plan->pitch+28*plan->stride==last,
                "layout mode offsets: reuse full pitch at zero for scene-only");
        fs::reserve_history(work.history,*plan);
        delta=fs::collect(*plan,stage.bytes.data(),work.history,fs::rgb8);
        for(U y=8,j=0;y<24;y+=4) for(U x=16;x<48;x+=4,++j) {
            const auto p=pixel(reference,x,y);
            require(work.history[j]==fs::Rgb8{p[0],p[1],p[2]},"all 32 production scene keys match independent frame");
        }
        ++work.samples;
    }
    ++work.accepted;
    return {true,delta};
}

void run() {
    const auto src=bank(256,128,4,5,true);
    const auto original_src=src;
    const auto original=bank(128,64,3,3,false);
    Work work{original};
    const auto visible=layer(20), outside=layer(4);
    require(visible.content==os::Rect{15,1,33,4} && outside.content==os::Rect{0,1,17,4},
            "production halo in boxed synthetic layers");
    const auto a=attempt(work,src,source_a,destination,visible,-4,Mode::Full,true,false,16);
    require(a.accepted && !a.delta && work.packed==expected(false,16).bytes,"F0 baseline full capture");
    const auto checkpoint=work;
    auto wrong_source=source_a; wrong_source.relative.level=2; // still in physical resource, outside only the current view
    auto wrong_dst=destination; wrong_dst.relative.slice=1;
    require(!attempt(work,src,wrong_source,destination,visible,0,Mode::Retained,true,false,-1).accepted &&
            !attempt(work,src,source_a,wrong_dst,visible,0,Mode::Retained,true,false,-1).accepted &&
            work==checkpoint,"reject preserves accepted data and all modeled counters");
    const auto b=attempt(work,src,source_a,destination,visible,0,Mode::Retained,true,false,20);
    require(b.accepted && b.delta==2.0/32 && work.packed==checkpoint.packed,"F1 only two overlay cells change, no full capture");
    const auto c=attempt(work,src,source_b,destination,visible,0,Mode::Compact,true,true,20);
    require(c.accepted && c.delta==1.0/32 && work.images[4]!=checkpoint.images[4],"F2 one sampled base cell changes");
    const auto pre_unsampled=work.history;
    const auto d=attempt(work,src,source_a,destination,outside,-17,Mode::Full,false,false,-1);
    require(d.accepted && !d.delta && work.packed==expected(false,-1).bytes && work.history==pre_unsampled,
            "F3 capture-only publishes bytes without changing scene history");
    const auto e=attempt(work,src,source_a,destination,outside,-17,Mode::Retained,true,false,-1);
    require(e.accepted && e.delta==2.0/32,"F4 removed overlay and restored sampled base cell relative to last actual sample");
    const auto f=attempt(work,src,source_a,destination,outside,-17,Mode::Compact,true,false,-1);
    require(f.accepted && f.delta==0.0,"F5 footprint switch with identical pixels");
    for (U j=0;j<work.images.size();++j) if(j!=4) require(work.images[j]==original[j],"adjacent destination unchanged");
    require(src==original_src && work.images[4]==checkpoint.images[4],"source immutable and restored tile exact");
    require(work.accepted==6 && work.copies==6 && work.bitmaps==3 && work.empty_overlays==3 &&
            work.captures==2 && work.samples==5,"model published exactly expected number of frames");
}
} // namespace

int main() {
    try {
        run();
        std::puts("owned-graphics-composition-cpu: accepted=6 rejected=2 sampled=5 captures=2 bitmap_models=3 empty=3 source_indices=14,10 dest_index=4");
        std::puts("owned-graphics-composition-cpu: lattice=32 deltas=baseline,2/32,1/32,unsampled,2/32,0 packed_bytes=8192 each; generated CPU path only");
    } catch (const std::exception& e) {
        std::fprintf(stderr,"owned-graphics-composition-cpu: %s\n",e.what()); return 1;
    }
}
