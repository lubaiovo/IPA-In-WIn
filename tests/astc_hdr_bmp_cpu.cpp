// Composes only synthetic ASTC-HDR bytes with the existing CPU BMP writer.
#include "astc.h"
#include "frame_capture_file_win.h"
#include <intrin.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <span>
#include <stdexcept>
#include <vector>

namespace {
using Bytes=std::vector<std::uint8_t>;
using Half=std::array<std::uint16_t,4>;
using Pixel=std::array<std::uint8_t,4>;
constexpr unsigned w=7,h=5;
constexpr std::array<Half,4> in{{
    {0x4000,0x3800,0x3400,0x3800},{0,0x3c00,0x4000,0x3400},
    {0x3400,0,0x3c00,0},{0,0x3800,0x4000,0x3c00}
}};
constexpr std::array<Pixel,4> bgra{{
    {137,188,255,128},{255,255,0,64},{255,0,137,0},{255,188,0,255}
}};

void require(bool ok,const char* detail) {
    if (!ok) throw std::runtime_error(detail);
}
void emit_word(Bytes& out,std::uint16_t word) {
    out.push_back(std::uint8_t(word)); out.push_back(std::uint8_t(word>>8));
}
unsigned quadrant(unsigned x,unsigned y) { return (x>=4?1u:0u)+(y>=4?2u:0u); }

Bytes read_after_close(const std::filesystem::path& name) {
    std::ifstream source(name,std::ios::binary);
    require(source.is_open(),"cannot reopen owned HDR BMP");
    const std::istreambuf_iterator<char> a(source),b;
    Bytes out(a,b);
    require(!source.bad(),"readback from owned HDR BMP failed");
    return out;
}

void exact_image(const std::filesystem::path& report) {
    int cpu[4]{};
    __cpuid(cpu,1);
    require((cpu[2]&(1<<19)) && (cpu[2]&(1<<23)),"local ASTC library needs SSE4.1 and POPCNT");
    const auto fmt=ipa::astc_format(222);
    require(fmt && fmt->width==4 && fmt->height==4 && fmt->hdr && fmt->texel()==8,"expected ASTC HDR local profile");
    const std::array<std::uint8_t,8> void_extent{0xfc,0xff,0xff,0xff,0xff,0xff,0xff,0xff};
    Bytes compressed;
    for (const auto& rgba:in) {
        compressed.insert(compressed.end(),void_extent.begin(),void_extent.end());
        for (auto half:rgba) emit_word(compressed,half);
    }

    constexpr std::size_t guard=16, raw_bytes=w*h*8;
    std::vector<std::uint16_t> aligned((raw_bytes+2*guard)/2);
    std::span<std::uint8_t> owned(reinterpret_cast<std::uint8_t*>(aligned.data()),raw_bytes+2*guard);
    std::fill(owned.begin(),owned.end(),0x96);
    const auto saved=compressed;
    ipa::decode_astc(*fmt,w,h,compressed.data(),compressed.size(),owned.data()+guard);
    Bytes raw(owned.begin()+guard,owned.end()-guard);
    Bytes wanted_raw;
    for (unsigned y=0;y<h;++y) for (unsigned x=0;x<w;++x)
        for (auto half:in[quadrant(x,y)]) emit_word(wanted_raw,half);
    require(compressed.size()==64 && compressed==saved && raw==wanted_raw && raw.size()==280 &&
            std::all_of(owned.begin(),owned.begin()+guard,[](auto byte){return byte==0x96;}) &&
            std::all_of(owned.end()-guard,owned.end(),[](auto byte){return byte==0x96;}),
            "synthetic HDR decode did not preserve raw half values, edges, or guards");

    D3D12_RESOURCE_DESC d{};
    d.Width=w; d.Height=h; d.Format=DXGI_FORMAT_R16G16B16A16_FLOAT;
    const auto path=report/"hdr-owned.bmp";
    ipa::write_capture_bmp_exclusive(path,d,raw);
    Bytes expected{
        0x42,0x4d,194,0,0,0, 0,0,0,0, 54,0,0,0,
        40,0,0,0, 7,0,0,0, 0xfb,0xff,0xff,0xff, 1,0, 32,0, 0,0,0,0,
        140,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0
    };
    for (unsigned y=0;y<h;++y) for (unsigned x=0;x<w;++x) {
        const auto pixel=bgra[quadrant(x,y)];
        expected.insert(expected.end(),pixel.begin(),pixel.end());
    }
    require(expected.size()==194 && read_after_close(path)==expected &&
            std::distance(std::filesystem::directory_iterator(report),std::filesystem::directory_iterator{})==1,
            "closed HDR BMP differed from the full independent equation");
}
} // namespace

int wmain(int argc,wchar_t** argv) {
    try {
        require(argc==2,"pass fresh s334-owned-hdr folder");
        const std::filesystem::path report(argv[1]);
        require(report.is_absolute() && report.filename()==L"s334-owned-hdr" &&
                std::filesystem::is_directory(report) && std::filesystem::is_empty(report),
                "expected explicitly named fresh owned directory");
        exact_image(report);
        std::puts("astc-hdr-bmp-cpu: blocks=4 compressed=64 pixels=35 raw_half_bytes=280 bmp_bytes=194 exact=1");
        std::puts("astc-hdr-bmp-cpu: clipping_and_alpha=1 edge_rows=1 owned_fixture_only=1 no_device=1");
        return 0;
    } catch(const std::exception& error) {
        std::fprintf(stderr,"astc-hdr-bmp-cpu: %s\n",error.what());
        return 1;
    }
}
