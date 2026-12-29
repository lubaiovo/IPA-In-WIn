#include "d3d12_overlay_upload.h"
#include "overlay_bitmap_scissor.h"
#include <array>
#include <cstdint>
#include <cstdio>
#include <string_view>
#include <limits>
#include <stdexcept>
#include <utility>
#include <vector>

namespace {
using namespace ipa::overlay_scissor;
constexpr float identity[]{0,0,1,1};
using Pixel = std::array<std::uint8_t,4>;
void require(bool yes,const char* label) { if (!yes) throw std::runtime_error(label); }
bool contains(Rect box,int x,int y) {
    return box.left<=x && x<box.right && box.top<=y && y<box.bottom;
}
Decision clip(int x,int y,int bw,int bh,Rect content,int w,int h) {
    return choose({float(x),float(y),float(bw),float(bh)},std::uint32_t(bw),std::uint32_t(bh),
        identity,content,std::uint32_t(w),std::uint32_t(h));
}

std::array<unsigned,3> grid() {
    std::array<unsigned,3> counts{};
    for (int w : {1,3,8,16}) for (int h : {1,2,5,11})
        for (int bw : {1,4,9,17,37}) for (int bh : {1,2,5,13}) {
            const Rect candidates[]{{}, {0,0,bw,bh}, {bw/2,bh/2,bw/2+1,bh/2+1}, {bw-1,0,bw,1}};
            const int xs[]{-bw,-bw+1,-3,-1,0,1,w-1,w,w+1}, ys[]{-bh,-bh+1,-3,-1,0,1,h-1,h,h+1};
            for (Rect box : candidates) for (int dx : xs) for (int dy : ys) {
                const auto got=clip(dx,dy,bw,bh,box,w,h);
                unsigned covered=0;
                for (int y=0;y<h;++y) for (int x=0;x<w;++x) {
                    const bool expected=contains(box,x-dx,y-dy);
                    const bool selected=got.action==Action::Full || (got.action==Action::Clip && contains(got.rect,x,y));
                    require(expected==selected,"integer raster oracle disagreement");
                    covered+=expected;
                }
                const auto expected = covered==0 ? Action::Skip : covered==unsigned(w*h) ? Action::Full : Action::Clip;
                require(got.action==expected,"skip/full/clip classification");
                if (got.action==Action::Clip) {
                    const auto a=got.rect;
                    require(a.left>=0 && a.top>=0 && a.right<=w && a.bottom<=h && a.left<a.right && a.top<a.bottom,
                            "clip rectangle must be a bounded nonempty intersection");
                }
                ++counts[unsigned(got.action)];
            }
        }
    require(counts[0]+counts[1]+counts[2]==103680 && counts[0] && counts[1] && counts[2],"grid coverage");
    return counts;
}

void controls() {
    auto test=[&](Viewport v,const float (&crop)[4],Rect b) {
        return choose(v,37,5,crop,b,64,64).action;
    };
    constexpr Rect box{0,1,17,4};
    constexpr float left_crop[]{0.1f,0,0.9f,1}, height_crop[]{0,0,1,0.5f}, y_crop[]{0,0.5f,1,1};
    const float nan=std::numeric_limits<float>::quiet_NaN(), inf=std::numeric_limits<float>::infinity();
    require(test({-17.25f,2,37,5},identity,box)==Action::Full,"fractional origin uses full");
    require(test({-17,2.25f,37,5},identity,box)==Action::Full,"fractional y uses full");
    require(test({-17,2,38,5},identity,box)==Action::Full,"scaled width uses full");
    require(test({-17,2,37,4},identity,box)==Action::Full,"scaled height uses full");
    require(test({-17,2,37,5},left_crop,box)==Action::Full,"horizontal crop uses full");
    require(test({-17,2,37,5},height_crop,box)==Action::Full,"cropped height uses full");
    require(test({-17,2,37,5},y_crop,box)==Action::Full,"crop y uses full");
    require(test({nan,0,37,5},identity,box)==Action::Full,"nonfinite origin uses full");
    require(test({0,inf,37,5},identity,box)==Action::Full,"nonfinite y uses full");
    require(test({0,0,inf,5},identity,box)==Action::Full,"nonfinite span uses full");
    require(test({2147483648.0f,0,37,5},identity,box)==Action::Full,"float at 2^31 is not INT32_MAX");
    require(test({-2147483648.0f,0,37,5},identity,box)==Action::Skip,"valid signed minimum safely outside");
    require(test({-17,2,37,5},identity,{-1,1,17,4})==Action::Full,"bad cached rectangle does not discard a draw");
    require(test({-17,2,37,5},identity,{1,1,38,4})==Action::Full,"bad content extent does not discard a draw");
    const auto wide=choose({2147483520.0f,0,257,1},257,1,identity,{1,0,257,1},2147483647u,2);
    require(wide.action==Action::Clip && wide.rect==Rect{2147483521,0,2147483647,1},"wide translate before legal narrowing");
    const auto four=clip(-5,-6,10,11,{2,3,10,11},4,4);
    require(four.action==Action::Full,"intersection equal to output never needs a new scissor");
}

struct Bitmap {
    int width,height;
    std::vector<std::uint8_t> bytes;
    Rect bounds;
};
Bitmap bitmap(int w,int h,int x,int y,Pixel pixel) {
    std::vector<std::uint8_t> rgba(std::size_t(w*h)*4);
    for (unsigned b=0;b<4;++b) rgba[std::size_t(y*w+x)*4+b]=pixel[b];
    const auto bounds=ipa::overlay_upload::bitmap_bounds(rgba,unsigned(w),unsigned(h));
    return {w,h,std::move(rgba),{bounds.left,bounds.top,bounds.right,bounds.bottom}};
}
std::vector<Pixel> model(const Bitmap& b,int dx,int dy,bool use_clip,unsigned* touched=nullptr) {
    constexpr int w=64,h=64;
    const auto decision=clip(dx,dy,b.width,b.height,b.bounds,w,h);
    const Pixel dst{11,19,31,255};
    std::vector<Pixel> out(w*h,dst);
    for (int y=0;y<h;++y) for (int x=0;x<w;++x) {
        const int bx=x-dx, by=y-dy;
        if (bx<0 || by<0 || bx>=b.width || by>=b.height) continue;
        if (use_clip && (decision.action==Action::Skip ||
            (decision.action==Action::Clip && !contains(decision.rect,x,y)))) continue;
        const auto* p=b.bytes.data()+4*(by*b.width+bx);
        if (!(p[0] || p[1] || p[2] || p[3])) continue;
        auto& before=out[y*w+x];
        for (unsigned i=0;i<4;++i)
            before[i]=std::uint8_t((std::min)(255u,unsigned(p[i])+(unsigned(before[i])*(255-p[3])+127)/255));
        if (touched) ++*touched;
    }
    return out;
}
unsigned bitmaps() {
    const auto first=bitmap(37,5,4,2,{49,38,7,128});
    const auto last=bitmap(33,5,32,4,{3,0,0,0}); // positive RGB is not a no-op even at alpha zero
    require(first.bounds==Rect{0,1,17,4},"owned conservative scanner bounds");
    require(last.bounds==Rect{31,3,33,5},"last texel halo");
    const auto a=clip(-17,2,37,5,first.bounds,64,64);
    const auto b=clip(2,-4,37,5,first.bounds,64,64);
    const auto c=clip(-32,-4,33,5,last.bounds,64,64);
    require(a.action==Action::Skip && b.action==Action::Skip,"nominal viewport can still touch output while content cannot");
    require(c.action==Action::Clip && c.rect==Rect{0,0,1,1},"last native texel remains visible");
    constexpr std::array positions{
        std::array{-17,2},std::array{2,-4},std::array{-32,-4},std::array{0,0},
        std::array{-4,-2},std::array{59,61},std::array{-8,60},std::array{63,-2},std::array{64,64}};
    for (const auto* source : {&first,&last})
        for (const auto& p: positions)
            require(model(*source,p[0],p[1],true)==model(*source,p[0],p[1],false),"owned native one-to-one source-over pixels");
    unsigned touched=0;
    const auto out=model(last,-32,-4,true,&touched);
    require(touched==1 && out[0]==Pixel{14,19,31,255},"alpha-zero nonzero RGB retains first output texel");
    return 18;
}

void fake_sequence() {
    enum Event { SetClip, BitmapDraw, RestoreFull, GpuDraw };
    std::vector<Event> results;
    bool full=true;
    for (Action next : {Action::Clip,Action::Skip,Action::Full}) {
        if (next==Action::Clip) { results.push_back(SetClip); full=false; }
        if (next!=Action::Skip) results.push_back(BitmapDraw);
        if (next==Action::Clip) { results.push_back(RestoreFull); full=true; }
        require(full,"the next GPU draw must inherit full output scissor");
        results.push_back(GpuDraw);
    }
    require(results==std::vector<Event>{SetClip,BitmapDraw,RestoreFull,GpuDraw,GpuDraw,BitmapDraw,GpuDraw},
            "skip only changes one bitmap draw");
}


int verify_crop_domain() {
    constexpr unsigned w=6,h=6;
    constexpr Rect complete{0,0,4,4};
    constexpr float center_crop[]{.25f,0,.5f,.5f};
    constexpr float edge_crop[]{0,0,.25f,.5f};
    // Compare the same 1:1 placement: size/scaling cannot explain falling back
    // when a valid nonidentity crop is the only change.
    const Viewport placement{-1,1,4,4};
    const auto unclipped=choose(placement,4,4,center_crop,complete,w,h);
    const auto identity_clip=choose(placement,4,4,identity,complete,w,h);
    require(unclipped.action==Action::Full && identity_clip.action==Action::Clip &&
            identity_clip.rect==Rect{0,1,3,5},"content bounds are valid only for identity crop");

    const auto sample=[](double u,double v,bool nearest){
        static constexpr int texels[4][4]{{0,16,32,48},{64,80,96,112},
                                  {128,144,160,176},{192,208,224,240}};
        const auto at=[](int x,int y){return texels[std::clamp(y,0,3)][std::clamp(x,0,3)];};
        if(nearest) return at(int(std::floor(u*4)),int(std::floor(v*4)));
        // CPU ideal linear clamp model at exact dyadic taps, not shader execution.
        const double tx=u*4-.5,ty=v*4-.5;
        const int x0=int(std::floor(tx)),y0=int(std::floor(ty));
        const double fx=tx-x0,fy=ty-y0;
        const double low=at(x0,y0)*(1-fx)+at(x0+1,y0)*fx;
        const double high=at(x0,y0+1)*(1-fx)+at(x0+1,y0+1)*fx;
        const double r=low*(1-fy)+high*fy;
        require(r==std::floor(r),"dyadic fixture red expectation is integral");
        return int(r);
    };
    const auto visible=[&](Viewport v,const float (&crop)[4],bool nearest=false) {
        const auto action=choose(v,4,4,crop,complete,w,h);
        require(action.action==Action::Full,"a cropped draw must keep its mapping domain");
        std::vector<int> result;
        for(unsigned y=0;y<h;++y) for(unsigned x=0;x<w;++x) {
            const double dx=double(x)+.5-v.x,dy=double(y)+.5-v.y;
            if(dx<0 || dy<0 || dx>=v.width || dy>=v.height) continue;
            // Clip output samples, but never substitute intersection for the original
            // viewport that normalizes source coordinates.
            result.push_back(sample(crop[0]+crop[2]*(dx/v.width),crop[1]+crop[3]*(dy/v.height),nearest));
        }
        return result;
    };
    const auto full=visible({0,0,2,2},center_crop);
    const auto left=visible({-1,0,2,2},center_crop);
    const auto top=visible({0,-1,2,2},center_crop);
    const auto corner=visible({-1,-1,2,2},center_crop);
    const auto scaled=visible({0,0,4,2},edge_crop);
    require(full==std::vector<int>{16,32,80,96} && left==std::vector<int>{32,96} &&
            top==std::vector<int>{80,96} && corner==std::vector<int>{96},
            "edge clipping must select within the unclipped image");
    require(scaled==std::vector<int>{0,0,2,6,64,64,66,70},"scaled fixture reaches the texture edge and blends");
    // Independent wrong-contract discriminators: resize to the visible box, or point filter.
    const auto renormalized=visible({0,0,1,2},center_crop);
    const auto point=visible({0,0,4,2},edge_crop,true);
    require(renormalized==std::vector<int>{24,88} && renormalized!=left &&
            point==std::vector<int>{0,0,0,0,64,64,64,64} && point!=scaled,
            "fixture must distinguish wrong viewport rebasing and point sampling");
    std::puts("overlay-crop-domain-cpu: scissor_identity_controls=2 ideal_bilinear_cases=5 red_anchors=17 wrong_contracts=2");
    std::puts("overlay-crop-domain-cpu: generated CPU pixels and policy only; no actual shader, window or device");
    return 0;
}
} // namespace

int main(int argc,char** argv) {
    try {
        if(argc==2 && std::string_view(argv[1])=="--verify-crop-domain") return verify_crop_domain();
        if(argc!=1) return 2;
        const auto [full,clipped,skip]=grid();
        controls();
        const auto models=bitmaps();
        fake_sequence();
        std::printf("overlay-scissor-cpu: cases=%u full=%u clipped=%u skip=%u bitmap_models=%u nominal_visible_content_empty=2 one_texel=1\n",
            full+clipped+skip,full,clipped,skip,models);
        std::puts("overlay-scissor-cpu: generated CPU coordinates and source-over model only; no actual GPU, window or rendering");
    } catch (const std::exception& e) {
        std::fprintf(stderr,"overlay-scissor-cpu: %s\n",e.what()); return 1;
    }
}
