// The BC7 blocks of bc7_encode.cpp, decoded by Direct3D (WARP): each way to share out the texels, plain colours, edges of
// transparent pictures, and pictures whose sides are no multiple of four. With a file of ASTC pictures: quality and time.
#include "bc7_encode.h"
#include "astc.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d11.h>
#include <d3dcompiler.h>
#include <random>
#include <vector>
#include <wrl/client.h>
using Microsoft::WRL::ComPtr;

static ComPtr<ID3D11Device> device;
static ComPtr<ID3D11DeviceContext> context;
static ComPtr<ID3D11ComputeShader> shader;
static void check(HRESULT hr, const char* what) { if (FAILED(hr)) { std::printf("%s 0x%08lx\n", what, hr); std::exit(3); } }

static void open() {
    check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &device, nullptr, &context), "device");
    const char* source = "Texture2D<float4> t; RWByteAddressBuffer o; [numthreads(8,8,1)] void main(uint3 i : SV_DispatchThreadID) {"
                         "uint w, h; t.GetDimensions(w, h); if (i.x >= w || i.y >= h) return; uint4 c = uint4(t.Load(int3(i.xy, 0)) * 255 + 0.5);"
                         "o.Store((i.y * w + i.x) * 4, c.r | c.g << 8 | c.b << 16 | c.a << 24); }";
    ComPtr<ID3DBlob> code, log;
    check(D3DCompile(source, std::strlen(source), nullptr, nullptr, nullptr, "main", "cs_5_0", 0, 0, &code, &log), "shader");
    check(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader), "compute");
}
static std::vector<uint8_t> decode(const std::vector<uint8_t>& blocks, unsigned w, unsigned h) {
    const unsigned pw = (w + 3) & ~3u, ph = (h + 3) & ~3u;
    D3D11_TEXTURE2D_DESC d{pw, ph, 1, 1, DXGI_FORMAT_BC7_UNORM, {1, 0}, D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, 0, 0};
    const D3D11_SUBRESOURCE_DATA data{blocks.data(), pw / 4 * 16, 0};
    ComPtr<ID3D11Texture2D> texture;
    check(device->CreateTexture2D(&d, &data, &texture), "texture");
    ComPtr<ID3D11ShaderResourceView> view;
    check(device->CreateShaderResourceView(texture.Get(), nullptr, &view), "view");
    D3D11_BUFFER_DESC b{pw * ph * 4, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0};
    ComPtr<ID3D11Buffer> out, stage;
    check(device->CreateBuffer(&b, nullptr, &out), "buffer");
    b.Usage = D3D11_USAGE_STAGING, b.BindFlags = 0, b.MiscFlags = 0, b.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    check(device->CreateBuffer(&b, nullptr, &stage), "staging");
    D3D11_UNORDERED_ACCESS_VIEW_DESC u{DXGI_FORMAT_R32_TYPELESS, D3D11_UAV_DIMENSION_BUFFER};
    u.Buffer = {0, pw * ph, D3D11_BUFFER_UAV_FLAG_RAW};
    ComPtr<ID3D11UnorderedAccessView> uav;
    check(device->CreateUnorderedAccessView(out.Get(), &u, &uav), "uav");
    context->CSSetShader(shader.Get(), nullptr, 0);
    context->CSSetShaderResources(0, 1, view.GetAddressOf());
    context->CSSetUnorderedAccessViews(0, 1, uav.GetAddressOf(), nullptr);
    context->Dispatch((pw + 7) / 8, (ph + 7) / 8, 1);
    context->CopyResource(stage.Get(), out.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    check(context->Map(stage.Get(), 0, D3D11_MAP_READ, 0, &m), "map");
    std::vector<uint8_t> texels(size_t(w) * h * 4);
    for (unsigned y = 0; y < h; ++y) std::memcpy(texels.data() + size_t(y) * w * 4, static_cast<const uint8_t*>(m.pData) + size_t(y) * pw * 4, size_t(w) * 4);
    context->Unmap(stage.Get(), 0);
    return texels;
}
struct Difference { double colour = 0, alpha = 0; int most = 0, most_alpha = 0; };
static Difference compare(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    Difference d;
    for (size_t i = 0; i < a.size(); ++i) {
        const int off = std::abs(a[i] - b[i]);
        if (i % 4 == 3) d.alpha += off * off, d.most_alpha = std::max(d.most_alpha, off);
        else d.colour += off * off, d.most = std::max(d.most, off);
    }
    d.colour /= a.size() * 0.75, d.alpha /= a.size() * 0.25;
    return d;
}
static double decibels(double square) { return square > 0 ? 10 * std::log10(255 * 255 / square) : 99; }
static std::vector<uint8_t> encode(const std::vector<uint8_t>& texels, unsigned w, unsigned h) {
    std::vector<uint8_t> blocks(size_t((w + 3) / 4) * ((h + 3) / 4) * 16);
    ipa::encode_bc7(texels.data(), w, h, uint64_t(w) * 4, blocks.data(), uint64_t((w + 3) / 4) * 16);
    return blocks;
}

int main(int argc, char** argv) {
    if (!ipa::bc7_available()) return std::puts("no AVX2: pictures stay RGBA8"), 0;
    open();
    bool good = true;
    const auto report = [&](const char* name, bool ok, const Difference& d) {
        std::printf("%s %s: colour %.1f dB, at most %d; alpha %.1f dB, at most %d\n", ok ? "PASS" : "FAIL", name, decibels(d.colour), d.most, decibels(d.alpha), d.most_alpha);
        good = good && ok;
    };
    std::mt19937 random(7);
    { // one colour in each block: at most one step off, opaque and clear stay so
        std::vector<uint8_t> t(256 * 256 * 4);
        for (unsigned y = 0; y < 256; ++y) for (unsigned x = 0; x < 256; ++x) {
            const unsigned block = y / 4 * 64 + x / 4;
            const uint8_t c[4] = {uint8_t(block * 7), uint8_t(block * 13), uint8_t(block * 29), uint8_t(block % 3 == 0 ? 255 : block % 3 == 1 ? 0 : block)};
            std::memcpy(&t[(y * 256 + x) * 4], c, 4);
        }
        const auto d = compare(t, decode(encode(t, 256, 256), 256, 256));
        report("one colour", d.most <= 1 && d.most_alpha <= 1, d);
    }
    { // each of the 64 ways, two far apart colours: only the exact way keeps them apart
        std::vector<uint8_t> t(256 * 64 * 4);
        const uint16_t* ways = ipa::bc7_partitions();
        for (unsigned y = 0; y < 64; ++y) for (unsigned x = 0; x < 256; ++x) {
            const unsigned way = x / 4, bit = (y % 4) * 4 + x % 4, second = ways[way] >> bit & 1, shade = (x * 5 + y * 11) % 16 * 3;
            const uint8_t a[4] = {uint8_t(200 + shade), uint8_t(20), uint8_t(shade), 255}, b[4] = {uint8_t(10), uint8_t(60 + shade), uint8_t(200 + shade), 255};
            std::memcpy(&t[(y * 256 + x) * 4], second ? b : a, 4);
        }
        const auto d = compare(t, decode(encode(t, 256, 64), 256, 64));
        report("two colours in each of the 64 ways", d.most <= 12 && !d.most_alpha, d);
    }
    { // a glyph: white that fades to clear; and noise, to walk through all steps
        std::vector<uint8_t> t(128 * 128 * 4);
        for (unsigned y = 0; y < 128; ++y) for (unsigned x = 0; x < 128; ++x) {
            const float r = std::hypot(x - 63.5f, y - 63.5f);
            const uint8_t c[4] = {255, 255, 255, uint8_t(std::clamp((50 - r) * 64 + 128, 0.0f, 255.0f))};
            std::memcpy(&t[(y * 128 + x) * 4], c, 4);
        }
        auto d = compare(t, decode(encode(t, 128, 128), 128, 128));
        report("a disc with a soft edge", d.most <= 1 && d.most_alpha <= 9, d);
        for (unsigned y = 0; y < 128; ++y) for (unsigned x = 0; x < 128; ++x) { // colour one way, alpha the other
            const uint8_t c[4] = {uint8_t(x % 4 / 2 * 90 + 40), 90, 30, uint8_t(y % 4 / 2 * 200 + 20)};
            std::memcpy(&t[(y * 128 + x) * 4], c, 4);
        }
        d = compare(t, decode(encode(t, 128, 128), 128, 128));
        report("alpha apart from the colour", d.most <= 1 && !d.most_alpha, d);
        for (auto& v : t) v = uint8_t(random());
        d = compare(t, decode(encode(t, 128, 128), 128, 128));
        report("noise", decibels(d.colour) > 9, d);
    }
    for (const auto& [w, h] : {std::pair{1u, 1u}, {2u, 2u}, {5u, 3u}, {7u, 9u}, {30u, 17u}}) { // the last blocks repeat the edge
        std::vector<uint8_t> t(size_t(w) * h * 4);
        for (unsigned y = 0; y < h; ++y) for (unsigned x = 0; x < w; ++x) {
            const uint8_t c[4] = {uint8_t(x * 8), uint8_t(x * 8), uint8_t(x * 8), 255};
            std::memcpy(&t[(y * w + x) * 4], c, 4);
        }
        const auto d = compare(t, decode(encode(t, w, h), w, h));
        report((std::to_string(w) + "x" + std::to_string(h)).c_str(), d.most <= 1 && !d.most_alpha, d);
    }
    if (argc > 1) {
        FILE* f = std::fopen(argv[1], "rb");
        uint32_t head[5];
        double decoding = 0, encoding = 0, pixels = 0, square = 0;
        while (f && std::fread(head, 4, 5, f) == 5) {
            std::vector<uint8_t> astc(head[4]), t(size_t(head[0]) * head[1] * 4);
            if (std::fread(astc.data(), 1, astc.size(), f) != astc.size()) break;
            const auto a = std::chrono::steady_clock::now();
            ipa::decode_astc({head[2], head[3], false, false}, head[0], head[1], astc.data(), astc.size(), t.data());
            const auto b = std::chrono::steady_clock::now();
            const auto blocks = encode(t, head[0], head[1]);
            const auto c = std::chrono::steady_clock::now();
            const auto d = compare(t, decode(blocks, head[0], head[1]));
            size_t two = 0;
            for (size_t i = 0; i < blocks.size(); i += 16) two += (blocks[i] & 3) == 2;
            const double n = double(head[0]) * head[1], one = std::chrono::duration<double>(b - a).count(), other = std::chrono::duration<double>(c - b).count();
            decoding += one, encoding += other, pixels += n, square += d.colour * n;
            std::printf("%ux%u ASTC %ux%u: %.1f dB (at most %d), alpha %.1f dB (at most %d), two lines %.0f%%, decode %.1f ms, encode %.1f ms\n",
                        head[0], head[1], head[2], head[3], decibels(d.colour), d.most, decibels(d.alpha), d.most_alpha, 1600.0 * two / blocks.size(), one * 1e3, other * 1e3);
        }
        if (f) std::fclose(f);
        std::printf("all: %.1f dB, %.0f megatexels, decode %.0f and encode %.0f megatexels a second\n", decibels(square / pixels), pixels / 1e6, pixels / 1e6 / decoding, pixels / 1e6 / encoding);
    }
    std::puts(good ? "PASS bc7 blocks" : "FAIL bc7 blocks");
    return good ? 0 : 1;
}
