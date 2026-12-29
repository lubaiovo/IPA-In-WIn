// Run from the directory populated by tests/metal_tessellation.py.
#include "d3d12_tessellation.h"
#include "../samples/native/metal_tessellation.h"
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace tess = ipa::tessellation;

static void check(HRESULT hr) {
    if (FAILED(hr)) {
        std::fprintf(stderr, "D3D12 HRESULT %#lx\n", hr);
        throw std::runtime_error("WARP probe failed");
    }
}

struct Shader {
    std::vector<char> bytes;
    explicit Shader(std::string path) {
        std::ifstream file(path, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(file), {});
        if (bytes.empty()) throw std::runtime_error("missing " + path);
    }
    operator D3D12_SHADER_BYTECODE() const { return {bytes.data(), bytes.size()}; }
};

struct Warp {
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12RootSignature> root;
    ComPtr<ID3D12DescriptorHeap> rtv, heap;

    Warp() {
        ComPtr<IDXGIFactory4> factory;
        ComPtr<IDXGIAdapter> adapter;
        check(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)));
        check(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)));
        check(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
        D3D12_COMMAND_QUEUE_DESC q{};
        check(device->CreateCommandQueue(&q, IID_PPV_ARGS(&queue)));
        D3D12_ROOT_PARAMETER params[2]{};
        tess::parameters(params[0], params[1]);
        D3D12_ROOT_SIGNATURE_DESC desc{2, params};
        ComPtr<ID3DBlob> blob, error;
        check(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &error));
        check(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root)));
        D3D12_DESCRIPTOR_HEAP_DESC h{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
        check(device->CreateDescriptorHeap(&h, IID_PPV_ARGS(&rtv)));
        h = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, tess::view_count, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
        check(device->CreateDescriptorHeap(&h, IID_PPV_ARGS(&heap)));
    }

    ComPtr<ID3D12Resource> resource(D3D12_HEAP_TYPE type, D3D12_RESOURCE_DESC desc, D3D12_RESOURCE_STATES state) {
        ComPtr<ID3D12Resource> r;
        D3D12_HEAP_PROPERTIES props{type};
        check(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, state, nullptr, IID_PPV_ARGS(&r)));
        return r;
    }

    using Pixels = std::array<uint8_t, 16 * 12 * 4>;
    Pixels run(bool tri, int mode, uint16_t factor, bool linear, bool direct = false) {
        std::string path = std::string(tri ? "tri" : "quad") + (direct ? "-direct" : std::to_string(mode)) + "/";
        Shader vs(path + "vs.dxil"), hs(path + "hs.dxil"), ds(path + "ds.dxil"), ps("0.dxil");
        D3D12_GRAPHICS_PIPELINE_STATE_DESC p{};
        p.pRootSignature = root.Get();
        tess::stages(p, vs, hs, ds);
        p.PS = ps;
        p.SampleMask = UINT_MAX;
        p.SampleDesc.Count = 1;
        p.NumRenderTargets = 1;
        p.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        p.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        p.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        p.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        p.RasterizerState.DepthClipEnable = TRUE;
        ComPtr<ID3D12PipelineState> state;
        check(device->CreateGraphicsPipelineState(&p, IID_PPV_ARGS(&state)));
        D3D12_RESOURCE_DESC image{D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, 16, 12, 1, 1,
            p.RTVFormats[0], {1,0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
        auto target = resource(D3D12_HEAP_TYPE_DEFAULT, image, D3D12_RESOURCE_STATE_RENDER_TARGET);
        auto handle = rtv->GetCPUDescriptorHandleForHeapStart();
        device->CreateRenderTargetView(target.Get(), nullptr, handle);
        D3D12_RESOURCE_DESC buf{D3D12_RESOURCE_DIMENSION_BUFFER, 0, 256 * 12, 1, 1, 1,
            DXGI_FORMAT_UNKNOWN, {1,0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR};
        auto download = resource(D3D12_HEAP_TYPE_READBACK, buf, D3D12_RESOURCE_STATE_COPY_DEST);
        auto upload = resource(D3D12_HEAP_TYPE_UPLOAD, buf, D3D12_RESOURCE_STATE_GENERIC_READ);
        void* mapped;
        check(upload->Map(0, nullptr, &mapped));
        auto bytes = static_cast<uint8_t*>(mapped);
        uint16_t factors[24]{};
        fill_factors(factors, tri, factor);
        std::memcpy(bytes + 4, factors, sizeof factors);
        if (tri) std::memcpy(bytes + 66, tri_indices, sizeof tri_indices);
        else std::memcpy(bytes + 68, quad_indices, sizeof quad_indices);
        if (direct) {
            for (unsigned i = 0; i < (tri ? 6u : 8u); ++i)
                std::memcpy(bytes + 128 + i * 8, vertices[tri ? tri_indices[i] : quad_indices[i]], 8);
        } else std::memcpy(bytes + 128, vertices, sizeof vertices);
        std::memcpy(bytes + 192, tags, sizeof tags);
        upload->Unmap(0, nullptr);

        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> list;
        check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
        check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), state.Get(), IID_PPV_ARGS(&list)));
        list->SetGraphicsRootSignature(root.Get());
        auto page = heap.Get();
        list->SetDescriptorHeaps(1, &page);
        D3D12_VIEWPORT viewport{0,0,16,12,0,1};
        D3D12_RECT rect{0,0,16,12};
        list->RSSetViewports(1, &viewport);
        list->RSSetScissorRects(1, &rect);
        list->OMSetRenderTargets(1, &handle, FALSE, nullptr);
        const float clear[4]{};
        list->ClearRenderTargetView(handle, clear, 0, nullptr);
        const unsigned n = tri ? 3 : 4;
        tess::Layout layout{n, n, n - 2, 3, 3};
        tess::Draw d{0,2,2,0,n,tri ? 16u : 24u};
        d.factors = {upload.Get(), 4, 2 * d.stride};
        d.indices = {upload.Get(), tri ? 66u : 68u, tri ? sizeof tri_indices : sizeof quad_indices};
        d.buffers[0] = {upload.Get(), 128, sizeof vertices};
        d.buffers[1] = {upload.Get(), 192, sizeof tags};
        if (direct) {
            layout.index_type = 0;
            d.indices = {};
            d.scale = 0.5f;
            d.buffers[0].length = n * 2 * 8;
        }
        auto rejected = [&](tess::Draw invalid) {
            try { tess::validate(layout, invalid); }
            catch (const std::invalid_argument&) { return; }
            throw std::runtime_error("accepted invalid draw");
        };
        auto invalid = d; --invalid.factors.length; rejected(invalid);
        if (!direct) { invalid = d; --invalid.indices.length; rejected(invalid); }
        invalid = d; invalid.patch_indices = d.factors; invalid.patch_indices.length = 7; rejected(invalid);
        invalid = d; invalid.indirect = d.factors; invalid.indirect.length = 15; rejected(invalid);
        invalid = d; ++invalid.points; rejected(invalid);
        invalid = d; invalid.first = UINT32_MAX; rejected(invalid);
        tess::encode(device.Get(), list.Get(), layout, d, heap->GetCPUDescriptorHandleForHeapStart(),
                     heap->GetGPUDescriptorHandleForHeapStart(), 0, 1);
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Transition = {target.Get(), 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
        list->ResourceBarrier(1, &barrier);
        D3D12_TEXTURE_COPY_LOCATION src{target.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        D3D12_TEXTURE_COPY_LOCATION dst{download.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        dst.PlacedFootprint.Footprint = {image.Format,16,12,1,256};
        list->CopyTextureRegion(&dst, 0,0,0, &src, nullptr);
        check(list->Close());
        ID3D12CommandList* command = list.Get();
        queue->ExecuteCommandLists(1, &command);
        ComPtr<ID3D12Fence> fence;
        check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
        check(queue->Signal(fence.Get(), 1));
        check(fence->SetEventOnCompletion(1, nullptr));
        check(device->GetDeviceRemovedReason());
        check(download->Map(0, nullptr, &mapped));
        Pixels result{};
        for (int y = 0; y < 12; ++y)
            std::memcpy(result.data() + y * 64, static_cast<uint8_t*>(mapped) + y * 256, 64);
        download->Unmap(0, nullptr);
        bool curved = false;
        for (int y = 0; y < 12; ++y) for (int x = 0; x < 16; ++x) {
            auto pixel = result.data() + y * 64 + x * 4;
            if (!pixel_ok(pixel, x, y, tri, linear)) {
                std::fprintf(stderr, "%s (%d,%d): %u %u %u %u\n", path.c_str(), x, y,
                             pixel[0],pixel[1],pixel[2],pixel[3]);
                throw std::runtime_error("pixel mismatch");
            }
            curved |= !pixel_ok(pixel, x, y, tri, true);
        }
        if (curved == linear) throw std::runtime_error("unexpected tessellation level");
        std::printf("%s factor %04x: 192 pixels OK\n", path.c_str(), factor);
        return result;
    }
};

int main() try {
    Warp warp;
    for (bool tri : {false,true}) {
        if (warp.run(tri, 1, 0x3c00, true) != warp.run(tri, 1, 0x4000, true, true))
            throw std::runtime_error("direct vs indexed or factor scale");
        auto pow2 = warp.run(tri, 0, 0x4100, false);
        auto integer = warp.run(tri, 1, 0x4100, false);
        auto odd = warp.run(tri, 2, 0x4100, false);
        auto even = warp.run(tri, 3, 0x4100, false);
        if (pow2 != warp.run(tri, 1, 0x4400, false) || integer != warp.run(tri, 1, 0x4200, false) ||
            pow2 == integer || odd == integer || even == pow2 || odd == even)
            throw std::runtime_error("partition modes");
    }
    return 0;
} catch (const std::exception& error) {
    std::fprintf(stderr, "%s\n", error.what());
    return 1;
}
