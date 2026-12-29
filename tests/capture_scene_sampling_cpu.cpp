#include "frame_capture_rows.h"
#include "frame_scene_samples.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <new>
#include <stdexcept>
#include <utility>
#include <vector>

namespace allocations { bool deny = false; unsigned denied = 0; }
void* operator new(std::size_t n) {
    if (allocations::deny) { ++allocations::denied; throw std::bad_alloc{}; }
    if (auto* p = std::malloc(n ? n : 1)) return p;
    throw std::bad_alloc{};
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }

namespace {
using namespace ipa::frame_scene;
using U = std::uint32_t;
constexpr U width = 131, height = 11;
constexpr auto scene = center(width,height);
void require(bool yes,const char* label) { if (!yes) throw std::runtime_error(label); }
void p16(std::uint8_t* p, unsigned v) {
    p[0]=std::uint8_t(v); p[1]=std::uint8_t(v >> 8);
}
void p32(std::uint8_t* p, unsigned v) {
    p16(p,v); p16(p+2,v >> 16);
}
enum class Type { Bytes, TenBit, Half };
void pixel(std::uint8_t* dest, Type fmt, U x,U y,bool changed) {
    // Includes an interior off-lattice change, two exclusive edges and one actual RGB sample.
    const bool different = changed && ((x==96 && y==6)||(x==33 && y==2)||(x==98 && y==2)||(x==32 && y==8));
    const unsigned d = different ? 1u : 0u;
    const bool alpha = changed && x==32 && y==2;
    switch(fmt) {
        case Type::Bytes:
            dest[0]=std::uint8_t(x+d); dest[1]=std::uint8_t(y*3u); dest[2]=std::uint8_t(x+y); dest[3]=alpha?8:4; break;
        case Type::TenBit:
            p32(dest,(x+d) | ((y*3u)<<10) | ((x+y)<<20) | (alpha?0xc0000000u:0x40000000u)); break;
        case Type::Half:
            p16(dest,0x4100u + x + d); p16(dest+2,0x4000u+y); p16(dest+4,0x4200u+x+y); p16(dest+6,alpha?0x3000u:0x3c00u); break;
    }
}
struct Input {
    std::vector<std::uint8_t> bytes;
    ReadLayout plan;
    std::size_t pitch,stride;
};
Input input(Type fmt,int mode,bool changed) {
    const std::size_t stride = fmt==Type::Half ? 8u : 4u;
    const bool full = mode==0;
    const std::size_t pitch = (mode==1 ? (stride==8 ? 768u : 512u) : (stride==8 ? 1280u : 768u));
    const U w = full ? width : scene.right-scene.left, h = full ? height : scene.bottom-scene.top;
    const std::size_t n = (h-1)*pitch + w*stride;
    std::vector<std::uint8_t> bytes(n,0xa7);
    for(U y=0;y<h;++y) for(U x=0;x<w;++x) pixel(bytes.data()+pitch*y+stride*x,fmt,x+(full?0:scene.left),y+(full?0:scene.top),changed);
    const auto plan = layout(scene,full,pitch,stride,n,0);
    require(plan.has_value(),"owned footprint layout");
    const std::size_t expected_first = full ? (stride==8 ? 2816u : 1664u) : 0u;
    const std::size_t expected_last = stride==8 ? (full ? 8448u : mode==1 ? 3584u : 5632u)
                                               : (full ? 4992u : mode==1 ? 2304u : 3328u);
    const std::size_t expected_end = stride==8 ? (full ? 9744u : mode==1 ? 4368u : 6928u)
                                              : (full ? 5768u : mode==1 ? 2824u : 4104u);
    require(plan->first==expected_first && plan->first+4*pitch+64*stride==expected_last &&
            plan->read_end==expected_end && plan->rows==2 && plan->columns==17 && plan->count==34,
            "three-path exact offsets or extent");
    return {std::move(bytes),*plan,pitch,stride};
}
template<class Key>
std::optional<double> in_map(const Input& in, std::vector<Key>& history, Key (*decode)(const std::uint8_t*) noexcept) {
    const unsigned denied = allocations::denied;
    const auto cap = history.capacity();
    const auto addr = history.data();
    allocations::deny = true; // only a generated span, not any device map
    const auto result = collect(in.plan,in.bytes.data(),history,decode);
    allocations::deny = false;
    require(allocations::denied==denied && history.data()==addr && history.capacity()==cap,"allocation during modeled map");
    return result;
}

template<class Key>
void patterns(Type fmt, Key (*decode)(const std::uint8_t*) noexcept) {
    std::array<Input,3> a{input(fmt,0,false),input(fmt,1,false),input(fmt,2,false)};
    std::array<Input,3> b{input(fmt,0,true),input(fmt,1,true),input(fmt,2,true)};
    std::vector<Key> reference;
    for (auto& same : a) {
        std::vector<Key> history;
        reserve_history(history,same.plan);
        require(history.empty(),"reserve published fake baseline");
        require(!in_map(same,history,decode),"first sample supplies no delta");
        if (reference.empty()) reference=history;
        else require(reference==history,"same pixels gave different values across footprints");
        for (U y=scene.top,j=0;y<scene.bottom;y+=4)
            for (U x=scene.left;x<scene.right;x+=4,++j) {
                std::array<std::uint8_t,8> expected{};
                pixel(expected.data(),fmt,x,y,false);
                require(history[j]==decode(expected.data()),"independent absolute sample location");
            }
    }
    auto history=reference; // an intervening non-sampled frame does not update this vector
    const auto denominator = 34.0;
    require(in_map(b[1],history,decode)==1.0/denominator,"compact scene delta");
    require(in_map(b[2],history,decode)==0.0,"reuse should see unchanged scene");
    require(in_map(b[0],history,decode)==0.0,"full copy should see identical changed scene");
    require(in_map(a[0],history,decode)==1.0/denominator,"full copy delta");
    history.clear(); // real resize also resets when sample count is the same
    require(!in_map(a[2],history,decode),"reset still needs first baseline");
    std::size_t packed_checks=0;
    for (const auto& item : b) {
        const std::size_t row_width = (&item == &b[0]) ? width : scene.right-scene.left;
        const std::size_t row_count = (&item == &b[0]) ? height : scene.bottom-scene.top;
        const auto span = ipa::PackedCaptureRows::checked(row_width,row_count,item.stride,item.pitch,item.bytes.size());
        std::vector<std::uint8_t> packed(span.packed_bytes());
        span.copy_to(packed.data(),item.bytes.data());
        for (std::size_t y=0;y<row_count;++y)
            for (std::size_t x=0;x<row_width*item.stride;++x) {
                require(packed[y*row_width*item.stride+x]==item.bytes[y*item.pitch+x],"packed-row companion");
                ++packed_checks;
            }
    }
    require(packed_checks==(fmt==Type::Half?17864u:8932u), "owned packed byte coverage");
}

void encoding_anchors() {
    const std::uint8_t rgba[]{14,39,2,255};
    require(rgb8(rgba)==Rgb8{14,39,2},"8-bit unmodified native byte order");
    std::uint8_t ten[4];
    p32(ten,0x3ff80001u); require(rgb10(ten)==0x3ff80001u,"10 bit order");
    p32(ten,0xfff80001u); require(rgb10(ten)==0x3ff80001u,"10 bit alpha ignored");
    p32(ten,0x3ff80002u); require(rgb10(ten)==0x3ff80002u,"native 10 bit single-step difference");
    std::uint8_t h[8]{};
    p16(h,0x8000u); p16(h+2,0x7d01u); p16(h+4,0xfc00u);
    require(rgb_half(h)==0x0000fc007e000000ULL,"half zero, NaN, negative infinity");
    p16(h,0); p16(h+2,0xfe55u); p16(h+6,0xffffu);
    require(rgb_half(h)==0x0000fc007e000000ULL,"equivalent half values and ignored alpha");
    p16(h+4,0x7c00u); require(rgb_half(h)==0x00007c007e000000ULL,"positive and negative infinity not equal");
    p16(h+4,0x7e00u); require(rgb_half(h)==0x00007e007e000000ULL,"NaN and infinity not equal");
    for (unsigned x=0;x<=65535;++x) {
        p16(h,x);
        const auto ref = x==0x8000u ? 0u : ((x/1024u)%32u==31u && x%1024u!=0) ? 0x7e00u : x;
        require(half_component(h)==ref,"exhaustive half word oracle");
    }
}

std::array<unsigned,2> layouts() {
    unsigned valid=0, empty=0;
    for (U w=1;w<=67;++w) for(U h=1;h<=37;++h) {
        const auto r=center(w,h);
        const U x0=w/4, y0=h/4, x1=(w*3)/4, y1=(h*3)/4;
        require(r.left==x0 && r.right==x1 && r.top==y0 && r.bottom==y1,"center region mismatch");
        if (x0>=x1 || y0>=y1) {
            require(!layout(r,false,256,4,65536,0),"empty scene was laid out");
            ++empty; continue;
        }
        unsigned n=0;
        for(U y=y0;y<y1;++y) for(U x=x0;x<x1;++x) n+=((y-y0)%4==0 && (x-x0)%4==0);
        for (std::size_t stride : {4u,8u}) for (int mode=0;mode<3;++mode) {
            const bool full=mode==0;
            const auto span_w=full?w:(x1-x0), span_h=full?h:(y1-y0);
            const auto pitch=256u+256u*((mode==1?span_w:w)*stride/256u);
            const auto last=(full?y1-1:span_h-1)*pitch+(full?x1:span_w)*stride;
            const auto got=layout(r,full,pitch,stride,last,0);
            require(got && got->first==(full?y0*pitch+x0*stride:0) && got->read_end==last && got->count==n,
                    "exact seat for active bytes");
            require(!layout(r,full,pitch,stride,last-1,0),"one-byte-short layout accepted");
            ++valid;
        }
    }
    require(valid==14256 && empty==103,"expected fixture grid sizes");
    return {valid,empty};
}

void preparation() {
    const auto a=input(Type::Bytes,1,false);
    std::vector<Rgb8> history{Rgb8{1,2,3}};
    const auto initial=history;
    bool threw=false;
    const unsigned denied=allocations::denied;
    allocations::deny=true;
    try { reserve_history(history,a.plan); }
    catch(const std::bad_alloc&) { threw=true; }
    allocations::deny=false;
    require(threw && allocations::denied==denied+1 && history==initial,"failed pre-map reserve retains committed history");
    reserve_history(history,a.plan);
    require(history==initial,"successful prepare preceding modeled map failure retains logical history");
    require(!in_map(a,history,rgb8),"first accepted frame after reserve failure");
    require(in_map(a,history,rgb8)==0.0,"accepted history after successful modeled map");
    require(!layout(scene,false,263,4,5000,0) && !layout(scene,false,512,8,8000,0) &&
            !layout(scene,false,512,1,4000,0) && !layout(scene,false,512,4,5000,1),"invalid footprint metadata guards");
}
} // namespace

int main() {
    try {
        require(scene.left==32 && scene.top==2 && scene.right==98 && scene.bottom==8,"odd scene golden");
        const auto [grid,empty] = layouts();
        encoding_anchors();
        preparation();
        patterns(Type::Bytes,rgb8); patterns(Type::TenBit,rgb10); patterns(Type::Half,rgb_half);
        std::printf("capture-scene-cpu: layouts=%u one_byte_short=%u empty=%u half_words=65536 formats=3 modes=3 samples=34 delta=1/34\n",grid,grid,empty);
        std::puts("capture-scene-cpu: synthetic allocation failure preserved history; no allocations during modeled maps; no window, renderer or capture");
    } catch (const std::exception& error) {
        std::fprintf(stderr,"capture-scene-cpu: %s\n",error.what()); return 1;
    }
}
