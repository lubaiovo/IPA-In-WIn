// Self-authored uniform PVRTC words; no external sprite or GPU.
#include "pvrtc_decode.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <vector>

namespace {
using Bytes=std::vector<std::uint8_t>;
using Color=std::array<std::uint8_t,4>;
constexpr std::size_t guard=16;

void require(bool yes,const char* why) {
    if (!yes) throw std::runtime_error(why);
}

struct Extent { unsigned w,h; std::size_t pv2,pv4; };
constexpr std::array<Extent,6> cases{{
    {1,1,32,32}, {1,2,32,32}, {8,4,32,32}, {4,16,64,64}, {16,8,32,64}, {32,16,128,256}
}};
struct Codec { std::uint32_t id; bool two,opaque; };
constexpr std::array<Codec,8> variants{{
    {160,true,true},{161,true,true},{162,false,true},{163,false,true},
    {164,true,false},{165,true,false},{166,false,false},{167,false,false}
}};

struct OwnedWords {
    std::vector<std::uint32_t> words;
    std::span<std::uint8_t> data;
    explicit OwnedWords(std::size_t bytes,std::uint8_t pad=0x62)
        : words((bytes+2*guard)/4), data(reinterpret_cast<std::uint8_t*>(words.data()),bytes+2*guard) {
        std::fill(data.begin(),data.end(),pad);
    }
    std::span<std::uint8_t> active() { return data.subspan(guard,data.size()-2*guard); }
};

void pack_uniform(std::span<std::uint8_t> bytes,std::uint32_t color) {
    for (std::size_t i=0;i<bytes.size();i+=8) {
        // Modulation 0 selects the first end point; both ends agree.
        for (unsigned j=0;j<4;++j) {
            bytes[i+j]=0;
            bytes[i+4+j]=std::uint8_t(color>>(8*j));
        }
    }
}

void guards(std::span<const std::uint8_t> bytes,const char* detail) {
    require(std::all_of(bytes.begin(),bytes.begin()+guard,[](auto n){return n==0x62;}) &&
            std::all_of(bytes.end()-guard,bytes.end(),[](auto n){return n==0x62;}),detail);
}

std::size_t exact(Codec c,Extent e,std::uint32_t word,Color expect) {
    const auto logical=std::size_t(e.w)*e.h*4, physical=c.two?e.pv2:e.pv4;
    const auto plan=ipa::pvrtc_mip_layout(c.id,e.w,e.h);
    require(plan.compressed_bytes==physical && plan.rgba_bytes==logical && plan.two_bpp==c.two &&
            plan.force_opaque==c.opaque,"wrong logical-vs-physical mip size or color mode");
    OwnedWords src(physical),out(logical);
    pack_uniform(src.active(),word);
    const auto saved=src.words;
    ipa::decode_pvrtc_mip(c.id,e.w,e.h,src.active(),out.active());
    for (std::size_t i=0;i<logical;i+=4)
        require(std::equal(expect.begin(),expect.end(),out.active().begin()+i),"wrong exact PVRTC texel channel");
    require(src.words==saved,"PVRTC emitted a write to authored stream");
    guards(out.data,"PVRTC touched neighboring output bytes");
    return std::size_t(e.w)*e.h;
}

template<class Fn>
void expect_reject(Fn call) {
    try { call(); }
    catch (const std::invalid_argument&) { return; }
    throw std::runtime_error("invalid owned PVRTC buffer/metadata was accepted");
}

void guard_prechecks() {
    OwnedWords src(36), out(8);
    auto input=src.active(), pixels=out.active();
    const auto s=src.words, p=out.words;
    expect_reject([&]{ (void)ipa::pvrtc_mip_layout(159,1,1); });
    expect_reject([&]{ (void)ipa::pvrtc_mip_layout(160,0,1); });
    expect_reject([&]{ (void)ipa::pvrtc_mip_layout(162,3,1); });
    expect_reject([&]{ (void)ipa::pvrtc_mip_layout(162,32768,1); });
    expect_reject([&]{ ipa::decode_pvrtc_mip(166,1,1,input.first(31),pixels.first(4)); });
    expect_reject([&]{ ipa::decode_pvrtc_mip(166,1,1,input.first(32),pixels.first(3)); });
    expect_reject([&]{ ipa::decode_pvrtc_mip(166,1,1,input.subspan(1,32),pixels.first(4)); });
    require(src.words==s && out.words==p,"invalid metadata or span touched an owned buffer");
}
} // namespace

int main() {
    try {
        std::size_t pixels=0;
        for (const auto c:variants) for (const auto e:cases)
            pixels+=exact(c,e,0x3f003f00u,{255,0,0,std::uint8_t(c.opaque?255:102)});
        pixels+=exact({164,true,false},{8,4,32,32},0x801f801eu,{0,0,255,255});
        pixels+=exact({166,false,false},{8,4,32,32},0x801f801eu,{0,0,255,255});
        require(pixels==5976,"incomplete PVRTC pixel count");
        guard_prechecks();
        std::puts("pvrtc-owned-cpu: formats=8 shapes=6 transparent_frames=48 opaque_controls=2 texels=5976");
        std::puts("pvrtc-owned-cpu: min_stream=32 rgb_alpha_255=1 rgba_alpha_102=1 rejected_before_decode=7 guards=1");
        return 0;
    } catch(const std::exception& error) {
        std::fprintf(stderr,"pvrtc-owned-cpu: %s\n",error.what());
        return 1;
    }
}
