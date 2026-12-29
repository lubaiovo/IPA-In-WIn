// Synthetic bitmap values only. No viewport, real overlay, renderer or device.
#include "d3d12_overlay_upload.h"

#include <array>
#include <cstdio>
#include <vector>

namespace {
using ipa::overlay_upload::bitmap_bounds;
using ipa::overlay_upload::copy_rows;
using ipa::overlay_upload::plan_bitmap;
using ipa::overlay_upload::written_range;
using Bytes=std::vector<std::uint8_t>;
using Pixel=std::array<std::uint8_t,4>;

void need(bool okay,const char* reason) {
    if(!okay) throw std::runtime_error(reason);
}
bool same(D3D12_RECT a,D3D12_RECT b) {
    return a.left==b.left&&a.top==b.top&&a.right==b.right&&a.bottom==b.bottom;
}
void point(Bytes& data,UINT width,UINT x,UINT y,Pixel value) {
    const auto index=(std::size_t(y)*width+x)*4;
    for (unsigned c=0;c<4;++c) data.at(index+c)=value[c];
}

D3D12_RECT independent_halo(const Bytes& rgba,LONG width,LONG height) {
    D3D12_RECT exact{width,height,0,0};
    for(LONG y=0;y<height;++y) for(LONG x=0;x<width;++x) {
        const auto off=(std::size_t(y)*std::size_t(width)+std::size_t(x))*4;
        if (rgba[off]||rgba[off+1]||rgba[off+2]||rgba[off+3]) {
            exact.left=(std::min)(exact.left,x);
            exact.top=(std::min)(exact.top,y);
            exact.right=(std::max)(exact.right,x+1);
            exact.bottom=(std::max)(exact.bottom,y+1);
        }
    }
    if (!exact.bottom) return {};
    return {(std::max)(0L,exact.left-1),(std::max)(0L,exact.top-1),
            (std::min)(width,exact.right+1),(std::min)(height,exact.bottom+1)};
}

std::uint32_t next(std::uint32_t& rng) {
    rng ^= rng<<13; rng ^= rng>>17; rng ^= rng<<5;
    return rng;
}

void all_small() {
    constexpr Pixel covered{3,2,1,15}, nonzero_rgb{1,0,0,0};
    unsigned cases=0;
    std::uint32_t rng=0x56A9D31Bu;
    for(UINT w=1;w<=65;++w) for(UINT h=1;h<=21;++h) {
        for(unsigned kind=0;kind<6;++kind) {
            Bytes values(std::size_t(w)*h*4);
            if (kind==1) point(values,w,(w-1)/2,(h-1)/2,nonzero_rgb);
            if (kind==2) point(values,w,w-1,h-1,covered);
            if (kind==3) {
                point(values,w,0,0,covered);
                point(values,w,w-1,0,covered);
                point(values,w,0,h-1,covered);
                point(values,w,w-1,h-1,covered);
            }
            if (kind==4) for(unsigned j=0;j<9;++j) {
                const UINT x=next(rng)%w;
                const UINT y=next(rng)%h;
                point(values,w,x,y,j%2 ? nonzero_rgb : covered);
            }
            if (kind==5) {
                for (UINT y=0;y<h;++y) for (UINT x=0;x<w;++x) point(values,w,x,y,covered);
            }
            const auto copy=values;
            const auto wanted=independent_halo(values,LONG(w),LONG(h));
            const auto got=bitmap_bounds(values,w,h);
            need(values==copy,"coverage helper wrote to source pixels");
            if (!wanted.bottom) need(same(got,{}),"empty bitmap unexpectedly produces coverage");
            else need(got.left>=0&&got.top>=0&&got.right<=LONG(w)&&got.bottom<=LONG(h)&&
                      got.left<=wanted.left&&got.top<=wanted.top&&got.right>=wanted.right&&got.bottom>=wanted.bottom,
                      "coverage missed a nonzero pixel or its bilinear halo");
            ++cases;
        }
    }
    need(cases==8190,"owned dimension sweep incomplete");
}

void exact_block_anchors() {
    const auto check=[](UINT w,UINT h,UINT x,UINT y,D3D12_RECT expected){
        Bytes values(std::size_t(w)*h*4);
        point(values,w,x,y,{0,0,0,1});
        need(same(bitmap_bounds(values,w,h),expected),"exact asymmetric block boundary changed");
    };
    check(37,5,4,2,{0,1,17,4});
    check(37,5,5,2,{0,1,22,4});
    check(33,5,32,4,{31,3,33,5});
    check(65,9,64,0,{63,0,65,2});
    check(3,1,1,0,{0,0,3,1});
}

void continuous_owned() {
    constexpr UINT w=64,h=9;
    constexpr std::size_t row=w*4,pitch=512;
    constexpr Pixel a_color{19,8,2,24}, b_color{3,72,4,100};
    Bytes a(row*h), empty(row*h), c(row*h), shadow(pitch*h,0xB7);
    const auto same_active_bytes=[&](const Bytes& want) {
        for(std::size_t y=0;y<h;++y) {
            for(std::size_t x=0;x<pitch;++x) {
                need(shadow[y*pitch+x]==(x<row?want[y*row+x]:0xB7),"active bytes or upload padding changed");
            }
        }
    };
    point(a,w,23,2,a_color);
    point(c,w,39,6,b_color);
    const auto a_box=bitmap_bounds(a,w,h);
    const auto c_box=bitmap_bounds(c,w,h);
    need(same(a_box,{15,1,33,4})&&same(c_box,{31,5,49,8}),"content box anchors");
    auto actual_upload=a_box;
    const auto full=plan_bitmap(w,h,{},a_box,true);
    need(full.whole,"initial upload not whole");
    copy_rows(shadow.data(),pitch,a.data(),row,full);
    same_active_bytes(a);
    const auto empty_box=bitmap_bounds(empty,w,h);
    need(same(empty_box,{})&&same(actual_upload,a_box),"zero frame replaced last uploaded coverage");
    same_active_bytes(a); // Ordinary all-zero revision models no upload; old backing stays A.
    const auto dirty=plan_bitmap(w,h,actual_upload,c_box,false);
    const auto flush=written_range(pitch,dirty);
    need(!dirty.whole&&same(dirty.dirty,{15,1,49,8})&&flush.Begin==572&&flush.End==3780,
         "same allocation did not union old and new coverage exactly");
    copy_rows(shadow.data(),pitch,c.data(),row,dirty);
    same_active_bytes(c); // Includes old point now zero; against full-frame bytes.
    need(shadow[2*pitch+23*4]==0 && shadow[6*pitch+39*4+1]==72,"old/new content wrong after union");

    Bytes smaller(24*6*4), small_shadow(256*6,0xC1);
    point(smaller,24,2,2,{15,13,5,22});
    const auto bounds=bitmap_bounds(smaller,24,6);
    const auto fresh=plan_bitmap(24,6,actual_upload,bounds,true);
    need(same(bounds,{0,1,17,4})&&fresh.whole&&same(fresh.dirty,{0,0,24,6}),"shrink replacement tried previous coverage");
    copy_rows(small_shadow.data(),256,smaller.data(),96,fresh);
    for(std::size_t y=0;y<6;++y) for(std::size_t x=0;x<256;++x)
        need(small_shadow[y*256+x]==(x<96?smaller[y*96+x]:0xC1),"replacement whole rows not exact");
}
} // namespace

int main() {
    try {
        all_small();
        exact_block_anchors();
        continuous_owned();
        std::puts("overlay-coverage-cpu: shapes=8190 exact_block_anchors=5 nonzero_halo_conservative=1");
        std::puts("overlay-coverage-cpu: full_active_bytes=2304 zero_keeps_uploaded_coverage=1 union_active_bytes=952 flush=572:3780 shrink_full_bytes=576 padding_intact=1 device=0");
        return 0;
    } catch(const std::exception& e) {
        std::fprintf(stderr,"overlay-coverage-cpu failed: %s\n",e.what());
        return 1;
    }
}
