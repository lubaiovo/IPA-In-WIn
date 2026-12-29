// Owned ETC2/EAC texture blocks. No D3D, actual input files, or renderer.
#include "etc.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <span>
#include <stdexcept>
#include <vector>

namespace {
using Bytes=std::vector<std::uint8_t>;
using Rgb=std::array<std::uint8_t,3>;
constexpr std::array<Rgb,4> nibbles{{{1,5,13},{12,3,1},{6,14,2},{2,9,15}}};
constexpr std::array<Rgb,4> rgb8{{{19,87,223},{206,53,19},{104,240,36},{36,155,255}}};
constexpr std::array<std::uint8_t,4> alpha{{17,64,128,200}};
constexpr std::array<std::array<std::uint8_t,2>,4> alpha_expected{{{11,45},{58,92},{122,156},{194,228}}};

constexpr std::array<std::uint8_t,4> unsigned_red{{0x00,0x01,0x80,0x81}};
constexpr std::array<std::uint8_t,4> unsigned_green{{0x40,0xff,0x00,0x80}};
constexpr std::array<std::uint16_t,4> unsigned_red16{{0x0020,0x0120,0x8030,0x8130}};
constexpr std::array<std::uint16_t,4> unsigned_green16{{0x4028,0xff3f,0x0020,0x8030}};
constexpr std::array<std::uint8_t,4> signed_red{{0x80,0x81,0x00,0x7f}};
constexpr std::array<std::uint8_t,4> signed_green{{0x40,0x80,0xff,0x81}};
constexpr std::array<std::uint16_t,4> signed_red16{{0x8081,0x8081,0xffa0,0x7ebf}};
constexpr std::array<std::uint16_t,4> signed_green16{{0x3faf,0x8081,0xfea0,0x8081}};

void require(bool ok,const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

void word(Bytes& b,std::uint16_t w) {
    b.push_back(std::uint8_t(w)); b.push_back(std::uint8_t(w>>8));
}

void constant_eac(Bytes& b,std::uint8_t base) {
    // Table/multiplier zero, selector zero across the 16 texels.
    b.push_back(base);
    b.insert(b.end(),7,0);
}

bool choose_alpha_high(unsigned x,unsigned y) { return (x+2*y)%3==0; }

void patterned_alpha(Bytes& b,std::uint8_t base) {
    b.push_back(base);
    b.push_back(0x20); // table 0, multiplier 2; modifier -3 or +14.
    std::uint64_t selectors=0;
    for (unsigned x=0;x<4;++x) for (unsigned y=0;y<4;++y)
        if (choose_alpha_high(x,y)) selectors|=std::uint64_t{7}<<(45-3*(4*x+y));
    for (unsigned i=0;i<6;++i) b.push_back(std::uint8_t(selectors>>(40-8*i)));
}

void indiv_rgb(Bytes& b,Rgb color) {
    // ETC individual mode, both subblocks share 4-bit bases, modifier +2.
    for (auto nibble:color) b.push_back(std::uint8_t(17u*nibble));
    b.insert(b.end(),5,0);
}

void punchthrough(Bytes& b,bool opaque) {
    // Differential bases with zero difference; selector 2 is transparent
    // when the opaque bit is clear. Selector 0 is a visible RGB texel.
    const std::array<std::uint8_t,8> data{
        0x10,0x68,0xc0,std::uint8_t(opaque?2:0),
        std::uint8_t(opaque?0:0xff),std::uint8_t(opaque?0:0xff),0,0
    };
    b.insert(b.end(),data.begin(),data.end());
}

enum class Kind { RGB, RGBA, punch, unsigned_r, unsigned_rg, signed_r, signed_rg };
struct Case { std::uint32_t tag; unsigned block_bytes, texel_bytes; Kind kind; };

void fixture_block(Bytes& b,Kind kind,unsigned i) {
    switch(kind) {
    case Kind::RGB: indiv_rgb(b,nibbles[i]); break;
    case Kind::RGBA: patterned_alpha(b,alpha[i]); indiv_rgb(b,nibbles[i]); break;
    case Kind::punch: punchthrough(b,(i&1)!=0); break;
    case Kind::unsigned_r: constant_eac(b,unsigned_red[i]); break;
    case Kind::unsigned_rg: constant_eac(b,unsigned_red[i]); constant_eac(b,unsigned_green[i]); break;
    case Kind::signed_r: constant_eac(b,signed_red[i]); break;
    case Kind::signed_rg: constant_eac(b,signed_red[i]); constant_eac(b,signed_green[i]); break;
    }
}

void golden(Bytes& b,Kind kind,unsigned i,unsigned x,unsigned y) {
    switch(kind) {
    case Kind::RGB:
    case Kind::RGBA:
        b.insert(b.end(),rgb8[i].begin(),rgb8[i].end());
        b.push_back(kind==Kind::RGB?255:alpha_expected[i][choose_alpha_high(x,y)]);
        break;
    case Kind::punch:
        if (i&1) { const std::array<std::uint8_t,4> texel{18,109,200,255}; b.insert(b.end(),texel.begin(),texel.end()); }
        else b.insert(b.end(),4,0);
        break;
    case Kind::unsigned_r: word(b,unsigned_red16[i]); break;
    case Kind::unsigned_rg: word(b,unsigned_red16[i]); word(b,unsigned_green16[i]); break;
    case Kind::signed_r: word(b,signed_red16[i]); break;
    case Kind::signed_rg: word(b,signed_red16[i]); word(b,signed_green16[i]); break;
    }
}

constexpr unsigned guard=16;
std::size_t verify(Case c,unsigned w,unsigned h) {
    const auto layout=ipa::etc_format(c.tag);
    require(layout && layout->block_bytes==c.block_bytes && layout->texel_bytes==c.texel_bytes,
            "unexpected owned ETC mapping");
    const unsigned columns=(w+3)/4, rows=(h+3)/4;
    const auto palette=[](unsigned x,unsigned y){ return (x+2*y)%4; };
    Bytes blocks(guard,0x9b);
    for (unsigned y=0;y<rows;++y) for(unsigned x=0;x<columns;++x)
        fixture_block(blocks,c.kind,palette(x,y));
    require(blocks.size()==guard+columns*rows*c.block_bytes,"wrong exact compressed size");
    blocks.insert(blocks.end(),guard,0xdc);
    const auto src=blocks;

    Bytes want;
    for (unsigned y=0;y<h;++y) for(unsigned x=0;x<w;++x) golden(want,c.kind,palette(x/4,y/4),x%4,y%4);
    require(want.size()==w*h*c.texel_bytes,"wrong expected texture span");
    std::vector<std::uint32_t> storage((want.size()+2*guard+3)/4);
    std::span<std::uint8_t> out(reinterpret_cast<std::uint8_t*>(storage.data()),want.size()+2*guard);
    std::fill(out.begin(),out.end(),0xed);
    ipa::decode_etc(c.tag,w,h,blocks.data()+guard,out.data()+guard);
    require(std::equal(want.begin(),want.end(),out.begin()+guard) && blocks==src &&
            std::all_of(out.begin(),out.begin()+guard,[](auto b){return b==0xed;}) &&
            std::all_of(out.end()-guard,out.end(),[](auto b){return b==0xed;}),"ETC/EAC channel, edge, or guard");
    if (c.kind==Kind::signed_r || c.kind==Kind::signed_rg) {
        // Canonical blocks explicitly use -127. Only the base byte of each
        // channel differs; input guards/base bytes remain unchanged by decode.
        for (unsigned i=guard;i<blocks.size()-guard;i+=8)
            if (blocks[i]==0x80) blocks[i]=0x81;
        std::fill(out.begin()+guard,out.end()-guard,0x6a);
        ipa::decode_etc(c.tag,w,h,blocks.data()+guard,out.data()+guard);
        require(std::equal(want.begin(),want.end(),out.begin()+guard) &&
                std::all_of(out.begin(),out.begin()+guard,[](auto b){return b==0xed;}) &&
                std::all_of(out.end()-guard,out.end(),[](auto b){return b==0xed;}),"reserved signed base equivalence");
    }
    return std::size_t(w)*h;
}
} // namespace

int main() {
    try {
        constexpr std::array<Case,10> cases{{
            {180,8,4,Kind::RGB},{181,8,4,Kind::RGB},{178,16,4,Kind::RGBA},{179,16,4,Kind::RGBA},
            {182,8,4,Kind::punch},{183,8,4,Kind::punch},
            {170,8,2,Kind::unsigned_r},{174,16,4,Kind::unsigned_rg},
            {172,8,2,Kind::signed_r},{176,16,4,Kind::signed_rg}
        }};
        std::size_t pixels=verify(cases[0],1,1);
        for (const auto c:cases) pixels+=verify(c,7,5);
        require(pixels==351,"incomplete owned texture corpus");
        for (auto gap:{169u,171u,173u,175u,177u,184u})
            require(!ipa::etc_format(gap),"unsupported format mapped into ETC");
        std::puts("etc-owned-cpu: formats=10 odd_frames=10 tiny=1 texels=351 unsupported_tags=6");
        std::puts("etc-owned-cpu: RGB_patterned_RGBA_and_punchthrough_alpha=1 EAC_R_RG=1 signed_equivalence=2 guards=1");
        return 0;
    } catch(const std::exception& error) {
        std::fprintf(stderr,"etc-owned-cpu: %s\n",error.what());
        return 1;
    }
}
