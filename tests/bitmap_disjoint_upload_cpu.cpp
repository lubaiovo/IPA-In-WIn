#include "owned_disjoint_bitmap_candidate.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <stdexcept>
#include <utility>
#include <vector>

namespace {
using Bytes=std::vector<std::uint8_t>;
using U=unsigned;
using owned_bitmap_split::choose;
using owned_bitmap_split::Choice;
constexpr std::uint8_t sentinel=0xa7;
void require(bool ok,const char* what) { if(!ok) throw std::runtime_error(what); }
bool same(D3D12_RECT a,D3D12_RECT b) {
    return a.left==b.left && a.right==b.right && a.top==b.top && a.bottom==b.bottom;
}

struct Frame {
    Bytes pixels;
    D3D12_RECT halo;
};
Frame mark(U w,U h,U x,U y,U variant) {
    Bytes pix(std::size_t(w)*h*4);
    auto i=std::size_t(4)*(std::size_t(y)*w+x);
    pix[i+variant%4]=std::uint8_t(variant+1);
    if (variant&1u && x+1<w) pix[i+4]=0xb2; // preserve RGB-only changes even at zero alpha
    const auto box=ipa::overlay_upload::bitmap_bounds(pix,w,h);
    return {std::move(pix),box};
}
bool includes(D3D12_RECT r,U x,U y) {
    return LONG(x)>=r.left && LONG(x)<r.right && LONG(y)>=r.top && LONG(y)<r.bottom;
}
std::uint64_t independent_area(D3D12_RECT a,D3D12_RECT b,U w,U h) {
    std::uint64_t bytes=0;
    for (U y=0;y<h;++y) for (U x=0;x<w;++x) {
        const bool a_contains=includes(a,x,y), b_contains=includes(b,x,y);
        bytes+=4u*(a_contains||b_contains);
    }
    return bytes;
}

struct Buffer {
    Bytes memory;
    std::size_t pitch,row,bytes;
    Buffer(U w,U h) {
        row=std::size_t(w)*4;
        pitch=(row+255)/256*256;
        bytes=(h-1)*pitch+row; // exact last row, no appended pitch
        memory.assign(bytes+2,sentinel);
    }
    std::uint8_t* data() {return memory.data()+1;}
};
void write(Buffer& buf,const Bytes& pixels,D3D12_RECT r) {
    for (LONG y=r.top;y<r.bottom;++y)
        for (LONG x=4*r.left;x<4*r.right;++x)
            buf.data()[std::size_t(y)*buf.pitch+x]=pixels[std::size_t(y)*buf.row+x];
}
void fake_copy(Bytes& image,Buffer& buf,D3D12_RECT r) {
    for (LONG y=r.top;y<r.bottom;++y) {
        const auto offset=std::size_t(4*r.left), count=std::size_t(4*(r.right-r.left));
        std::copy_n(buf.data()+std::size_t(y)*buf.pitch+offset,count,image.begin()+std::size_t(y)*buf.row+offset);
    }
}
void guards(Buffer& buf,const Bytes& expected,const Choice& choice,U w,U h) {
    require(buf.memory.front()==sentinel && buf.memory.back()==sentinel,"guards outside exact staging span");
    for (U y=0;y<h;++y) {
        for (U x=0;x<w;++x) {
            const bool modified=includes(choice.rects[0],x,y) || (choice.count==2 && includes(choice.rects[1],x,y));
            for (U c=0;c<4;++c)
                require(buf.data()[std::size_t(y)*buf.pitch+4*x+c]==
                        (modified?expected[std::size_t(y)*buf.row+4*x+c]:sentinel),"touched only active selected bytes");
        }
        if (y+1<h)
            for(std::size_t b=buf.row;b<buf.pitch;++b)
                require(buf.data()[std::size_t(y)*buf.pitch+b]==sentinel,"row padding changed");
    }
}

Choice compare(U w,U h,const Frame& from,const Frame& to) {
    const auto old=ipa::overlay_upload::plan_bitmap(LONG(w),LONG(h),from.halo,to.halo,false);
    const auto result=choose(LONG(w),LONG(h),from.halo,to.halo,false);
    if (result.count==2)
        require(same(result.rects[0],from.halo) && same(result.rects[1],to.halo),"exact original and next regions");
    else
        require(result.count==1 && same(result.rects[0],old.dirty),"one-rectangle fallback exactly legacy");
    require(result.bytes==independent_area(result.rects[0],result.count==2?result.rects[1]:D3D12_RECT{},w,h),
            "modeled active bytes cross-check against pixel enumeration");
    require(result.baseline_bytes==independent_area(old.dirty,{},w,h),"source rectangle byte oracle");

    auto legacy=from.pixels, candidate=from.pixels;
    Buffer base_map(w,h), new_map(w,h);
    ipa::overlay_upload::copy_rows(base_map.data(),base_map.pitch,to.pixels.data(),base_map.row,old);
    fake_copy(legacy,base_map,old.dirty);
    for (U j=0;j<result.count;++j) {
        write(new_map,to.pixels,result.rects[j]);
        fake_copy(candidate,new_map,result.rects[j]);
    }
    require(legacy==to.pixels && candidate==to.pixels,"full owned output equals independently generated next frame");
    guards(new_map,to.pixels,result,w,h);
    return result;
}

std::array<std::uint64_t,3> grid() {
    std::uint64_t n=0,splits=0,total_saved=0;
    for (const auto& dims : std::array{std::array{17u,9u},std::array{65u,21u},std::array{257u,33u},
             std::array{1025u,32u},std::array{1921u,19u},std::array{129u,257u}}) {
        const auto [w,h]=dims;
        const std::array positions{
            std::array{0u,0u},std::array{w-1,h-1},std::array{w-1,0u},std::array{0u,h-1},
            std::array{w/4,h/3},std::array{w-w/4-1,h-h/3-1},std::array{w/2,h/2},std::array{w/2+1,h/2}};
        for (U a=0;a<positions.size();++a) for (U b=0;b<positions.size();++b) {
            const auto first=mark(w,h,positions[a][0],positions[a][1],a);
            const auto next=mark(w,h,positions[b][0],positions[b][1],b+1);
            const auto proof=compare(w,h,first,next);
            ++n;
            splits += proof.count==2;
            total_saved+=proof.baseline_bytes-proof.bytes;
        }
    }
    require(n==384 && splits && splits<n && total_saved>0,"generated grid must hit both paths");
    return {n,splits,total_saved};
}
void anchors() {
    const auto first=mark(1025,32,4,6,0), next=mark(1025,32,1008,6,0);
    require(same(first.halo,{0,5,18,8}) && same(next.halo,{1007,5,1025,8}),"asymmetric existing bounds");
    // Model the zero-skipped in-between frame: the published metadata can be empty while
    // the actually uploaded ordinary texture still has the first payload.
    const Bytes all_zero(first.pixels.size());
    require(same(ipa::overlay_upload::bitmap_bounds(all_zero,1025,32),{}),"empty intervening frame");
    const auto split=compare(1025,32,first,next);
    require(split.count==2 && split.baseline_bytes==12300 && split.bytes==432 && split.baseline_bytes-split.bytes==11868,
            "clear previous uploaded bytes and use less modeled payload after zero skip");
    const auto min=choose(1100,2,{0,0,16,1},{1040,0,1056,1},false);
    require(min.count==2 && min.baseline_bytes-min.bytes==4096,"inclusive payload gate");
    require(choose(1100,2,{0,0,16,1},{1039,0,1055,1},false).count==1,"4092-byte saving not enough");
    const auto ratio=choose(4096,3,{0,0,1536,2},{2560,0,4096,2},false);
    require(ratio.count==2 && ratio.bytes*4==ratio.baseline_bytes*3,"inclusive 25-percent less");
    require(choose(4096,3,{0,0,1600,2},{2559,0,4096,2},false).count==1,"insufficient percentage even above byte minimum");
    require(choose(100,100,{1,1,60,60},{20,20,90,90},false).count==1,"overlapping requires the original region");
    require(choose(100,100,{0,0,40,1},{40,0,100,1},false).count==1,"touching without a gain uses one rectangle");
    require(choose(1025,32,first.halo,next.halo,true).count==1 &&
            choose(1025,32,{},next.halo,false).count==1,"replacement or absent uploaded state remains full");
    bool bad=false;
    try { (void)choose(1025,32,first.halo,{},false); }
    catch(const std::invalid_argument&) { bad=true; }
    require(bad,"empty next is handled by existing skip, not candidate split");
}
} // namespace

int main() {
    try {
        anchors();
        const auto [n,splits,saved]=grid();
        std::printf("bitmap-disjoint-cpu: cases=%llu split=%llu fallback=%llu modeled_bytes_saved=%llu anchor_union=12300 anchor_split=432\n",
            static_cast<unsigned long long>(n),static_cast<unsigned long long>(splits),
            static_cast<unsigned long long>(n-splits),static_cast<unsigned long long>(saved));
        std::puts("bitmap-disjoint-cpu: generated staging and copy model only; extra region per split, no device or throughput claim");
    } catch(const std::exception& e) {
        std::fprintf(stderr,"bitmap-disjoint-cpu: %s\n",e.what()); return 1;
    }
}
