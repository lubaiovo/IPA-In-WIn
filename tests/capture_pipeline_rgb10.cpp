// Composed pipeline for owned RGB10 bytes only: no runtime readback.
#include "frame_capture_rows.h"
#include "frame_capture_file_win.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {
using Bytes=std::vector<std::uint8_t>;
using Rgba=std::array<std::uint8_t,4>;
constexpr unsigned width=5, height=2, pitch=256, active=20;
constexpr std::array<std::uint32_t,10> ten{{0,1,2,3,511,512,1020,1021,1022,1023}};
constexpr std::array<Rgba,10> golden{{
    {0,1,0,0}, {0,127,128,85}, {0,128,255,170}, {1,254,0,255}, {127,255,127,0},
    {128,255,255,85}, {254,255,0,170}, {255,0,1,255}, {255,0,254,0}, {255,0,255,85}
}};

void require(bool yes,const char* reason) {
    if (!yes) throw std::runtime_error(reason);
}

Bytes read_source(const std::filesystem::path& filename) {
    std::ifstream in(filename,std::ios::binary);
    require(in.is_open(),"could not reopen a synthetic BMP after close");
    const std::istreambuf_iterator<char> begin(in),end;
    Bytes result(begin,end);
    require(!in.bad(),"could not read owned BMP bytes");
    return result;
}

Bytes packed_rgb10() {
    Bytes source(pitch+active,0xe1), reference;
    for (unsigned i=0;i<width*height;++i) {
        const auto word=ten[i] | (ten[(i+3)%ten.size()]<<10) |
            (ten[(3*i+2)%ten.size()]<<20) | (std::uint32_t(i%4)<<30);
        const unsigned at=i/width*pitch+4*(i%width);
        for (unsigned c=0;c<4;++c) {
            const auto byte=std::uint8_t(word>>(8*c));
            source[at+c]=byte;
            reference.push_back(byte);
        }
    }
    const auto layout=ipa::PackedCaptureRows::checked(width,height,4,pitch,source.size());
    Bytes result(layout.packed_bytes(),0);
    layout.copy_to(result.data(),source.data());
    require(source.size()==276 && result.size()==40 && result==reference &&
            source[active]==0xe1 && source[pitch-1]==0xe1,"padded RGB10 row copy");
    return result;
}

void verify(const std::filesystem::path& folder) {
    auto late=packed_rgb10(), early=late;
    D3D12_RESOURCE_DESC raw{};
    raw.Width=width; raw.Height=height; raw.Format=DXGI_FORMAT_R10G10B10A2_UNORM;
    auto preview=raw;

    ipa::standardize_capture_preview(preview,early);
    Bytes want_rgba;
    Bytes want_file{
        0x42,0x4d,94,0,0,0, 0,0,0,0, 54,0,0,0,
        40,0,0,0, 5,0,0,0, 0xfe,0xff,0xff,0xff, 1,0, 32,0, 0,0,0,0,
        40,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0
    };
    for (const auto c:golden) {
        want_rgba.insert(want_rgba.end(),c.begin(),c.end());
        const Rgba stored{c[2],c[1],c[0],c[3]};
        want_file.insert(want_file.end(),stored.begin(),stored.end());
    }
    require(preview.Format==DXGI_FORMAT_R8G8B8A8_UNORM && preview.Width==width &&
            preview.Height==height && early==want_rgba,"early normalize/descriptor handoff");
    const auto first=folder/"early.bmp", last=folder/"late.bmp";
    ipa::write_capture_bmp_exclusive(first,preview,early);
    ipa::write_capture_bmp_exclusive(last,raw,late);
    require(want_file.size()==94 && read_source(first)==want_file && read_source(last)==want_file,
            "early and direct files differ from independent golden");
    require(raw.Format==DXGI_FORMAT_R10G10B10A2_UNORM,"direct description changed");
    require(std::distance(std::filesystem::directory_iterator(folder),std::filesystem::directory_iterator{})==2,
            "pipeline wrote files outside its two owned names");
}
} // namespace

int wmain(int argc,wchar_t** argv) {
    try {
        require(argc==3,"pass the backend flag and new owned s324 output folder");
        const bool sse2=ipa::capture_preview_detail::rgb10_sse2_enabled;
        require(std::wstring_view(argv[1])==(sse2?L"--expect-sse2":L"--expect-scalar"),"wrong RGB10 backend");
        const std::filesystem::path folder(argv[2]);
        require(folder.is_absolute() &&
                folder.filename()==(sse2?L"s324-owned-sse2":L"s324-owned-scalar-lut") &&
                std::filesystem::is_directory(folder) && std::filesystem::is_empty(folder),
                "select a fresh owned pipeline directory");
        verify(folder);
        std::printf("capture-pipeline-cpu: RGB10=%s padded=276 packed=40 pixels=10 early_late_equal=1 exact_bmp_bytes=94\n",
                    sse2?"sse2":"scalar-lut");
        return 0;
    } catch(const std::exception& error) {
        std::fprintf(stderr,"capture-pipeline-cpu failed: %s\n",error.what());
        return 1;
    }
}
