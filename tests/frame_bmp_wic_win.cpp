// s338: fixed Microsoft WIC interoperability, only two archived self-authored bitmaps.
// No input paths, device interfaces, display interfaces, codec discovery, or output files.
#include <windows.h>
#include <objbase.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstddef>
#include <cstdint>
#include <span>
#include <cmath>
#include <vector>

#ifdef IPA_OWNED_RGB10_WIC_FIXTURE
#include "frame_capture_rows.h"
#include "frame_capture_file_win.h"
#include <fstream>
#include <iterator>
#include <set>
#include <string_view>
#endif

using Microsoft::WRL::ComPtr;

// Archive bytes are pinned and copied, while the BGR goldens below come from
// the source fixture color literals. Do not generate the goldens from these BMPs.
// .build/reports/s321-capture-exclusive-bmp-file/s321-author-fixtures/generated.bmp
// SHA-256 042d2ded59e4abb19efd43d41f90c96c3239d5067f06208ea9b3de1ae2a86403
static constexpr std::array<BYTE, 70> kSmallBmp{
    0x42, 0x4D, 0x46, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x36, 0x00,
    0x00, 0x00, 0x28, 0x00, 0x00, 0x00, 0x02, 0x00, 0x00, 0x00, 0xFE, 0xFF,
    0xFF, 0xFF, 0x01, 0x00, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xC9, 0x80,
    0x11, 0x09, 0x51, 0xEF, 0x05, 0x1B, 0x2C, 0xFA, 0x84, 0x78,
};

// .build/reports/s334-owned-astc-hdr-bmp/s334-owned-hdr/hdr-owned.bmp
// SHA-256 5b784966bb73967d321498abc7e613000e3abc998336d98b3b42e18d335efe82
static constexpr std::array<BYTE, 194> kHdrBmp{
    0x42, 0x4D, 0xC2, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x36, 0x00,
    0x00, 0x00, 0x28, 0x00, 0x00, 0x00, 0x07, 0x00, 0x00, 0x00, 0xFB, 0xFF,
    0xFF, 0xFF, 0x01, 0x00, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x8C, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x89, 0xBC, 0xFF, 0x80, 0x89, 0xBC,
    0xFF, 0x80, 0x89, 0xBC, 0xFF, 0x80, 0x89, 0xBC, 0xFF, 0x80, 0xFF, 0xFF,
    0x00, 0x40, 0xFF, 0xFF, 0x00, 0x40, 0xFF, 0xFF, 0x00, 0x40, 0x89, 0xBC,
    0xFF, 0x80, 0x89, 0xBC, 0xFF, 0x80, 0x89, 0xBC, 0xFF, 0x80, 0x89, 0xBC,
    0xFF, 0x80, 0xFF, 0xFF, 0x00, 0x40, 0xFF, 0xFF, 0x00, 0x40, 0xFF, 0xFF,
    0x00, 0x40, 0x89, 0xBC, 0xFF, 0x80, 0x89, 0xBC, 0xFF, 0x80, 0x89, 0xBC,
    0xFF, 0x80, 0x89, 0xBC, 0xFF, 0x80, 0xFF, 0xFF, 0x00, 0x40, 0xFF, 0xFF,
    0x00, 0x40, 0xFF, 0xFF, 0x00, 0x40, 0x89, 0xBC, 0xFF, 0x80, 0x89, 0xBC,
    0xFF, 0x80, 0x89, 0xBC, 0xFF, 0x80, 0x89, 0xBC, 0xFF, 0x80, 0xFF, 0xFF,
    0x00, 0x40, 0xFF, 0xFF, 0x00, 0x40, 0xFF, 0xFF, 0x00, 0x40, 0xFF, 0x00,
    0x89, 0x00, 0xFF, 0x00, 0x89, 0x00, 0xFF, 0x00, 0x89, 0x00, 0xFF, 0x00,
    0x89, 0x00, 0xFF, 0xBC, 0x00, 0xFF, 0xFF, 0xBC, 0x00, 0xFF, 0xFF, 0xBC,
    0x00, 0xFF,
};

namespace {
using Bgr = std::array<BYTE, 3>;
constexpr Bgr a{0x89, 0xBC, 0xFF}, b{0xFF, 0xFF, 0x00};
constexpr Bgr c{0xFF, 0x00, 0x89}, d{0xFF, 0xBC, 0x00};
constexpr std::array<BYTE, 12> kSmallBgr{
    0x00, 0x00, 0xFF, 0xC9, 0x80, 0x11,
    0x51, 0xEF, 0x05, 0x2C, 0xFA, 0x84,
};
constexpr std::array<BYTE, 12> kSmallBottomUpBgr{
    0x51, 0xEF, 0x05, 0x2C, 0xFA, 0x84,
    0x00, 0x00, 0xFF, 0xC9, 0x80, 0x11,
};
constexpr auto kHdrBgr = [] {
    std::array<BYTE, 105> result{};
    for (size_t y = 0; y != 5; ++y) {
        for (size_t x = 0; x != 7; ++x) {
            const auto& pixel = y == 4 ? (x < 4 ? c : d) : (x < 4 ? a : b);
            for (size_t channel = 0; channel != 3; ++channel) {
                result[(y * 7 + x) * 3 + channel] = pixel[channel];
            }
        }
    }
    return result;
}();
constexpr std::array<BYTE, 18> kHdrCropBgr{
    0x89, 0xBC, 0xFF, 0xFF, 0xFF, 0x00, 0xFF, 0xFF, 0x00,
    0xFF, 0x00, 0x89, 0xFF, 0xBC, 0x00, 0xFF, 0xBC, 0x00,
};

bool check_hr(const char* label, const char* action, HRESULT hr) {
    if (SUCCEEDED(hr)) return true;
    std::fprintf(stderr, "%s: %s failed hr=0x%08lX\n", label, action, static_cast<unsigned long>(hr));
    return false;
}

bool check(const char* label, const char* message, bool ok) {
    if (!ok) std::fprintf(stderr, "%s: %s\n", label, message);
    return ok;
}

bool copy_exact(const char* label, IWICBitmapSource* image, const WICRect* rect,
                UINT row_bytes, UINT height, UINT stride, std::span<const BYTE> expected) {
    constexpr BYTE kCanary = 0xA5;
    const auto extent = std::uint64_t(stride) * height;
    if (!check(label, "bad owned output geometry", stride >= row_bytes &&
               expected.size() == std::uint64_t(row_bytes) * height && extent <= 8*1024*1024)) return false;
    const auto size = static_cast<UINT>(extent);
    std::vector<BYTE> pixels(size+2,kCanary);
    BYTE* dst = pixels.data() + 1;
    if (!check_hr(label, "CopyPixels", image->CopyPixels(rect, stride, size, dst))) return false;
    if (!check(label, "output fence changed", pixels.front() == kCanary && dst[size] == kCanary)) return false;
    for (UINT y = 0; y < height; ++y) {
        const BYTE* row = dst + y * stride;
        const auto wanted = expected.subspan(y * row_bytes, row_bytes);
        const auto mismatch = std::mismatch(wanted.begin(), wanted.end(), row);
        if (mismatch.first != wanted.end()) {
            std::fprintf(stderr, "%s: BGR mismatch row=%u byte=%zu stride=%u (expected %u, got %u)\n",
                         label, y, static_cast<size_t>(mismatch.first - wanted.begin()), stride,
                         static_cast<unsigned>(*mismatch.first), static_cast<unsigned>(*mismatch.second));
            return false;
        }
        if (!check(label, "stride padding changed",
            std::all_of(row + row_bytes, row + stride, [](BYTE x) { return x == kCanary; }))) return false;
    }
    return true;
}

bool probe(const char* label, std::span<const BYTE> bytes, UINT width, UINT height,
           std::span<const BYTE> bgr, bool crop = false) {
    ComPtr<IStream> stream;
    if (!check_hr(label, "CreateStreamOnHGlobal", CreateStreamOnHGlobal(nullptr, TRUE, stream.GetAddressOf())))
        return false;
    ULONG written = 0;
    if (!check_hr(label, "stream Write", stream->Write(bytes.data(), static_cast<ULONG>(bytes.size()), &written)) ||
        !check(label, "short stream write", written == bytes.size()) ||
        !check_hr(label, "stream Seek", stream->Seek(LARGE_INTEGER{}, STREAM_SEEK_SET, nullptr))) return false;

    ComPtr<IWICBitmapDecoder> decoder;
    if (!check_hr(label, "fixed BMP CoCreateInstance",
                  CoCreateInstance(CLSID_WICBmpDecoder, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_PPV_ARGS(decoder.GetAddressOf()))) ||
        !check_hr(label, "decoder Initialize", decoder->Initialize(stream.Get(), WICDecodeMetadataCacheOnLoad))) return false;

    GUID container{};
    UINT frames = 0, actual_w = 0, actual_h = 0;
    ComPtr<IWICBitmapFrameDecode> frame;
    WICPixelFormatGUID fmt{};
    if (!check_hr(label, "GetContainerFormat", decoder->GetContainerFormat(&container)) ||
        !check(label, "not a BMP container", IsEqualGUID(container, GUID_ContainerFormatBmp) != FALSE) ||
        !check_hr(label, "GetFrameCount", decoder->GetFrameCount(&frames)) ||
        !check(label, "expected a single frame", frames == 1) ||
        !check_hr(label, "GetFrame", decoder->GetFrame(0, frame.GetAddressOf())) ||
        !check_hr(label, "GetSize", frame->GetSize(&actual_w, &actual_h)) ||
        !check(label, "wrong frame geometry", actual_w == width && actual_h == height) ||
        !check_hr(label, "GetPixelFormat", frame->GetPixelFormat(&fmt))) return false;

    ComPtr<IWICFormatConverter> converter;
    BOOL convertible = FALSE;
    if (!check_hr(label, "fixed converter CoCreateInstance",
                  CoCreateInstance(CLSID_WICDefaultFormatConverter, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_PPV_ARGS(converter.GetAddressOf()))) ||
        !check_hr(label, "CanConvert to BGR24", converter->CanConvert(fmt, GUID_WICPixelFormat24bppBGR, &convertible)) ||
        !check(label, "cannot convert to BGR24", convertible != FALSE) ||
        !check_hr(label, "converter Initialize",
                  converter->Initialize(frame.Get(), GUID_WICPixelFormat24bppBGR, WICBitmapDitherTypeNone,
                                        nullptr, 0.0, WICBitmapPaletteTypeCustom))) return false;

    WICPixelFormatGUID converted{};
    if (!check_hr(label, "converted GetPixelFormat", converter->GetPixelFormat(&converted)) ||
        !check(label, "conversion not BGR24", IsEqualGUID(converted, GUID_WICPixelFormat24bppBGR) != FALSE))
        return false;
    const UINT stride = width * 3, padded = (stride + 3) & ~3u;
    if (!copy_exact(label, converter.Get(), nullptr, stride, height, stride, bgr) ||
        !copy_exact(label, converter.Get(), nullptr, stride, height, padded, bgr)) return false;
    if (crop) {
        const WICRect rect{3, 3, 3, 2};
        if (!copy_exact("hdr-owned-crop", converter.Get(), &rect, 9, 2, 12, kHdrCropBgr)) return false;
        std::puts("owned-wic-bmp: fixture=hdr-owned-crop rect=3,3,3,2 bgr_bytes=18 stride=12");
    }
    const char* source_format = IsEqualGUID(fmt, GUID_WICPixelFormat32bppBGR) ? "bgr32" :
                                IsEqualGUID(fmt, GUID_WICPixelFormat32bppBGRA) ? "bgra32" :
                                IsEqualGUID(fmt, GUID_WICPixelFormat24bppBGR) ? "bgr24" : "other";
    std::printf("owned-wic-bmp: fixture=%s frames=%u width=%u height=%u bgr_bytes=%zu tight=%u padded=%u source=%s\n",
                label, frames, actual_w, actual_h, bgr.size(), stride, padded, source_format);
    return true;
}
} // namespace

#ifndef IPA_OWNED_RGB10_WIC_FIXTURE
int main() {
    if (!check_hr("owned-wic-bmp", "CoInitializeEx", CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return 1;
    auto bottom_up = kSmallBmp;
    static_assert(kSmallBmp[22] == 0xFE && kSmallBmp[23] == 0xFF && kSmallBmp[24] == 0xFF && kSmallBmp[25] == 0xFF);
    bottom_up[22] = 2;
    bottom_up[23] = bottom_up[24] = bottom_up[25] = 0;
    const bool ok = probe("capture-owned", kSmallBmp, 2, 2, kSmallBgr) &&
                    probe("hdr-owned", kHdrBmp, 7, 5, kHdrBgr, true) &&
                    probe("bottom-up-control", bottom_up, 2, 2, kSmallBottomUpBgr);
    CoUninitialize();
    if (!ok) return 1;
    std::puts("owned-wic-bmp: archived=2 orientation_controls=1 padded_copies=4 pixel_copies=7 external_input=0");
    return 0;
}
#endif

#ifdef IPA_OWNED_RGB10_WIC_FIXTURE
namespace {
using Bytes = std::vector<BYTE>;
using Path = std::filesystem::path;
constexpr unsigned kWidth = 5, kHeight = 3, kPitch = 256, kRow = kWidth * 4;

struct Rgb10 { uint32_t r, g, b; };
constexpr std::array<Rgb10, 15> kRawCodes{{
    {0,512,1023}, {2,511,3}, {1020,3,1021}, {511,1023,512}, {1023,1,0},
    {128,127,129}, {256,768,1022}, {767,1023,1020}, {3,2,1}, {512,1021,511},
    {1,128,256}, {1022,767,256}, {511,0,1023}, {3,1020,2}, {1021,512,128},
}};
// Independent rounded numeric goldens, enumerated from kRawCodes and not from the BMP.
constexpr std::array<BYTE, 45> kGeneratedBgr{
    255,128,0, 1,127,0, 255,1,254, 128,255,127, 0,0,255,
    32,32,32, 255,191,64, 254,255,191, 0,0,1, 127,255,128,
    64,32,0, 64,191,255, 255,0,127, 0,254,1, 32,128,255,
};

void require(bool yes, const char* why) {
    if (!yes) throw std::runtime_error(why);
}

Bytes owned_bytes(const Path& p) {
    std::ifstream in(p, std::ios::binary);
    require(in.is_open(), "could not reopen owned output");
    const std::istreambuf_iterator<char> start(in), end;
    Bytes bytes(start,end);
    require(!in.bad(), "could not read owned bytes");
    return bytes;
}

Bytes raw_packed() {
    Bytes source(kPitch*(kHeight-1)+kRow, 0xA7), expected;
    for (std::size_t i = 0; i < kRawCodes.size(); ++i) {
        const auto terms = kRawCodes[i];
        const uint32_t word = terms.r | (terms.g << 10) | (terms.b << 20) | (uint32_t(i % 4) << 30);
        const auto pos = (i / kWidth) * kPitch + 4 * (i % kWidth);
        for (unsigned j = 0; j < 4; ++j) {
            const auto octet = static_cast<BYTE>(word >> (8*j));
            source[pos+j] = octet;
            expected.push_back(octet);
        }
    }
    const auto before = source;
    const auto layout = ipa::PackedCaptureRows::checked(kWidth,kHeight,4,kPitch,source.size());
    Bytes result(layout.packed_bytes(),0x50);
    layout.copy_to(result.data(),source.data());
    require(source.size()==532 && result.size()==60 && before==source && result==expected,
            "active RGB10 rows not packed exactly");
    return result;
}

Bytes expected_bmp() {
    Bytes result{
        0x42,0x4D,114,0,0,0, 0,0,0,0, 54,0,0,0,
        40,0,0,0, 5,0,0,0, 0xFD,0xFF,0xFF,0xFF, 1,0, 32,0, 0,0,0,0,
        60,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0, 0,0,0,0,
    };
    for (std::size_t i = 0; i < kRawCodes.size(); ++i) {
        for (unsigned c = 0; c != 3; ++c) result.push_back(kGeneratedBgr[i*3+c]);
        result.push_back(static_cast<BYTE>((i%4)*85));
    }
    return result;
}

// Multiple normal owned layouts: narrow/top-down, long single row, portrait,
// landscape, odd RGB10 tails and scRGB half. No D3D resources or windows.
enum class MatrixFormat { rgba, bgra, rgb10, half };

struct MatrixCase {
    const char* label;
    UINT width, height, pitch;
    MatrixFormat kind;
    DXGI_FORMAT format;
};

constexpr std::array<MatrixCase,7> kMatrix{{
    {"rgba-column", 1,31,256,MatrixFormat::rgba,DXGI_FORMAT_R8G8B8A8_UNORM},
    {"bgra-tight-single-row", 256,1,1024,MatrixFormat::bgra,DXGI_FORMAT_B8G8R8A8_UNORM},
    {"rgba-portrait-srgb", 390,844,1792,MatrixFormat::rgba,DXGI_FORMAT_R8G8B8A8_UNORM_SRGB},
    {"bgra-landscape-srgb", 844,390,3584,MatrixFormat::bgra,DXGI_FORMAT_B8G8R8A8_UNORM_SRGB},
    {"rgb10-odd-tail", 127,65,512,MatrixFormat::rgb10,DXGI_FORMAT_R10G10B10A2_UNORM},
    {"rgb10-wide-odd", 641,360,2816,MatrixFormat::rgb10,DXGI_FORMAT_R10G10B10A2_UNORM},
    {"half-odd", 257,129,2304,MatrixFormat::half,DXGI_FORMAT_R16G16B16A16_FLOAT},
}};

struct MatrixPixels { Bytes packed, expected_bgrx, expected_bgr; };

MatrixPixels make_matrix_pixels(const MatrixCase& item) {
    const auto pixel_bytes = item.kind==MatrixFormat::half ? 8u : 4u;
    const auto row = item.width * pixel_bytes;
    // Last row ends exactly at its final active byte. Padding is never read into
    // the BMP and deliberately differs from all flat/reset fill values.
    Bytes source(std::size_t(item.pitch)*(item.height-1)+row,0xCA), expected_packed;
    MatrixPixels result;
    const auto count = std::size_t(item.width)*item.height;
    expected_packed.reserve(count*pixel_bytes);
    result.expected_bgrx.reserve(count*4);
    result.expected_bgr.reserve(count*3);

    constexpr std::array<std::uint16_t,7> half_bits{0x0000,0x3400,0x3800,0x3A00,0x3C00,0x3E00,0xB400};
    // Linear values 0, .25, .5, .75, 1, 1.5 and -.25: sRGB rounding for
    // color, and ordinary linear rounding for alpha, both saturating.
    static constexpr std::array<BYTE,7> half_rgb{0,137,188,225,255,255,0};
    static constexpr std::array<BYTE,7> half_alpha{0,64,128,191,255,255,0};
    const auto ten_to_byte=[](UINT code) { return static_cast<BYTE>(std::lround(double(code)*255.0/1023.0)); };

    for (UINT y=0;y<item.height;++y) {
        for (UINT x=0;x<item.width;++x) {
            BYTE* dst = source.data()+std::size_t(y)*item.pitch+x*pixel_bytes;
            std::array<BYTE,4> rgba{};
            if (item.kind==MatrixFormat::rgba || item.kind==MatrixFormat::bgra) {
                rgba = {BYTE(17*x+31*y+73),BYTE(7*x+19*y+17),BYTE(23*x+13*y+211),BYTE(5*x+59*y+23)};
                if (item.kind==MatrixFormat::rgba) {
                    std::copy(rgba.begin(),rgba.end(),dst);
                } else {
                    dst[0]=rgba[2]; dst[1]=rgba[1]; dst[2]=rgba[0]; dst[3]=rgba[3];
                }
            } else if (item.kind==MatrixFormat::rgb10) {
                const UINT r=(29*x+31*y+512)%1024, g=(3*x+13*y+1021)%1024, b=(17*x+43*y+3)%1024, a=(x+3*y)%4;
                const std::uint32_t v=r + 1024u*g + 1048576u*b + 1073741824u*a;
                for (unsigned byte=0;byte<4;++byte) dst[byte]=BYTE(v>>(byte*8));
                rgba={ten_to_byte(r),ten_to_byte(g),ten_to_byte(b),BYTE(a*85)};
            } else {
                for (unsigned c=0;c<4;++c) {
                    const auto code = (x+3*y+2*c)%half_bits.size();
                    dst[2*c]=BYTE(half_bits[code]);
                    dst[2*c+1]=BYTE(half_bits[code]>>8);
                    rgba[c] = c==3 ? half_alpha[code] : half_rgb[code];
                }
            }
            expected_packed.insert(expected_packed.end(),dst,dst+pixel_bytes);
            const std::array<BYTE,4> bgrx{rgba[2],rgba[1],rgba[0],rgba[3]};
            result.expected_bgrx.insert(result.expected_bgrx.end(),bgrx.begin(),bgrx.end());
            result.expected_bgr.insert(result.expected_bgr.end(),bgrx.begin(),bgrx.begin()+3);
        }
    }

    const Bytes untouched = source;
    const auto layout=ipa::PackedCaptureRows::checked(item.width,item.height,pixel_bytes,item.pitch,source.size());
    result.packed.resize(layout.packed_bytes());
    layout.copy_to(result.packed.data(),source.data());
    require(result.packed==expected_packed && source==untouched,"normal pitched rows failed to match packed reference");
    return result;
}

std::uint32_t get_le32(const Bytes& bytes,std::size_t at) {
    return std::uint32_t(bytes[at]) + (std::uint32_t(bytes[at+1])<<8) +
           (std::uint32_t(bytes[at+2])<<16) + (std::uint32_t(bytes[at+3])<<24);
}

void matrix_roundtrip(const Path& dir) {
    size_t pixels=0;
    for (const auto& item : kMatrix) {
        auto sample = make_matrix_pixels(item);
        auto early = sample.packed;
        D3D12_RESOURCE_DESC desc{};
        desc.Width=item.width; desc.Height=item.height; desc.Format=item.format;
        auto early_desc=desc;
        ipa::standardize_capture_preview(early_desc,early);
        const auto first=dir/(std::string(item.label)+"-early.bmp");
        const auto second=dir/(std::string(item.label)+"-direct.bmp");
        ipa::write_capture_bmp_exclusive(first,early_desc,early);
        ipa::write_capture_bmp_exclusive(second,desc,sample.packed);

        const auto one=owned_bytes(first), two=owned_bytes(second);
        require(one==two && one.size()==54+sample.expected_bgrx.size(),"early/direct BMP differs in bytes or length");
        require(one[0]=='B' && one[1]=='M' && get_le32(one,2)==one.size() &&
                    get_le32(one,10)==54 && get_le32(one,14)==40 &&
                    get_le32(one,18)==item.width && get_le32(one,22)==std::uint32_t(0)-item.height &&
                    one[26]==1 && one[27]==0 && one[28]==32 && one[29]==0 && get_le32(one,30)==0 &&
                    get_le32(one,34)==sample.expected_bgrx.size(),
                "normal BMP header changed");
        require(std::equal(sample.expected_bgrx.begin(),sample.expected_bgrx.end(),one.begin()+54),
                "normal BMP high byte, channel order or row order differs");
        require(probe(item.label,one,item.width,item.height,sample.expected_bgr) &&
                    probe(item.label,two,item.width,item.height,sample.expected_bgr),
                "WIC could not read normal generated BMPs exactly");
        pixels+=std::size_t(item.width)*item.height;
    }
    require(std::distance(std::filesystem::directory_iterator(dir),std::filesystem::directory_iterator{})==
                2*std::ptrdiff_t(kMatrix.size()),"unexpected normal matrix output count");
    std::printf("owned-wic-bmp-matrix: cases=%zu files=%zu wic_reads=%zu pixels_per_path=%zu checked_bgr_bytes=%zu external_input=0\n",
                kMatrix.size(),2*kMatrix.size(),2*kMatrix.size(),pixels,12*pixels);
}

void roundtrip(const Path& dir) {
    const auto occupied = dir/L"occupied.bmp", early_path = dir/L"early.bmp", direct_path = dir/L"direct.bmp";
    Bytes seed{13,37,179,255};
    D3D12_RESOURCE_DESC seed_desc{};
    seed_desc.Width = seed_desc.Height = 1;
    seed_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    ipa::write_capture_bmp_exclusive(occupied,seed_desc,seed);
    const auto seed_bytes = owned_bytes(occupied);
    require(seed_bytes.size()==58 && seed_bytes[54]==179 && seed_bytes[56]==13,"wrong owned collision seed");

    auto raw = raw_packed(), early = raw;
    const auto original = raw;
    D3D12_RESOURCE_DESC direct_desc{};
    direct_desc.Width = kWidth;
    direct_desc.Height = kHeight;
    direct_desc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    auto early_desc = direct_desc;
    ipa::standardize_capture_preview(early_desc,early);
    require(early_desc.Format==DXGI_FORMAT_R8G8B8A8_UNORM,"early descriptor not standardized");
    ipa::write_capture_bmp_exclusive(early_path,early_desc,early);

    bool collision = false;
    try {
        ipa::write_capture_bmp_exclusive(occupied,direct_desc,raw);
    } catch (const std::runtime_error& error) {
        collision = std::string(error.what()) ==
            "cannot create new capture BMP, Windows error " + std::to_string(ERROR_FILE_EXISTS);
    }
    require(collision && raw == original && owned_bytes(occupied)==seed_bytes,"collision damaged owned RGB10 input");
    ipa::write_capture_bmp_exclusive(direct_path,direct_desc,raw);

    const auto early_file = owned_bytes(early_path), direct_file = owned_bytes(direct_path), want = expected_bmp();
    require(want.size()==114 && early_file==want && direct_file==want && owned_bytes(occupied)==seed_bytes,
            "new file did not match independent RGB10 BMP bytes");
    std::set<Path> entries;
    for (const auto& entry : std::filesystem::directory_iterator(dir)) entries.insert(entry.path().filename());
    require(entries==std::set<Path>{L"early.bmp",L"direct.bmp",L"occupied.bmp"},"unexpected artifact path");

    // Only newly-written, exact owned bytes reach the fixed in-process codec.
    require(probe("rgb10-early-owned",early_file,kWidth,kHeight,kGeneratedBgr),"WIC rejected early owned bytes");
    require(probe("rgb10-direct-retry-owned",direct_file,kWidth,kHeight,kGeneratedBgr),"WIC rejected direct owned bytes");
}
} // namespace

int wmain(int argc, wchar_t** argv) {
    constexpr bool sse2 = ipa::capture_preview_detail::rgb10_sse2_enabled;
    const char* mode = sse2 ? "sse2" : "scalar-lut";
    try {
        const bool matrix = argc==4 && std::wstring_view(argv[3])==L"--dimension-matrix";
        require(argc==3 || matrix,"expected explicit variant and fresh owned fixture directory");
        require(std::wstring_view(argv[1])==(sse2 ? L"--expect-sse2" : L"--expect-scalar"),"wrong RGB10 backend");
        const Path dir(argv[2]);
        const DWORD attrib = GetFileAttributesW(dir.c_str());
        require(dir.is_absolute() && dir.filename()==(matrix ? (sse2 ? L"owned-bmp-matrix-sse2" : L"owned-bmp-matrix-scalar") :
                                          (sse2 ? L"s343-owned-sse2" : L"s343-owned-scalar-lut")) &&
                attrib!=INVALID_FILE_ATTRIBUTES && (attrib&FILE_ATTRIBUTE_DIRECTORY) &&
                !(attrib&FILE_ATTRIBUTE_REPARSE_POINT) && std::filesystem::is_empty(dir),"invalid owned fixture folder");
        const auto hr = CoInitializeEx(nullptr,COINIT_MULTITHREADED);
        if (!check_hr("owned-rgb10-wic","CoInitializeEx",hr)) return 1;
        try {
            if (matrix)
                matrix_roundtrip(dir);
            else
                roundtrip(dir);
        } catch (...) {
            CoUninitialize();
            throw;
        }
        CoUninitialize();
        if (matrix)
            return 0;
        std::printf("owned-rgb10-wic: RGB10=%s pitched=532 packed=60 exact_files=2 bmp_bytes=114 preserved_collision=1\n",mode);
        std::puts("owned-rgb10-wic: reread=2 wic_decoded=2 bgr_bytes_each=45 tight_stride=15 padded_stride=16 external_input=0");
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr,"owned-rgb10-wic failed: %s\n",error.what());
        return 1;
    }
}
#endif
