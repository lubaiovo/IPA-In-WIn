// An isolated byte-for-byte regression for project-authored frames only.
#include "frame_capture_bmp.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace {
using Bytes=std::vector<std::uint8_t>;
using Pixel=std::array<std::uint8_t,4>;
using HeaderBytes=std::array<std::uint8_t,54>;

void require(bool value,const char* message) {
    if (!value) throw std::runtime_error(message);
}

enum class Input { RGBA, BGRA, FP16, RGB10 };
struct Format { DXGI_FORMAT tag; Input input; };
constexpr std::array<Format,6> formats{{
    {DXGI_FORMAT_R8G8B8A8_UNORM,Input::RGBA}, {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB,Input::RGBA},
    {DXGI_FORMAT_B8G8R8A8_UNORM,Input::BGRA}, {DXGI_FORMAT_B8G8R8A8_UNORM_SRGB,Input::BGRA},
    {DXGI_FORMAT_R16G16B16A16_FLOAT,Input::FP16}, {DXGI_FORMAT_R10G10B10A2_UNORM,Input::RGB10}
}};
struct Pattern { unsigned r,g,b,a; };
constexpr std::array<Pattern,6> pattern{{
    {1,2,0,0}, {2,3,1,1}, {3,0,2,2},
    {0,1,3,3}, {2,0,3,1}, {3,1,0,2}
}};
constexpr std::array<std::uint8_t,4> bytes8{{0,255,73,192}};
constexpr std::array<std::uint16_t,4> half_bits{{0,0x3c00,0x3800,0x3400}};
constexpr std::array<std::uint16_t,4> half_alpha{{0,0x3555,0x3955,0x3c00}};
constexpr std::array<std::uint8_t,4> half_bmp{{0,255,188,137}};
constexpr std::array<std::uint32_t,4> ten_bits{{0,1023,512,725}};
constexpr std::array<std::uint8_t,4> ten_bmp{{0,255,128,181}};
constexpr std::array<std::uint8_t,4> high_bytes{{0,85,170,255}};

void append_le(Bytes& out,std::uint32_t value,unsigned width) {
    for (unsigned i=0;i<width;++i) out.push_back(std::uint8_t(value>>(8*i)));
}

void append_pair(Bytes& raw,Bytes& golden,Input input,Pattern p) {
    const auto* palette=&bytes8;
    switch (input) {
    case Input::FP16:
        for (const auto i:{p.r,p.g,p.b}) append_le(raw,half_bits[i],2);
        append_le(raw,half_alpha[p.a],2);
        palette=&half_bmp;
        break;
    case Input::RGB10:
        append_le(raw,ten_bits[p.r]|(ten_bits[p.g]<<10)|(ten_bits[p.b]<<20)|(p.a<<30),4);
        palette=&ten_bmp;
        break;
    case Input::RGBA:
        for (auto byte:Pixel{bytes8[p.r],bytes8[p.g],bytes8[p.b],high_bytes[p.a]}) raw.push_back(byte);
        break;
    case Input::BGRA:
        for (auto byte:Pixel{bytes8[p.b],bytes8[p.g],bytes8[p.r],high_bytes[p.a]}) raw.push_back(byte);
        break;
    }
    for (auto byte:Pixel{(*palette)[p.b],(*palette)[p.g],(*palette)[p.r],high_bytes[p.a]}) golden.push_back(byte);
}

std::uint32_t field(const HeaderBytes& b,std::size_t offset,unsigned count=4) {
    std::uint32_t value=0;
    for (unsigned i=count;i!=0;--i) value=256*value+b[offset+i-1];
    return value;
}

void decode(const ipa::CaptureBmp32Header& h,std::uint32_t w,std::uint32_t rows,
            std::uint32_t image_size) {
    const auto& b=h.bytes;
    const std::int64_t signed_height=std::int64_t(field(b,22))-4'294'967'296LL;
    require(b[0]==66 && b[1]==77 && field(b,2)==54u+image_size &&
            field(b,6)==0 && field(b,10)==54,"BMP file header bytes");
    require(field(b,14)==40 && field(b,18)==w && signed_height==-std::int64_t(rows) &&
            field(b,26,2)==1 && field(b,28,2)==32 && field(b,30)==0 &&
            field(b,34)==image_size && field(b,38)==0 && field(b,42)==0 &&
            field(b,46)==0 && field(b,50)==0 && h.image_bytes==image_size,"BMP info header bytes");
}

constexpr HeaderBytes golden3x2{
    0x42,0x4d,0x4e,0,0,0, 0,0,0,0, 0x36,0,0,0,
    0x28,0,0,0, 3,0,0,0, 0xfe,0xff,0xff,0xff, 1,0, 32,0, 0,0,0,0,
    24,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0
};

unsigned golden_frames() {
    struct Extent { unsigned w,h; };
    constexpr std::array<Extent,5> shapes{{{3,2},{5,2},{1,5},{5,1},{1,1}}};
    unsigned pixels_checked=0;
    for (const auto& fmt:formats) for (const auto s:shapes) {
        Bytes bytes,golden;
        for (unsigned i=0;i<s.w*s.h;++i) append_pair(bytes,golden,fmt.input,pattern[(5*i+3)%pattern.size()]);
        D3D12_RESOURCE_DESC d{};
        d.Width=s.w; d.Height=s.h; d.Format=fmt.tag;
        const auto b=ipa::prepare_capture_bmp32(d,bytes);
        require(d.Width==s.w && d.Height==s.h && d.Format==fmt.tag,"descriptor changed");
        decode(b,s.w,s.h,s.w*s.h*4u);
        require(bytes==golden,"BGRA bytes or top-down row order changed");
        if (s.w==3 && s.h==2) {
            Bytes serialized(b.bytes.begin(),b.bytes.end());
            serialized.insert(serialized.end(),bytes.begin(),bytes.end());
            Bytes expected(golden3x2.begin(),golden3x2.end());
            expected.insert(expected.end(),golden.begin(),golden.end());
            require(serialized.size()==78 && serialized==expected,"exact 3x2 BMP byte stream");
        }
        pixels_checked+=s.w*s.h;
    }
    return pixels_checked;
}

template<class F>
void must_reject(F reject) {
    try { reject(); }
    catch (const std::invalid_argument&) { return; }
    throw std::runtime_error("invalid BMP accepted");
}

unsigned boundary_only() {
    constexpr std::uint32_t largest=1'073'741'810u;
    constexpr std::uint32_t payload=4'294'967'240u;
    decode(ipa::capture_bmp32_header(largest,1),largest,1,payload);
    decode(ipa::capture_bmp32_header(1,largest),1,largest,payload);
    struct Dimensions { std::uint64_t w,h; };
    constexpr std::array<Dimensions,9> cases{{
        {0,1},{1,0},{0,0},{2'147'483'648ULL,1},{1,2'147'483'648ULL},
        {largest+1,1},{1,largest+1},{16'384,65'536},{0xffff'ffff'ffff'ffffULL,1}
    }};
    for (const auto s:cases) must_reject([&]{ (void)ipa::capture_bmp32_header(s.w,s.h); });
    return static_cast<unsigned>(cases.size());
}

unsigned malformed_payloads() {
    struct Bad { DXGI_FORMAT format; unsigned bytes; std::uint64_t width; };
    constexpr std::array<Bad,6> cases{{
        {DXGI_FORMAT_R8G8B8A8_UNORM,7,2},{DXGI_FORMAT_B8G8R8A8_UNORM,9,2},
        {DXGI_FORMAT_R16G16B16A16_FLOAT,15,2},{DXGI_FORMAT_R10G10B10A2_UNORM,0,2},
        {DXGI_FORMAT_UNKNOWN,8,2},{DXGI_FORMAT_R8G8B8A8_UNORM,8,1'073'741'811u}
    }};
    for (const auto bad:cases) {
        D3D12_RESOURCE_DESC d{};
        d.Width=bad.width; d.Height=1; d.Format=bad.format;
        const Bytes original(bad.bytes,0x6d);
        Bytes pixels=original;
        must_reject([&]{ (void)ipa::prepare_capture_bmp32(d,pixels); });
        require(pixels==original,"rejected export modified bytes");
    }
    return static_cast<unsigned>(cases.size());
}
} // namespace

int main(int argc,char** argv) {
    try {
        require(argc==2,"expected --expect-sse2 or --expect-scalar");
        const bool sse2=ipa::capture_preview_detail::rgb10_sse2_enabled;
        require(std::strcmp(argv[1],sse2?"--expect-sse2":"--expect-scalar")==0,"unexpected RGB10 backend");
        const auto count=golden_frames(), metadata=boundary_only(), buffers=malformed_payloads();
        require(count==162 && metadata==9 && buffers==6,"incomplete fixture");
        std::printf("frame-bmp-cpu: formats=6 shapes=5 images=30 pixels=%u exact_3x2=6\n",count);
        std::printf("frame-bmp-cpu: max_dimensions=2 rejected_metadata=%u rejected_payloads=%u unchanged_on_reject=1\n",
                    metadata,buffers);
        std::printf("frame-bmp-cpu: RGB10=%s BGR order and top-down rows; no windows, devices, or file writes\n",
                    sse2?"sse2":"scalar-lut");
        return 0;
    } catch(const std::exception& e) {
        std::fprintf(stderr,"frame-bmp-cpu failed: %s\n",e.what());
        return 1;
    }
}
