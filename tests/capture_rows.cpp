// Exact CPU-only row packing over self-authored byte arrays.
#include "frame_capture_rows.h"
#include "frame_capture_bmp.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <vector>

namespace {
using Bytes=std::vector<std::uint8_t>;

void require(bool yes,const char* reason) {
    if (!yes) throw std::runtime_error(reason);
}

void raw_rows(unsigned w,unsigned h,unsigned bytes,unsigned pitch,unsigned length) {
    const auto plan=ipa::PackedCaptureRows::checked(w,h,bytes,pitch,length);
    const unsigned row=w*bytes, total=row*h;
    require(plan.packed_bytes()==total,"wrong packed row size");
    Bytes expected(total), source(length,0xe9), dest(total+2,0x7e);
    for (unsigned y=0;y<h;++y) for (unsigned x=0;x<row;++x) {
        const auto value=std::uint8_t((43*y+13*x+5)%191);
        expected[y*row+x]=value;
        source[y*pitch+x]=value;
    }
    const auto original=source;
    plan.copy_to(dest.data()+1,source.data());
    require(dest.front()==0x7e && dest.back()==0x7e && source==original &&
            std::equal(expected.begin(),expected.end(),dest.begin()+1),"padding or neighboring bytes leaked");
}

void pitched_fp16_to_bmp() {
    constexpr unsigned w=3,h=3,pitch=256,row=w*8;
    constexpr auto bytes=(h-1)*pitch+row;
    constexpr std::array<std::uint16_t,4> words{0,0x3c00,0x3800,0x3400};
    constexpr std::array<std::array<unsigned,4>,9> rgba{{
        {1,0,0,1}, {0,2,0,2}, {3,0,1,0}, {2,1,0,3}, {0,3,2,2},
        {1,0,3,1}, {3,1,2,0}, {2,3,0,1}, {0,2,1,3}
    }};
    Bytes expected_raw, source(bytes,0xdd);
    for (unsigned i=0;i<w*h;++i) for (unsigned c=0;c<4;++c) {
        const auto word=words[rgba[i][c]];
        const unsigned at=i/w*pitch+(i%w)*8+c*2;
        source[at]=std::uint8_t(word);
        source[at+1]=std::uint8_t(word>>8);
        expected_raw.push_back(std::uint8_t(word));
        expected_raw.push_back(std::uint8_t(word>>8));
    }
    const auto p=ipa::PackedCaptureRows::checked(w,h,8,pitch,source.size());
    Bytes preview(p.packed_bytes(),0x77);
    p.copy_to(preview.data(),source.data());
    require(bytes==536 && preview.size()==72 && preview==expected_raw,"FP16 row pitch/padding");
    D3D12_RESOURCE_DESC d{};
    d.Width=w; d.Height=h; d.Format=DXGI_FORMAT_R16G16B16A16_FLOAT;
    const auto b=ipa::prepare_capture_bmp32(d,preview);
    Bytes actual(b.bytes.begin(),b.bytes.end());
    actual.insert(actual.end(),preview.begin(),preview.end());
    const Bytes golden{
        // "BM", 90-byte file, offset 54, DIB header, negative three rows.
        0x42,0x4d,90,0,0,0, 0,0,0,0, 54,0,0,0,
        40,0,0,0, 3,0,0,0, 0xfd,0xff,0xff,0xff, 1,0, 32,0, 0,0,0,0,
        36,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,
        // BGR plus unchanged per-pixel alpha code; not a decoder promise.
        0,0,255,255, 0,188,0,128, 255,0,137,0,
        0,255,188,64, 188,137,0,128, 137,0,255,255,
        188,255,137,0, 0,137,188,255, 255,188,0,64
    };
    require(b.image_bytes==36 && actual.size()==90 && actual==golden,"pitched FP16 -> exact top-down BMP");
    require(source[row]==0xdd && source[pitch+row]==0xdd && source.back()==0x34,"source including padding stayed intact");
}

unsigned invalid_layouts() {
    struct Bad { std::uint64_t w,h; std::size_t bytes; std::uint64_t pitch,size,offset; };
    constexpr auto huge=(std::numeric_limits<std::uint64_t>::max)();
    constexpr std::array<Bad,10> inputs{{
        {0,1,4,8,8,0},{1,0,4,8,8,0},{1,1,0,8,8,0},{3,3,8,23,536,0},
        {3,3,8,256,535,0},{3,1,8,256,23,0},{huge,1,8,256,536,0},
        {2,huge,8,256,536,0},{3,2,8,huge,536,0},{3,3,8,256,536,1}
    }};
    unsigned rejected=0;
    for (const auto s:inputs) {
        try { (void)ipa::PackedCaptureRows::checked(s.w,s.h,s.bytes,s.pitch,s.size,s.offset); }
        catch (const std::invalid_argument&) { ++rejected; continue; }
        throw std::runtime_error("invalid capture layout accepted");
    }
    return rejected;
}
} // namespace

int main() {
    try {
        raw_rows(1,1,4,256,4);     // no padding present at all
        raw_rows(4,3,4,16,48);     // contiguous
        raw_rows(4,3,4,256,528);   // no last-row tail
        raw_rows(4,3,4,256,768);   // reusable mapped extent can be larger
        pitched_fp16_to_bmp();
        const auto rejected=invalid_layouts();
        require(rejected==10,"incomplete rejection cases");
        std::puts("capture-rows-cpu: raw_cases=4 exact_short_last_row=3 fp16_source=536 packed=72 bmp=90 bmp_exact=1");
        std::printf("capture-rows-cpu: rejected=%u source_and_destination_guards=1; no windows, hardware or files\n",rejected);
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr,"capture-rows-cpu failed: %s\n",e.what());
        return 1;
    }
}
