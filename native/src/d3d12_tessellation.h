#pragma once
#include <d3d12.h>
#include <array>
#include <cmath>
#include <cstdint>
#include <stdexcept>

namespace ipa::tessellation {
// The VS and HS pass a single identity per patch. The domain function
// fetches stage_in through bounded raw views, independently of the IA.
inline void stages(D3D12_GRAPHICS_PIPELINE_STATE_DESC& p, D3D12_SHADER_BYTECODE vertex,
                   D3D12_SHADER_BYTECODE hull, D3D12_SHADER_BYTECODE domain) {
    p.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH;
    p.InputLayout = {};
    p.VS = vertex;
    p.HS = hull;
    p.DS = domain;
}

constexpr unsigned view_count = 35; // factors, control indices, 31 vertex buffers, patch indices, draw arguments
inline constexpr D3D12_DESCRIPTOR_RANGE views{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, view_count, 0, 5, 0};

struct Constants {
    uint32_t first, base, stride;
    float scale;
    uint32_t factor_offset, index_offset, patch_offset, args_offset;
    uint32_t points, bias[2];
};
static_assert(sizeof(Constants) == 44);

inline void parameters(D3D12_ROOT_PARAMETER& table, D3D12_ROOT_PARAMETER& constants) {
    table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    table.DescriptorTable = {1, &views};
    table.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    constants.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    constants.Constants = {0, 5, sizeof(Constants) / 4};
    constants.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
}

// Each slice is relative to its resource. The caller tracks non-pixel
// shader reads, owns the unique descriptor range and retains both the heap
// and resources until the list's fence completes.
struct Slice {
    ID3D12Resource* resource = nullptr;
    uint64_t offset = 0, length = 0;
};
struct Layout {
    uint32_t edges, points, index_type, factor_step;
    uint32_t attributes; // bit per required vertex buffer slot
};
struct Draw {
    uint32_t first, count, instances, base;
    uint32_t points, stride;
    float scale = 1;
    Slice factors, indices;
    Slice patch_indices, indirect;
    std::array<Slice, 31> buffers{};
};

inline Constants validate(const Layout& layout, const Draw& d) {
    const auto end = d.indirect.resource ? 1 : uint64_t(d.first) + d.count;
    const auto instances = d.indirect.resource ? 1 : uint64_t(d.base) + d.instances;
    if (d.indirect.resource && (d.indirect.offset % 4 || d.indirect.length < sizeof(D3D12_DRAW_ARGUMENTS)))
        throw std::invalid_argument("Metal indirect patch draw range");
    if (d.patch_indices.resource && (d.patch_indices.offset % 4 || end * 4 > d.patch_indices.length))
        throw std::invalid_argument("Metal patch index buffer range");
    if ((!d.indirect.resource && (!d.count || !d.instances)) || end > UINT32_MAX || instances > UINT32_MAX ||
        (layout.edges != 3 && layout.edges != 4) || (layout.points != UINT32_MAX && d.points != layout.points) || d.points > 32 ||
        layout.factor_step > 3 || layout.index_type > 2 || layout.attributes >> 31 ||
        d.stride % 4 || !std::isfinite(d.scale) || d.scale < 0)
        throw std::invalid_argument("Metal tessellation draw parameters");
    // The shader computes 32-bit byte addresses. Check the last complete
    // record before encoding, including any remainder left by SRV alignment.
    const auto size = layout.edges == 3 ? 8u : 12u;
    // GPU-provided counts and patch IDs cannot be preflighted. The SRVs
    // still bound every fetch; check at least one complete record here.
    const auto records = d.patch_indices.resource ? 1 : end;
    const auto per_instance = (layout.factor_step & 1 ? records : 1) * size;
    const auto last = layout.factor_step & 2 ? instances - 1 : 0;
    const auto bias = [](const Slice& s) { return uint32_t(s.offset % D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT); };
    if (!d.factors.resource || d.factors.offset % 4 || (last && !d.stride) ||
        per_instance > UINT32_MAX || last * d.stride + per_instance > d.factors.length ||
        last * d.stride + per_instance > UINT32_MAX - bias(d.factors))
        throw std::invalid_argument("Metal tessellation factor buffer range");
    const auto width = layout.index_type == 1 ? 2u : 4u;
    if (bool(d.indices.resource) != bool(layout.index_type) ||
        (layout.index_type && (d.indices.offset % width || !d.points ||
         records * d.points * width > d.indices.length || records * d.points * width > UINT32_MAX - bias(d.indices))))
        throw std::invalid_argument("Metal tessellation control index range");
    Constants words{d.first, d.base, d.stride, d.scale, bias(d.factors), bias(d.indices),
                    d.patch_indices.resource ? bias(d.patch_indices) : UINT32_MAX,
                    d.indirect.resource ? bias(d.indirect) : UINT32_MAX, d.points, {}};
    for (unsigned i = 0; i < d.buffers.size(); ++i) {
        if (!(layout.attributes >> i & 1)) continue;
        if (!d.buffers[i].resource || !d.buffers[i].length || d.buffers[i].offset % 4)
            throw std::invalid_argument("Metal tessellation vertex buffer missing or unaligned");
        words.bias[i / 16] |= (bias(d.buffers[i]) / 4) << (2 * (i % 16));
    }
    return words;
}

inline void encode(ID3D12Device* device, ID3D12GraphicsCommandList* list, const Layout& layout, const Draw& d,
                   D3D12_CPU_DESCRIPTOR_HANDLE cpu, D3D12_GPU_DESCRIPTOR_HANDLE gpu,
                   UINT table, UINT constants, ID3D12CommandSignature* signature = nullptr) {
    if ((!d.count || !d.instances) && !d.indirect.resource) return;
    const auto words = validate(layout, d);
    const auto step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const auto bind = [&](Slice slice) {
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = DXGI_FORMAT_R32_TYPELESS;
        srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        srv.Buffer.NumElements = 1;
        if (slice.resource) {
            const auto desc = slice.resource->GetDesc();
            const auto start = slice.offset - slice.offset % D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT;
            if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || slice.offset > desc.Width ||
                slice.length > desc.Width - slice.offset || slice.length > UINT32_MAX ||
                (slice.offset + slice.length + 3) / 4 > desc.Width / 4)
                throw std::invalid_argument("Metal tessellation raw view range");
            srv.Buffer.FirstElement = start / 4;
            srv.Buffer.NumElements = UINT((slice.offset - start + slice.length + 3) / 4);
        }
        device->CreateShaderResourceView(slice.resource, &srv, cpu);
        cpu.ptr += step;
    };
    bind(d.factors);
    bind(d.indices);
    for (unsigned i = 0; i < d.buffers.size(); ++i)
        bind(layout.attributes >> i & 1 ? d.buffers[i] : Slice{});
    bind(d.patch_indices);
    bind(d.indirect);
    list->SetGraphicsRootDescriptorTable(table, gpu);
    list->SetGraphicsRoot32BitConstants(constants, sizeof(words) / 4, &words, 0);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST);
    if (d.indirect.resource) {
        // MTLDrawPatchIndirectArguments is four words in D3D12_DRAW_ARGUMENTS order.
        if (!signature) throw std::invalid_argument("Metal indirect patch signature");
        list->ExecuteIndirect(signature, 1, d.indirect.resource, d.indirect.offset, nullptr, 0);
    } else list->DrawInstanced(d.count, d.instances, 0, 0);
}
} // namespace ipa::tessellation
