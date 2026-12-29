#include "metal_xr.h"
#include "frame_capture_pixels.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cfenv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {
using Byte=std::uint8_t;
using Code=std::uint32_t;
constexpr unsigned guard=16;
constexpr Byte pad=0xa7;
constexpr Code word_pad=0xdeaddeadu;
constexpr Code set(unsigned b,unsigned g,unsigned r) {return b|(g<<10)|(r<<20);}
constexpr std::array packed_sample{set(0,384,894),set(1023,639,383),set(385,384,639),set(894,385,1023)};
constexpr std::array<std::array<std::uint16_t,3>,4> half_rgb{{
    {0x3c00,0x0000,0xba06},{0x9804,0x3800,0x3d03},{0x3800,0x0000,0x1804},{0x3d03,0x1804,0x3c00}
}};
constexpr std::array<std::array<Byte,3>,4> preview_rgb{{
    {255,0,0},{0,188,255},{188,0,6},{255,6,255}
}};
constexpr std::array<Byte,4> tiny_alpha{0,128,1,255};
constexpr std::array<std::uint16_t,4> tiny_alpha_half{0,0x3804,0x1c04,0x3c00};
struct Shape { unsigned w,h; };
struct Mode { const char* tag; int fenv; unsigned control; };
constexpr Mode modes[]{
    {"nearest",FE_TONEAREST,512},{"down",FE_DOWNWARD,511},{"up",FE_UPWARD,512},{"zero",FE_TOWARDZERO,511}
};
struct Rounding { int previous; ~Rounding(){std::fesetround(previous);} };
void check(bool ok,const char* msg){if(!ok) throw std::runtime_error(msg);}
unsigned tile(Shape s,unsigned x,unsigned y) {return s.w==2?y*2+x:(x+y)%4;}
Byte alpha_code(Shape s,unsigned x,unsigned y) {
    return s.w==2?tiny_alpha[y*2+x]:Byte(s.w==1?255-y:x);
}
std::uint16_t half_from_little(const Byte* p) {return std::uint16_t(p[0]|(std::uint16_t(p[1])<<8));}

unsigned composition(Shape s,bool separate) {
    const unsigned n=s.w*s.h, pw=s.w+3, pa=s.w+5;
    std::vector<Code> source(s.h*pw+2,word_pad);
    std::vector<Byte> plane(s.h*pa+2,pad), expanded(n*8+2*guard,pad);
    for(unsigned y=0;y<s.h;++y) for(unsigned x=0;x<s.w;++x) {
        source[1+y*pw+x]=packed_sample[tile(s,x,y)];
        plane[1+y*pa+x]=alpha_code(s,x,y);
    }
    const auto saved_source=source;
    const auto saved_alpha=plane;
    for(unsigned y=0;y<s.h;++y) {
        ipa::xr_unpack(reinterpret_cast<const Byte*>(source.data()+1+y*pw),
                       expanded.data()+guard+y*s.w*8,s.w,separate?plane.data()+1+y*pa:nullptr);
    }
    check(saved_source==source && saved_alpha==plane,"owned packed rows or padding were changed");
    check(std::all_of(expanded.begin(),expanded.begin()+guard,[](Byte v){return v==pad;}) &&
          std::all_of(expanded.end()-guard,expanded.end(),[](Byte v){return v==pad;}),
          "pure XR expansion must respect destination bounds");
    for(unsigned y=0;y<s.h;++y) for(unsigned x=0;x<s.w;++x) {
        const auto index=y*s.w+x;
        const auto which=tile(s,x,y);
        const auto* p=expanded.data()+guard+index*8;
        for(unsigned c=0;c<3;++c) check(half_from_little(p+2*c)==half_rgb[which][c],"half RGB hard input anchor");
        if(!separate) check(half_from_little(p+6)==0x3c00,"opaque half alpha");
        else if(s.w==2) check(half_from_little(p+6)==tiny_alpha_half[index],"explicit tiny half alpha anchor");
    }
    std::vector<Byte> preview(expanded.begin()+guard,expanded.end()-guard);
    D3D12_RESOURCE_DESC shape{};
    shape.Width=s.w; shape.Height=s.h; shape.DepthOrArraySize=1; shape.MipLevels=1;
    shape.SampleDesc.Count=1; shape.Format=DXGI_FORMAT_R16G16B16A16_FLOAT;
    ipa::standardize_capture_preview(shape,preview);
    check(shape.Format==DXGI_FORMAT_R8G8B8A8_UNORM && shape.Width==s.w && shape.Height==s.h && preview.size()==n*4,
          "tight RGBA8 descriptor of the owned shape");
    for(unsigned y=0;y<s.h;++y) for(unsigned x=0;x<s.w;++x) {
        const auto* p=preview.data()+4*(y*s.w+x);
        const auto& rgb=preview_rgb[tile(s,x,y)];
        check(std::equal(rgb.begin(),rgb.end(),p) && p[3]==(separate?alpha_code(s,x,y):255),
              "authored RGBA8 byte, including hidden RGB at transparent alpha");
    }
    return n;
}
}
int main(int argc,char** argv) {
    static_assert(std::endian::native==std::endian::little);
    if(argc!=2) return 2;
    try {
        for(const auto& mode:modes) if(std::string_view(argv[1])==mode.tag) {
            const Rounding reset{std::fegetround()};
            check(reset.previous>=0 && std::fesetround(mode.fenv)==0,"mode setup");
            volatile double control=511.5;
            check(unsigned(std::nearbyint(control))==mode.control,"mode control");
            unsigned opaque=0,separate=0;
            for(const auto s:{Shape{2,2},Shape{256,1},Shape{1,256}}) {
                opaque+=composition(s,false);
                separate+=composition(s,true);
            }
            check(opaque==516 && separate==516 && std::fegetround()==mode.fenv,"full fixture coverage and mode");
            std::printf("metal-xr-preview-cpu: mode=%s shapes=3 packed_rows=pitched opaque=%u separate_alpha=%u\n",
                        mode.tag,opaque,separate);
            std::puts("metal-xr-preview-cpu: exact_rgba8=1032 zero_alpha_rgb_preserved=1 alpha_grid_both_axes=256 guards=1");
            return 0;
        }
    } catch(const std::exception& error) {
        std::fprintf(stderr,"metal-xr-preview-cpu: %s\n",error.what());
        return 1;
    }
    return 2;
}
