// Build with MSVC /std:c++20 /EHsc /O2 /Inative/src, media_decoder.cpp,
// mfplat.lib mfuuid.lib ole32.lib. Input: probe_codecs.py fixtures (*.bin).
#include "media_decoder.h"
#include "video_nv12.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <stdexcept>
#include <windows.h>
#include <d3d11.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <wrl/client.h>
#pragma comment(lib, "dxguid")
#pragma comment(lib, "d3d11")

using Decoder = ipa::HostVideoDecoder;
using Bytes = std::vector<uint8_t>;
using Clock = std::chrono::steady_clock;
using namespace ipa::video_nv12;

// Report DXVA and the synchronous MFT inventory independently. Neither
// one by itself establishes that a paravirtualized decoder is usable.
void inventory() {
    using Microsoft::WRL::ComPtr;
    ComPtr<ID3D11Device> d;
    ComPtr<ID3D11VideoDevice> v;
    if (SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT,
                                   nullptr, 0, D3D11_SDK_VERSION, &d, nullptr, nullptr)))
        d.As(&v);
    auto row = [&](const char* name, GUID subtype, GUID profile, DXGI_FORMAT format) {
        MFT_REGISTER_TYPE_INFO input{MFMediaType_Video, subtype};
        IMFActivate** list = nullptr;
        UINT32 n = 0;
        HRESULT hr = MFTEnumEx(MFT_CATEGORY_VIDEO_DECODER, MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT |
                              MFT_ENUM_FLAG_SORTANDFILTER, &input, nullptr, &list, &n);
        UINT opened = 0;
        for (UINT i = 0; i < n; ++i) {
            ComPtr<IMFTransform> mft;
            if (SUCCEEDED(list[i]->ActivateObject(IID_PPV_ARGS(&mft)))) ++opened;
            list[i]->Release();
        }
        CoTaskMemFree(list);
        std::printf("%s MFT hr=%08lx opened=%u/%u", name, hr, opened, n);
        if (v && profile != GUID_NULL) for (UINT h : {1080u,2160u}) {
            D3D11_VIDEO_DECODER_DESC desc{profile,h*16/9,h,format};
            UINT count = 0;
            HRESULT cfg = v->GetVideoDecoderConfigCount(&desc, &count);
            std::printf(" %up cfg=%u hr=%08lx",h,count,cfg);
        }
        std::puts("");
    };
    row("avc1",MFVideoFormat_H264,D3D11_DECODER_PROFILE_H264_VLD_NOFGT,DXGI_FORMAT_NV12);
    row("hevc8",MFVideoFormat_HEVC,D3D11_DECODER_PROFILE_HEVC_VLD_MAIN,DXGI_FORMAT_NV12);
    row("hevc10",MFVideoFormat_HEVC,D3D11_DECODER_PROFILE_HEVC_VLD_MAIN10,DXGI_FORMAT_P010);
    row("av1-8",MFVideoFormat_AV1,D3D11_DECODER_PROFILE_AV1_VLD_PROFILE0,DXGI_FORMAT_NV12);
    row("av1-10",MFVideoFormat_AV1,D3D11_DECODER_PROFILE_AV1_VLD_PROFILE0,DXGI_FORMAT_P010);
    row("vp9",MFVideoFormat_VP90,D3D11_DECODER_PROFILE_VP9_VLD_PROFILE0,DXGI_FORMAT_NV12);
    row("mp4v",MFVideoFormat_MP4V,GUID_NULL,DXGI_FORMAT_UNKNOWN);
}

struct Movie {
    uint32_t width, height;
    Bytes config;
    std::vector<Bytes> samples;
    explicit Movie(const char* file) {
        std::ifstream in(file, std::ios::binary);
        in.exceptions(std::ios::badbit | std::ios::failbit);
        const auto word = [&] {
            uint32_t value;
            in.read(reinterpret_cast<char*>(&value), sizeof value);
            return value;
        };
        const auto data = [&] {
            Bytes b(word());
            in.read(reinterpret_cast<char*>(b.data()), b.size());
            return b;
        };
        width = word();
        height = word();
        const auto count = word();
        config = data();
        for (uint32_t i = 0; i < count; ++i) samples.push_back(data());
    }
};

double cpu() {
    FILETIME created, exited, kernel, user;
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) throw std::runtime_error("CPU time");
    auto ticks = [](FILETIME t) { return (uint64_t(t.dwHighDateTime) << 32) | t.dwLowDateTime; };
    return (ticks(kernel) + ticks(user)) * 1e-7;
}

void bench(const Movie& m, bool direct) {
    std::string why;
    auto d = Decoder::create(0x61766331, m.config, m.width, m.height, why);
    if (!d) throw std::runtime_error(why);
    if (direct) d->allow_mapped_frames();
    uint32_t pixels = m.width * m.height;
    Planes p{{m.width,m.height,0,m.width}, {m.width/2,m.height/2,pixels,m.width}};
    Bytes pool[3];
    for (auto& s : pool) s.resize(pixels * 3 / 2);
    size_t output = 0, mapped = 0;
    const auto start = Clock::now();
    auto last = start;
    auto decode = Clock::duration::zero(), write = decode;
    const double before = cpu();
    for (size_t n = 0; n <= m.samples.size(); ++n) {
        std::vector<Decoder::Frame> frames;
        if (n == m.samples.size()) {
            if (!d->drain(frames, why)) throw std::runtime_error(why);
        } else if (!d->decode(m.samples[n].data(), m.samples[n].size(), n, frames, why))
            throw std::runtime_error(why);
        auto decoded = Clock::now();
        decode += decoded-last;
        for (auto& f : frames) {
            mapped += !!f.mapped;
            auto& s = pool[output % 3];
            if (f.key != output || f.width != m.width || f.height != m.height ||
                !ipa::video_nv12::write(f, s.data(), s.size(), p, false) ||
                s[m.width*(m.height/2)+m.width/2] != 16 + output%220 ||
                s[pixels] != 128 || s.back() != 128) {
                std::fprintf(stderr, "frame=%zu key=%lld size=%ux%u y=%u uv=%u/%u\n", output, (long long)f.key,
                    f.width, f.height, s[m.width*(m.height/2)+m.width/2], s[pixels], s.back());
                throw std::runtime_error("unexpected output");
            }
            ++output;
        }
        frames.clear();
        last = Clock::now();
        write += last-decoded;
    }
    if (output != m.samples.size()) throw std::runtime_error("missing output");
    const auto us = [&](Clock::duration t) { return std::chrono::duration<double,std::micro>(t).count()/output; };
    std::printf("%ux%u direct=%u out=%zu mapped=%zu decode=%.1f write=%.1f total=%.1f cpu=%.1f us/frame\n",
                m.width,m.height,unsigned(direct),output,mapped,us(decode),us(write),us(last-start),(cpu()-before)*1e6/output);
    std::fflush(stdout);
}

int main(int argc, char** argv) try {
    if (FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return 2;
    const auto start = Clock::now();
    auto registered = Decoder::available_codecs();
    std::printf("registry %.2f ms", std::chrono::duration<double,std::milli>(Clock::now()-start).count());
    for (auto c : registered) std::printf(" %08x", c);
    std::puts("");
    inventory();
    for (int i = 1; i < argc; ++i) {
        Movie m(argv[i]);
        for (unsigned pass = 0; pass < 8; ++pass) bench(m, pass%2);
    }
    CoUninitialize();
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "%s\n", e.what());
    return 1;
}
