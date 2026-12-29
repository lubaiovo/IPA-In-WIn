#pragma once
#include "video_nv12.h"
#include <array>
#include <cstdio>
#include <stdexcept>
#include <vector>

namespace owned_nv12_planes {
namespace nv=ipa::video_nv12;
using Bytes=std::vector<uint8_t>;
struct Layout { unsigned width,height,y_pitch,uv_pitch,margin; };
struct FrameSpec { unsigned width,height,stride,seed; };
struct Counts { unsigned frames=0,luma=0,chroma=0,guard=0,replaced=0,tail_stale=0; };
void need(bool ok,const char* what) {if(!ok) throw std::runtime_error(what);}
uint8_t authored_y(unsigned x,unsigned y,unsigned seed) {
    return uint8_t(22+48*seed+(x*3+y*5)%30);
}
uint8_t authored_uv(unsigned x,unsigned y,unsigned seed) {
    const auto variation=(x/2+y*3)%19;
    return uint8_t(x%2 ? 184+8*seed+variation : 34+17*seed+variation);
}
ipa::HostVideoDecoder::Frame picture(FrameSpec s) {
    ipa::HostVideoDecoder::Frame f{};
    f.width=s.width; f.height=s.height; f.stride=s.stride;
    f.luma.resize(std::size_t(f.stride)*f.height,0xe1);
    f.chroma.resize(std::size_t(f.stride)*(f.height/2),0x19);
    for(unsigned y=0;y<f.height;++y) for(unsigned x=0;x<f.width;++x)
        f.luma[y*f.stride+x]=authored_y(x,y,s.seed);
    for(unsigned y=0;y<f.height/2;++y) for(unsigned x=0;x<f.width;++x)
        f.chroma[y*f.stride+x]=authored_uv(x,y,s.seed);
    return f;
}
struct Surface {
    std::array<uint8_t,0x168> description{};
    unsigned yo,uvo;
    explicit Surface(Layout l):yo(l.margin),uvo(l.margin+l.y_pitch*l.height+64) {
        // Write normal native plane descriptors, in the same representation
        // as the production writer. Distinct offsets and pitches are legal.
        const auto put=[&](unsigned offset,uint32_t value) {std::memcpy(description.data()+offset,&value,4);};
        put(0x38,2);
        put(0x68,l.width); put(0x6c,l.height); put(0x74,yo); put(0x78,l.y_pitch);
        put(0xe8,l.width/2); put(0xec,l.height/2); put(0xf4,uvo); put(0xf8,l.uv_pitch);
    }
    unsigned bytes(Layout l) const {return uvo+l.uv_pitch*(l.height/2)+l.margin;}
};
struct Plan {
    Layout output;
    FrameSpec input;
};
template<class Y, class UV>
void verify_write(Bytes& buffer,Layout output,const ipa::HostVideoDecoder::Frame& f,
                  Y authored_luma,UV authored_chroma,Counts& c,bool require_border=false,bool full_range=false) {
    const Surface surface(output);
    need(buffer.size()>=surface.bytes(output),"owned legal surface allocation");
    const auto before=buffer;
    const auto before_y=f.luma,before_uv=f.chroma;
    need(nv::write(f,buffer.data(),buffer.size(),nv::describe(surface.description.data()),full_range),"native NV12 write");
    need(f.luma==before_y && f.chroma==before_uv,"decoded source frame is unchanged");
    std::vector<bool> mark(buffer.size());
    const auto plane=[&](unsigned offset,unsigned rows,unsigned pitch,bool is_uv) {
        for(unsigned row=0;row<rows;++row) for(unsigned x=0;x<output.width;++x) {
            const auto where=offset+pitch*row+x;
            mark[where]=true;
            const auto source_rows=is_uv?f.height/2:f.height;
            if (row<source_rows && x<f.width) {
                const auto expected=is_uv?authored_chroma(x,row):authored_luma(x,row);
                need(buffer[where]==expected,"every valid Y or CbCr byte from the most recent frame");
                c.replaced+=buffer[where]!=before[where];
                if(is_uv) ++c.chroma; else ++c.luma;
            } else {
                need(require_border,"ordinary exact-size and smaller targets remain in decoded image");
                // This is within the visible destination plane, not row padding.
                const auto neutral=is_uv?128u:(full_range?0u:16u);
                c.tail_stale+=buffer[where]!=neutral;
            }
        }
    };
    plane(surface.yo,output.height,output.y_pitch,false);
    plane(surface.uvo,output.height/2,output.uv_pitch,true);
    for(unsigned i=0;i<buffer.size();++i) if(!mark[i]) {
        need(buffer[i]==before[i],"plane padding, gaps, prior layout bytes and suffix remain untouched");
        ++c.guard;
    }
    ++c.frames;
}
void fixture(Plan p,Bytes& buffer,Counts& c) {
    const auto f=picture(p.input);
    verify_write(buffer,p.output,f,
        [&](unsigned x,unsigned y){return authored_y(x,y,p.input.seed);},
        [&](unsigned x,unsigned y){return authored_uv(x,y,p.input.seed);},c);
}
void run() {
    constexpr Layout wide{94,58,128,160,64},tall{54,82,100,128,64},crop{60,34,80,112,128},
                     compact{48,32,48,48,64}, large{640,360,768,704,128};
    const std::array plans{
        Plan{wide,{94,58,112,0}}, Plan{wide,{94,58,128,1}}, Plan{wide,{94,58,104,2}},
        Plan{tall,{54,82,80,0}}, Plan{wide,{94,58,96,3}}, Plan{tall,{54,82,64,1}},
        Plan{crop,{96,64,128,2}}, Plan{crop,{68,40,80,3}}, Plan{crop,{60,34,68,0}},
        Plan{compact,{48,32,80,1}}, Plan{compact,{48,32,64,2}},
        Plan{large,{640,360,672,0}}, Plan{large,{640,360,736,1}}
    };
    unsigned max=0;
    for (const auto& p:plans) max=std::max(max,Surface(p.output).bytes(p.output));
    // Keep a smaller allocation for the small-layout sequence, then one
    // large allocation reused for two real-world-sized writes.
    unsigned small_size=0;
    for (std::size_t i=0;i<11;++i) small_size=std::max(small_size,Surface(plans[i].output).bytes(plans[i].output));
    Bytes small(small_size,0xad),big(max,0x5b);
    Counts c{};
    for(std::size_t i=0;i<plans.size();++i) fixture(plans[i],i<11?small:big,c);
    need(c.frames==plans.size() && c.replaced*100>=95*(c.luma+c.chroma),"distinct generations discriminate reused pixels");
    std::printf("owned-nv12-planes: frames=%u y_bytes=%u uv_bytes=%u untouched=%u replaced=%u device=0\n",
                c.frames,c.luma,c.chroma,c.guard,c.replaced);
}

void check_coded_aperture(const ipa::HostVideoDecoder::Frame& f) {
    constexpr Layout output{96,64,128,160,64};
    need(f.width==94 && f.height==58 && f.stride>=96,"ordinary software decoder exposed its smaller visible aperture");
    const Surface surface(output);
    unsigned stale=0;
    for(bool full:{false,true}) {
        Bytes storage(surface.bytes(output),0xaf);
        const auto old=picture({96,64,128,2});
        need(nv::write(old,storage.data(),storage.size(),nv::describe(surface.description.data()),full),"initialize with old valid content");
        Counts c{};
        verify_write(storage,output,f,
            [&](unsigned x,unsigned y){return f.luma[y*f.stride+x];},
            [&](unsigned x,unsigned y){return f.chroma[y*f.stride+x];},c,true,full);
        std::printf("owned-nv12-aperture: range=%s decoded=%ux%u output=%ux%u y_bytes=%u uv_bytes=%u untouched=%u stale_visible=%u\n",
                    full?"full":"video",f.width,f.height,output.width,output.height,c.luma,c.chroma,c.guard,c.tail_stale);
        stale+=c.tail_stale;
    }
    need(!stale,"reused larger visible NV12 surface retained old picture bytes");
}
} // namespace owned_nv12_planes
