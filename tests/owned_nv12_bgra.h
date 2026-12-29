#pragma once
#include "video_color.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <vector>

namespace owned_nv12_bgra {
namespace vc=ipa::video_color;
using Pixel=std::array<uint8_t,4>;
using Chroma=std::array<uint8_t,2>;
constexpr std::array palette{
    Chroma{128,128},Chroma{96,192},Chroma{168,72},Chroma{90,70},Chroma{172,165},
    Chroma{64,222},Chroma{236,139},Chroma{137,220},Chroma{133,31},Chroma{199,48},
    Chroma{17,235},Chroma{240,18}
};

struct Size {
    unsigned decoded_w,decoded_h,decoded_pitch,dest_w,dest_h,dest_pitch,offset;
};
constexpr Size small{64,48,80,61,47,260,13}; // even NV12; ordinary odd-sized destination crop
constexpr Size sd{720,576,768,33,17,144,29};
constexpr Size hd{1280,720,1344,35,19,160,23};
enum class Tag { Missing, ISO, QuickTime };
struct Case {
    const char* name;
    Size size;
    Tag tag;
    int matrix;
    bool full,expected709;
};

void need(bool ok,const char* text) {if(!ok) throw std::runtime_error(text);}
Chroma expected_uv(unsigned px,unsigned py) {
    const auto cell=((px/2+2*(py/2)+py/4)%palette.size());
    return palette[cell];
}
uint8_t expected_y(unsigned px,unsigned py,bool full) {
    constexpr std::array<uint8_t,10> limited{16,235,128,81,145,105,64,180,96,211};
    constexpr std::array<uint8_t,10> fullscale{0,255,128,76,150,106,64,196,96,224};
    return (full?fullscale:limited)[(px+3*py+px/2)%limited.size()];
}
vc::Colr metadata(const Case& c,bool& recognized) {
    constexpr std::array<uint8_t,4> nclx{'n','c','l','x'},nclc{'n','c','l','c'};
    if (c.tag==Tag::Missing) {recognized=false; return {};}
    const auto& kind=c.tag==Tag::ISO?nclx:nclc;
    std::vector<uint8_t> body(kind.begin(),kind.end());
    // Ordinary colr payload: primaries, transfer and matrix fields, big endian.
    // Only ISO nclx has the full-range byte; QuickTime nclc has three fields.
    body.insert(body.end(),{0,uint8_t(c.matrix),0,1,0,uint8_t(c.matrix)});
    if (c.tag==Tag::ISO) body.push_back(c.full?0x80:0x00);
    const auto observed=vc::read_colr(body);
    recognized=observed.has_value();
    return observed.value_or(vc::Colr{});
}

Pixel reference(uint8_t y,Chroma uv,bool full,bool use709) {
    const double kr=use709?.2126:.299,kb=use709?.0722:.114;
    const double yp=(double(y)-(full?0.:16.))/(full?255.:219.);
    const double cb=(double(uv[0])-128)/(full?255.:224.);
    const double cr=(double(uv[1])-128)/(full?255.:224.);
    const double red=yp+2*(1-kr)*cr,blue=yp+2*(1-kb)*cb;
    const double green=(yp-kr*red-kb*blue)/(1-kr-kb);
    const auto round=[](double v) {return uint8_t(std::floor(255*std::clamp(v,0.,1.)+.5));};
    return {round(blue),round(green),round(red),255};
}
struct Counts {
    unsigned pixels=0,neutral=0,padding=0,wrong=0,max_error=0,metadata_bad=0,bad_cases=0,matrix_control=0;
};
void run_case(const Case& c,Counts& sum) {
    bool found=false;
    const auto parsed=metadata(c,found);
    const bool correct_meta=found==(c.tag!=Tag::Missing) && parsed.matrix==c.matrix && parsed.full_range==c.full;

    const auto s=c.size;
    ipa::HostVideoDecoder::Frame f{};
    f.width=s.decoded_w; f.height=s.decoded_h; f.stride=s.decoded_pitch;
    f.luma.assign(std::size_t(f.stride)*f.height,0xdb);
    f.chroma.assign(std::size_t(f.stride)*((f.height+1)/2),0x3a);
    for (unsigned y=0;y<s.dest_h;++y)
        for (unsigned x=0;x<s.dest_w;++x) f.luma[y*f.stride+x]=expected_y(x,y,c.full);
    for(unsigned row=0;row<(s.dest_h+1)/2;++row) for(unsigned pair=0;pair<(s.dest_w+1)/2;++pair) {
        const auto uv=expected_uv(2*pair,2*row);
        f.chroma[row*f.stride+pair*2]=uv[0];
        f.chroma[row*f.stride+pair*2+1]=uv[1];
    }
    const auto before_y=f.luma,before_uv=f.chroma;
    const auto total=s.offset+s.dest_pitch*(s.dest_h+1)+31;
    constexpr uint8_t sentinel=0xa5;
    std::vector<uint8_t> dest(total,sentinel);
    std::vector<bool> touched(total);
    vc::nv12_to_bgra(f,s.dest_w,s.dest_h,dest.data()+s.offset,s.dest_pitch,parsed);
    need(before_y==f.luma && before_uv==f.chroma,"conversion did not alter source planes");
    Counts n{};
    bool saw_black=false,saw_white=false;
    for(unsigned y=0;y<s.dest_h;++y) for(unsigned x=0;x<s.dest_w;++x) {
        const auto from=s.offset+s.dest_pitch*y+x*4;
        const auto yv=expected_y(x,y,c.full);
        const auto uv=expected_uv(x,y);
        const auto ideally=reference(yv,uv,c.full,c.expected709);
        const auto alternate=reference(yv,uv,c.full,!c.expected709);
        if(ideally!=alternate) ++n.matrix_control;
        unsigned error=0;
        for (unsigned k=0;k<4;++k) {
            touched[from+k]=true;
            error=std::max(error,unsigned(std::abs(int(dest[from+k])-ideally[k])));
        }
        need(dest[from+3]==255,"BGRA alpha stays opaque");
        ++n.pixels;
        n.max_error=std::max(n.max_error,error);
        n.wrong+=error>1;
        if (uv==palette[0]) {
            ++n.neutral;
            need(dest[from]==dest[from+1] && dest[from]==dest[from+2],"gray neutral in every matrix");
            if(yv==(c.full?0:16)) {saw_black=true; need(dest[from]==0,"proper range black");}
            if(yv==(c.full?255:235)) {saw_white=true; need(dest[from]==255,"proper range white");}
        }
    }
    for(std::size_t i=0;i<dest.size();++i) if (!touched[i]) {
        need(dest[i]==sentinel,"prefix, destination row padding and tail untouched");
        ++n.padding;
    }
    need(n.neutral && n.matrix_control && saw_black && saw_white,"independent fixture has chromatic and range controls");
    n.metadata_bad=!correct_meta;
    n.bad_cases=n.metadata_bad || n.wrong;
    const auto anchor=s.offset+4*2;
    std::printf("owned-nv12-bgra-case: %s pixels=%u neutral=%u untouched=%u outside=%u max_error=%u metadata_ok=%u matrix_checks=%u anchor=%u,%u,%u\n",
                c.name,n.pixels,n.neutral,n.padding,n.wrong,n.max_error,unsigned(correct_meta),
                n.matrix_control,unsigned(dest[anchor]),unsigned(dest[anchor+1]),unsigned(dest[anchor+2]));
    sum.pixels+=n.pixels; sum.neutral+=n.neutral; sum.padding+=n.padding;
    sum.wrong+=n.wrong; sum.max_error=std::max(sum.max_error,n.max_error);
    sum.metadata_bad+=n.metadata_bad; sum.bad_cases+=n.bad_cases; sum.matrix_control+=n.matrix_control;
}

void run() {
    const std::array cases{
        Case{"nclx-601-limited-hd",hd,Tag::ISO,6,false,false},
        Case{"nclx-601-full-small",small,Tag::ISO,6,true,false},
        Case{"nclx-709-limited-sd",sd,Tag::ISO,1,false,true},
        Case{"nclx-709-full-small",small,Tag::ISO,1,true,true},
        Case{"absent-sd-default",sd,Tag::Missing,0,false,false},
        Case{"absent-hd-default",hd,Tag::Missing,0,false,true},
        Case{"nclc-709-sd-explicit",sd,Tag::QuickTime,1,false,true},
        Case{"nclc-601-hd-explicit",hd,Tag::QuickTime,6,false,false},
        Case{"nclc-709-hd-matches-fallback",hd,Tag::QuickTime,1,false,true},
        Case{"nclc-601-sd-matches-fallback",sd,Tag::QuickTime,6,false,false}
    };
    Counts sum{};
    for(const auto& c:cases) run_case(c,sum);
    std::printf("owned-nv12-bgra: cases=%zu pixels=%u neutral=%u untouched=%u outside=%u max_error=%u metadata_bad=%u bad_cases=%u matrix_checks=%u device=0\n",
        cases.size(),sum.pixels,sum.neutral,sum.padding,sum.wrong,sum.max_error,sum.metadata_bad,sum.bad_cases,sum.matrix_control);
    need(sum.bad_cases==0,"ordinary metadata and independent color references");
}
} // namespace owned_nv12_bgra
