// Synthetic ASTC constant-color blocks. No external texture, D3D, or display.
#include "astc.h"
#include <algorithm>
#include <intrin.h>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>

namespace {
using Bytes=std::vector<std::uint8_t>;
using RGBA16=std::array<std::uint16_t,4>;
using RGBA8=std::array<std::uint8_t,4>;

constexpr std::array<RGBA8,4> ldr_values{{
    {255,64,0,255}, {0,255,128,64}, {32,0,255,128}, {128,64,32,0}
}};
constexpr std::array<RGBA16,4> hdr_values{{
    {0x3c00,0x3800,0,0x3c00}, {0x4000,0,0x3400,0x3c00},
    {0,0x3e00,0x3c00,0x3800}, {0x3400,0x3c00,0x4200,0}
}};

void require(bool yes,const char* why) {
    if (!yes) throw std::runtime_error(why);
}

void word(Bytes& out,std::uint16_t value) {
    out.push_back(std::uint8_t(value));
    out.push_back(std::uint8_t(value>>8));
}
RGBA16 ldr_words(unsigned palette) {
    RGBA16 out{};
    for (unsigned i=0;i<4;++i) out[i]=std::uint16_t(257u*ldr_values[palette][i]);
    return out;
}
void block(Bytes& bytes,RGBA16 color,bool hdr) {
    // Standard all-ones extent. Set the F16 bit only for HDR fixtures.
    bytes.push_back(0xfc);
    bytes.push_back(hdr?0xff:0xfd);
    for (unsigned i=0;i<6;++i) bytes.push_back(0xff);
    for (std::uint16_t channel:color) word(bytes,channel);
}

struct Image {
    ipa::AstcFormat format;
    unsigned w,h,columns,rows,phase;
    Bytes blocks;
    unsigned palette(unsigned x,unsigned y) const { return (x+3*y+phase)%4; }
    Image(ipa::AstcFormat f,unsigned width,unsigned height,unsigned id=0)
        : format(f),w(width),h(height),columns((w+f.width-1)/f.width),rows((h+f.height-1)/f.height),phase(id) {
        for (unsigned y=0;y<rows;++y) for (unsigned x=0;x<columns;++x) {
            const auto i=palette(x,y);
            block(blocks,format.hdr?hdr_values[i]:ldr_words(i),format.hdr);
        }
        require(blocks.size()==16u*columns*rows,"bad synthetic block count");
    }
    Bytes expected() const {
        Bytes result;
        for (unsigned y=0;y<h;++y) for (unsigned x=0;x<w;++x) {
            const auto i=palette(x/format.width,y/format.height);
            if (format.hdr) for (std::uint16_t value:hdr_values[i]) word(result,value);
            else result.insert(result.end(),ldr_values[i].begin(),ldr_values[i].end());
        }
        return result;
    }
    std::size_t verify() const {
        const auto want=expected();
        const auto original=blocks;
        // Byte guards at both ends; the output pointer remains F16-aligned.
        constexpr unsigned guard=16;
        std::vector<std::uint16_t> aligned((want.size()+2*guard)/2);
        std::span<std::uint8_t> out(reinterpret_cast<std::uint8_t*>(aligned.data()),want.size()+2*guard);
        std::fill(out.begin(),out.end(),0x6b);
        ipa::decode_astc(format,w,h,blocks.data(),blocks.size(),out.data()+guard);
        require(std::equal(want.begin(),want.end(),out.begin()+guard),"unexpected RGBA values or edge crop");
        require(std::all_of(out.begin(),out.begin()+guard,[](auto x){return x==0x6b;}) &&
                std::all_of(out.end()-guard,out.end(),[](auto x){return x==0x6b;}) &&
                blocks==original,"decoder changed a guard or compressed bytes");
        return want.size();
    }
    void reject_short(std::size_t supplied) const {
        require(supplied<blocks.size(),"fixture was not shortened");
        Bytes truncated(blocks.begin(),blocks.begin()+supplied);
        const auto bytes=std::size_t(w)*h*format.texel()+32;
        std::vector<std::uint16_t> aligned(bytes/2);
        std::span<std::uint8_t> texels(reinterpret_cast<std::uint8_t*>(aligned.data()),bytes);
        std::fill(texels.begin(),texels.end(),0x6b);
        bool caught=false;
        try { ipa::decode_astc(format,w,h,truncated.data(),truncated.size(),texels.data()+16); }
        catch (const std::runtime_error& error) {
            require(std::string_view(error.what()).starts_with("ASTC decode: "),"not an ordinary decoder error");
            caught=true;
        }
        require(caught,"short compressed buffer accepted");
        require(std::all_of(texels.begin(),texels.end(),[](auto x){return x==0x6b;}),"short buffer changed output before rejecting");
    }
};

ipa::AstcFormat known(std::uint32_t tag,unsigned w,unsigned h,bool srgb,bool hdr) {
    const auto f=ipa::astc_format(tag);
    require(f && f->width==w && f->height==h && f->srgb==srgb && f->hdr==hdr &&
            f->texel()==(hdr?8u:4u),"unexpected ordinary texture format mapping");
    return *f;
}
} // namespace

int main() {
    try {
        int features[4]{};
        __cpuid(features,1);
        require((features[2]&(1<<19)) && (features[2]&(1<<23)), "local decoder build needs SSE4.1 and POPCNT");
        const auto ldr=known(204,4,4,false,false);
        const Image odd(ldr,7,5);
        const Image odd_srgb(known(187,5,4,true,false),9,7);
        const Image odd_hdr(known(222,4,4,false,true),7,5);
        const Image tiny(ldr,1,1);
        require(!ipa::astc_format(191) && !ipa::astc_format(209) && !ipa::astc_format(227),
                "reserved ASTC format gaps mapped unexpectedly");
        require(odd.verify()==140 && odd_srgb.verify()==252 && odd_hdr.verify()==280 && tiny.verify()==4,
                "wrong odd-sized texture byte count");

        const Image below(ldr,249,257), at(ldr,253,253), above(ldr,65,961);
        require(below.blocks.size()==65520 && at.blocks.size()==65536 && above.blocks.size()==65552,
                "wrong branch boundary geometry");
        require(below.verify()==255972 && at.verify()==256036 && above.verify()==249860,"branch output size");
        odd.reject_short(odd.blocks.size()-1);
        require(odd.verify()==140,"cached decoder did not recover after short input");
        above.reject_short(above.blocks.size()-1);
        const Image other(ldr,65,961,1);
        require(at.verify()==256036 && other.verify()==249860,"cached decoder did not recover from larger short input");
        std::puts("astc-owned-cpu: small_images=4 tiles=edge_4x4,edge_5x4,tiny profiles=ldr,srgb,hdr alpha_exact=1");
        std::printf("astc-owned-cpu: threshold_sizes=65520,65536,65552 short_cases=2 output_unchanged=2 recovery=3 hardware_thread_hint=%u\n",
                    std::thread::hardware_concurrency());
        return 0;
    } catch(const std::exception& error) {
        std::fprintf(stderr,"astc-owned-cpu: %s\n",error.what());
        return 1;
    }
}
