#include "d3d12_metal.h"
#include "air_to_dxil.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <stdexcept>

namespace ipa {
namespace {
// Whether a DXC-compiled program reads the z of SV_Position (D3D_NAME_POSITION):
// the always-read component mask of that element in the input signature
// (container part ISG1). A program without that part counts as reading it.
bool reads_position_z(const std::vector<uint8_t>& dxil) {
    const auto u32 = [&](size_t at) -> uint32_t {
        if (at + 4 > dxil.size()) throw std::invalid_argument("truncated DXIL container");
        uint32_t v; std::memcpy(&v, dxil.data() + at, 4); return v;
    };
    if (dxil.size() < 32 || std::memcmp(dxil.data(), "DXBC", 4)) return true;
    const uint32_t parts = u32(28);
    for (uint32_t i = 0; i < parts; ++i) {
        const size_t part = u32(32 + size_t(i) * 4);
        if (u32(part) != 0x31475349) continue; // 'ISG1'
        const size_t data = part + 8;
        const uint32_t count = u32(data), first = u32(data + 4);
        for (uint32_t e = 0; e < count; ++e) {
            const size_t element = data + first + size_t(e) * 32;
            if (u32(element + 12) != 1) continue; // SystemValue
            if (element + 26 > dxil.size()) throw std::invalid_argument("truncated DXIL signature");
            if (dxil[element + 25] & 4) return true; // used components after the declared mask
        }
        return false;
    }
    return true;
}
D3D12_SAMPLER_DESC constant_sampler(const std::string& config) {
    // Metal Shading Language specification, sampler state. Only spellings
    // mapped here reach D3D12. Unrecognized sampler attributes stop compilation/use.
    D3D12_SAMPLER_DESC s{};
    s.AddressU = s.AddressV = s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    s.MaxAnisotropy = 1;
    s.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    D3D12_FILTER_TYPE min = D3D12_FILTER_TYPE_POINT, mag = min, mip = min;
    bool mipmapped = false, clamped = false;
    float lod[2]{0, D3D12_FLOAT32_MAX};
    auto reduction = D3D12_FILTER_REDUCTION_TYPE_STANDARD;
    // Terms are separated by commas outside parentheses: lod_clamp(0, 4).
    std::vector<std::string> list(1);
    int depth = 0;
    for (char c : config) {
        if (c == '(') ++depth;
        if (c == ')') --depth;
        if (c == ',' && !depth) list.emplace_back();
        else list.back() += c;
    }
    const auto address = [](const std::string& mode) {
        if (mode == "clamp_to_edge") return D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        // Zero outside the texture; BorderColor is already transparent black.
        if (mode == "clamp_to_zero") return D3D12_TEXTURE_ADDRESS_MODE_BORDER;
        if (mode == "repeat") return D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        if (mode == "mirrored_repeat") return D3D12_TEXTURE_ADDRESS_MODE_MIRROR;
        throw std::invalid_argument("Metal constexpr sampler address " + mode);
    };
    for (auto term : list) {
        auto left = term.find_first_not_of(" \t\r\n"), right = term.find_last_not_of(" \t\r\n");
        if (left == std::string::npos) throw std::invalid_argument("empty Metal constexpr sampler term");
        term = term.substr(left,right-left+1);
        if (term == "filter::linear") min = mag = D3D12_FILTER_TYPE_LINEAR;
        else if (term == "filter::nearest") min = mag = D3D12_FILTER_TYPE_POINT;
        else if (term == "min_filter::linear") min = D3D12_FILTER_TYPE_LINEAR;
        else if (term == "min_filter::nearest") min = D3D12_FILTER_TYPE_POINT;
        else if (term == "mag_filter::linear") mag = D3D12_FILTER_TYPE_LINEAR;
        else if (term == "mag_filter::nearest") mag = D3D12_FILTER_TYPE_POINT;
        else if (term == "coord::normalized" || term == "mip_filter::none") continue;
        else if (term.starts_with("address::")) s.AddressU = s.AddressV = s.AddressW = address(term.substr(9));
        else if (term.starts_with("s_address::")) s.AddressU = address(term.substr(11));
        else if (term.starts_with("t_address::")) s.AddressV = address(term.substr(11));
        else if (term.starts_with("r_address::")) s.AddressW = address(term.substr(11));
        else if (term == "mip_filter::linear" || term == "mip_filter::nearest") {
            mip = term == "mip_filter::linear" ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
            mipmapped = true;
        } else if (term.starts_with("max_anisotropy(") && term.ends_with(")")) {
            const auto n = std::stoul(term.substr(15, term.size() - 16));
            if (n < 1 || n > 16) throw std::invalid_argument("Metal constexpr sampler " + term);
            s.MaxAnisotropy = UINT(n);
        } else if (term.starts_with("lod_clamp(") && term.ends_with(")")) {
            const auto inside = term.substr(10, term.size() - 11);
            const auto comma = inside.find(',');
            if (comma == std::string::npos) throw std::invalid_argument("Metal constexpr sampler " + term);
            lod[0] = std::stof(inside.substr(0, comma));
            lod[1] = std::stof(inside.substr(comma + 1));
            clamped = true;
        } else if (term.starts_with("compare_func::")) {
            static const std::pair<const char*, D3D12_COMPARISON_FUNC> funcs[] = {
                {"less", D3D12_COMPARISON_FUNC_LESS}, {"less_equal", D3D12_COMPARISON_FUNC_LESS_EQUAL},
                {"greater", D3D12_COMPARISON_FUNC_GREATER}, {"greater_equal", D3D12_COMPARISON_FUNC_GREATER_EQUAL},
                {"equal", D3D12_COMPARISON_FUNC_EQUAL}, {"not_equal", D3D12_COMPARISON_FUNC_NOT_EQUAL},
                {"always", D3D12_COMPARISON_FUNC_ALWAYS}};
            const auto name = term.substr(14);
            bool known = false;
            for (const auto& [spelling, func] : funcs) if (name == spelling) s.ComparisonFunc = func, known = true;
            if (!known) throw std::invalid_argument("Metal constexpr sampler " + term);
            reduction = D3D12_FILTER_REDUCTION_TYPE_COMPARISON;
        } else throw std::invalid_argument("Metal constexpr sampler " + term);
    }
    // mip_filter::none samples level 0: a D3D12 LOD range of [0, 0].
    if (mipmapped) {
        s.MinLOD = lod[0];
        s.MaxLOD = lod[1] >= 65504 ? D3D12_FLOAT32_MAX : lod[1];
    } else if (clamped && lod[0] != 0) throw std::invalid_argument("Metal constexpr sampler lod_clamp with mip_filter::none");
    s.Filter = D3D12_ENCODE_BASIC_FILTER(min,mag,mip,reduction);
    if (s.MaxAnisotropy > 1) {
        // Anisotropic filtering blends mipmap levels linearly; without
        // mipmaps the [0, 0] LOD range keeps it at level 0.
        if (min != D3D12_FILTER_TYPE_LINEAR || mag != D3D12_FILTER_TYPE_LINEAR || (mipmapped && mip != D3D12_FILTER_TYPE_LINEAR))
            throw std::invalid_argument("Metal constexpr sampler max_anisotropy with nearest filtering");
        s.Filter = D3D12_ENCODE_ANISOTROPIC_FILTER(reduction);
    }
    return s;
}
}

ID3D12DescriptorHeap* MetalGraphics::constant_samplers(Function& fn) {
    if (!fn.constant_samplers) {
        D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, UINT(fn.bindings.size()), D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        if (FAILED(device_->CreateDescriptorHeap(&desc,IID_PPV_ARGS(&fn.constant_samplers)))) throw std::runtime_error("Metal constexpr sampler heap");
        auto handle = fn.constant_samplers->GetCPUDescriptorHandleForHeapStart();
        for (const auto& arg : fn.bindings) {
            if (arg.kind == MetalShaderBinding::ConstantSampler) {
                auto sampler = constant_sampler(arg.configuration);
                device_->CreateSampler(&sampler,handle);
            }
            handle.ptr += descriptor_step_[1];
        }
    }
    return fn.constant_samplers.Get();
}

// Metal returns zero for a resource that is not bound. D3D12 does so for a
// null descriptor of the declared dimension.
static void null_view(ID3D12Device* device, const MetalShaderBinding& arg, D3D12_CPU_DESCRIPTOR_HANDLE dst) {
    if (arg.writable) throw std::invalid_argument("unbound writable Metal resource " + std::to_string(arg.slot));
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    if (arg.kind == MetalShaderBinding::Buffer) {
        v.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        v.Format = arg.stride ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32_TYPELESS;
        v.Buffer = {0, 1, arg.stride, arg.stride ? D3D12_BUFFER_SRV_FLAG_NONE : D3D12_BUFFER_SRV_FLAG_RAW};
    } else {
        if (!arg.dimension) throw std::invalid_argument("unbound Metal texture " + std::to_string(arg.slot));
        v.ViewDimension = D3D12_SRV_DIMENSION(arg.dimension);
        v.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        switch (v.ViewDimension) { // the mip count has the same place in every other view
        case D3D12_SRV_DIMENSION_TEXTURE2DMS: break;
        case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY: v.Texture2DMSArray.ArraySize = 1; break;
        case D3D12_SRV_DIMENSION_TEXTURE1DARRAY: v.Texture1DArray.MipLevels = v.Texture1DArray.ArraySize = 1; break;
        case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: v.Texture2DArray.MipLevels = v.Texture2DArray.ArraySize = 1; break;
        case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: v.TextureCubeArray.MipLevels = v.TextureCubeArray.NumCubes = 1; break;
        default: v.Texture2D.MipLevels = 1;
        }
    }
    device->CreateShaderResourceView(nullptr, &v, dst);
}

ID3D12DescriptorHeap* MetalGraphics::default_sampler() {
    if (!default_sampler_) {
        D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        if (FAILED(device_->CreateDescriptorHeap(&desc,IID_PPV_ARGS(&default_sampler_)))) throw std::runtime_error("Metal default sampler heap");
        auto handle = default_sampler_->GetCPUDescriptorHandleForHeapStart();
        D3D12_SAMPLER_DESC s{};
        s.AddressU = s.AddressV = s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        s.MaxAnisotropy = 1;
        s.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        s.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
        device_->CreateSampler(&s, handle);
        handle.ptr += descriptor_step_[1];
        s.Filter = D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT;
        device_->CreateSampler(&s, handle);
    }
    return default_sampler_.Get();
}

ID3D12CommandSignature* MetalGraphics::indirect_signature(D3D12_INDIRECT_ARGUMENT_TYPE type) {
    const bool draw = type == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW, indexed = type == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
    auto& signature = indirect_[draw ? 0 : indexed ? 1 : 2];
    if (!signature) {
        D3D12_INDIRECT_ARGUMENT_DESC argument{type};
        D3D12_COMMAND_SIGNATURE_DESC desc{UINT(draw ? sizeof(D3D12_DRAW_ARGUMENTS) : indexed ? sizeof(D3D12_DRAW_INDEXED_ARGUMENTS) : sizeof(D3D12_DISPATCH_ARGUMENTS)), 1, &argument, 0};
        if (FAILED(device_->CreateCommandSignature(&desc,nullptr,IID_PPV_ARGS(&signature)))) throw std::runtime_error("CreateCommandSignature");
    }
    return signature.Get();
}

// Arguments of an indirect command that the CPU wrote before the commit.
// Otherwise false: the GPU reads them.
bool MetalGraphics::read_indirect(PendingCommands& pending, uint64_t buffer, uint64_t offset, std::span<uint32_t> values) {
    const auto& b = live(buffers_, "buffer", buffer);
    if (offset % 4 || offset > b.length || values.size_bytes() > b.length - offset) throw std::invalid_argument("Metal indirect arguments range");
    return read_shared(pending, buffer, offset, values.data(), values.size_bytes());
}

void MetalGraphics::encode_draw(ID3D12GraphicsCommandList* list, PendingCommands& pending, DescriptorTables& pages,
                                const IPAMetalDraw& d, ResourceStates& active_states) {
    auto& pipeline = *live(pipelines_, "pipeline", d.pipeline);
    constexpr D3D_PRIMITIVE_TOPOLOGY primitives[] = {D3D_PRIMITIVE_TOPOLOGY_POINTLIST, D3D_PRIMITIVE_TOPOLOGY_LINELIST,
        D3D_PRIMITIVE_TOPOLOGY_LINESTRIP,D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST,D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP};
    if (d.primitive >= std::size(primitives)) throw std::invalid_argument("MTLPrimitiveType");
    auto topology = d.primitive == 0 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT :
                    d.primitive <= 2 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    list->SetPipelineState(draw_state(pipeline,d,topology));
    list->SetGraphicsRootSignature(graphics_root_.Get());
    list->IASetPrimitiveTopology(primitives[d.primitive]);

    // Required states of the few resources of one draw.
    struct Use { ID3D12Resource* resource; SubresourceRange range; D3D12_RESOURCE_STATES state; };
    Use uses[8 + 8 + 1 + 31 + 1 + 2 * (31 + 128)];
    size_t use_count = 0;
    const auto write_to = [&](Texture& t, D3D12_RESOURCE_STATES state) {
        for (size_t i = 0; i < use_count; ++i) if (uses[i].resource == t.resource.Get() && uses[i].range.overlaps(t.target))
            throw std::invalid_argument("Metal render pass with the same attachment twice");
        activate(list,t.resource.Get(),t.shared->activate);
        uses[use_count++] = {t.resource.Get(), t.target, state};
    };
    if (!std::all_of(std::begin(d.viewport),std::end(d.viewport),[](double v){return std::isfinite(v);}))
        throw std::invalid_argument("Metal viewport bounds");
    const D3D12_RECT scissor = pipeline.info.rasterization
        ? D3D12_RECT{LONG(d.scissor[0]),LONG(d.scissor[1]),LONG(d.scissor[0]+d.scissor[2]),LONG(d.scissor[1]+d.scissor[3])}
        : D3D12_RECT{};
    // Pixels that this draw can touch.
    const D3D12_RECT area{(std::max)(scissor.left, LONG(std::clamp(std::floor(d.viewport[0]),0.0,16384.0))),
        (std::max)(scissor.top, LONG(std::clamp(std::floor(d.viewport[1]),0.0,16384.0))),
        (std::min)(scissor.right, LONG(std::clamp(std::ceil(d.viewport[0]+d.viewport[2]),0.0,16384.0))),
        (std::min)(scissor.bottom, LONG(std::clamp(std::ceil(d.viewport[1]+d.viewport[3]),0.0,16384.0)))};
    D3D12_CPU_DESCRIPTOR_HANDLE colors[8]{}, depth{};
    bool depth_written = false;
    const auto read_from = [&](ID3D12Resource* resource, const SubresourceRange& range, D3D12_RESOURCE_STATES state) {
        bool known = false;
        for (size_t i = 0; i < use_count; ++i) {
            auto& use = uses[i];
            if (use.resource != resource || !use.range.overlaps(range)) continue;
            if (use.state == D3D12_RESOURCE_STATE_DEPTH_WRITE && !depth_written) {
                // Depth tests and shader reads of the same texture, without writes.
                use.state = D3D12_RESOURCE_STATE_DEPTH_READ;
                depth.ptr += device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
            }
            if (use.state & (D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_DEPTH_WRITE))
                throw std::invalid_argument("Metal simultaneous shader read and render-target write");
            // UNORDERED_ACCESS is a write state that no read state can join.
            if (use.state != state && (use.state | state) & D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
                throw std::invalid_argument("Metal render stages read and write one resource through different views");
            state = use.state |= state;
            known |= use.range == range;
        }
        if (!known) uses[use_count++] = {resource, range, state};
    };
    for (unsigned i = 0; i < std::size(d.color); ++i) {
        if (!d.color[i] && i >= pipeline.base.NumRenderTargets) continue;
        if (!d.color[i]) throw std::invalid_argument("missing Metal color attachment " + std::to_string(i));
        auto& target = live(textures_, "texture", d.color[i]);
        if (i < pipeline.base.NumRenderTargets && pipeline.base.RTVFormats[i] != DXGI_FORMAT_UNKNOWN &&
            (target.descriptor.format != pipeline.info.colors[i].format || target.descriptor.samples != pipeline.info.samples))
            throw std::invalid_argument("Metal render pipeline color attachment " + std::to_string(i) + ": texture format " +
                std::to_string(target.descriptor.format) + " samples " + std::to_string(target.descriptor.samples) + ", pipeline format " +
                std::to_string(pipeline.info.colors[i].format) + " samples " + std::to_string(pipeline.info.samples));
        colors[i] = render_view(target);
        write_to(target, D3D12_RESOURCE_STATE_RENDER_TARGET);
    }
    const bool depth_attached = d.depth_texture && pipeline.base.DSVFormat != DXGI_FORMAT_UNKNOWN; // a pipeline can ignore it
    if (depth_attached) {
        auto& t = live(textures_, "texture", d.depth_texture);
        if (texture_format(t.descriptor.format) != pipeline.base.DSVFormat || t.descriptor.samples != pipeline.info.samples)
            throw std::invalid_argument("Metal render pipeline depth attachment layout: texture format " + std::to_string(t.descriptor.format) +
                " samples " + std::to_string(t.descriptor.samples) + ", pipeline depth " + std::to_string(pipeline.info.depth_format) +
                " stencil " + std::to_string(pipeline.info.stencil_format) + " samples " + std::to_string(pipeline.info.samples));
        depth = depth_view(t);
        if (d.depth_state) {
            const auto& s = live(depth_states_, "depth stencil state", d.depth_state);
            depth_written = (s.DepthEnable && s.DepthWriteMask) || (s.StencilEnable && (s.FrontFace.StencilWriteMask || s.BackFace.StencilWriteMask));
        }
        write_to(t, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    } else if (pipeline.base.DSVFormat != DXGI_FORMAT_UNKNOWN) throw std::invalid_argument("missing Metal depth/stencil attachment");

    uint32_t count = d.count, instances = d.instances, first = d.first, base_instance = d.base_instance, first_index = 0;
    int32_t base_vertex = d.base_vertex;
    BufferView indirect{};
    if (d.indirect_buffer) {
        uint32_t values[5]{};
        if (read_indirect(pending, d.indirect_buffer, d.indirect_offset, std::span(values, d.index_buffer ? 5 : 4))) {
            count = values[0];
            instances = values[1];
            base_instance = values[d.index_buffer ? 4 : 3];
            if (d.index_buffer) { first_index = values[2]; base_vertex = int32_t(values[3]); }
            else first = values[2];
        } else {
            if (pipeline.vertex->linkage.base_ids) throw std::invalid_argument("Metal base vertex or instance from indirect arguments written by the GPU");
            indirect = readable(pending, d.indirect_buffer, 0);
            if (indirect.tracked) read_from(indirect.resource, {}, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
        }
    }
    if (!indirect.resource && (!count || !instances)) return;

    // Bind only slots referenced by the vertex descriptor. Constant/instance
    // step functions are encoded by the pipeline input layout.
    for (const auto& a : pipeline.attributes) {
        auto slot = a.InputSlot;
        const auto& binding = d.stages[0].buffers[slot];
        auto& b = live(buffers_, "buffer", binding.handle);
        if (binding.offset > b.length || b.length-binding.offset > UINT_MAX) throw std::invalid_argument("Metal vertex buffer view range");
        const auto source = readable(pending,binding.handle,0);
        D3D12_VERTEX_BUFFER_VIEW view{source.resource->GetGPUVirtualAddress()+source.offset+binding.offset,
            UINT(b.length-binding.offset),pipeline.info.layouts[slot].stride};
        if (source.tracked) read_from(source.resource, {}, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        list->IASetVertexBuffers(slot,1,&view);
    }
    if (d.index_buffer) {
        auto& b = live(buffers_, "buffer", d.index_buffer);
        unsigned width = d.index_type == 0 ? 2 : 4;
        if (d.index_type > 1 || d.index_offset % width || d.index_offset > b.length ||
            (!d.indirect_buffer && uint64_t(count)*width > b.length-d.index_offset) || b.length-d.index_offset > UINT_MAX)
            throw std::invalid_argument("Metal index buffer view range");
        const auto source = readable(pending,d.index_buffer,0);
        D3D12_INDEX_BUFFER_VIEW view{source.resource->GetGPUVirtualAddress()+source.offset+d.index_offset,
            d.indirect_buffer ? UINT(b.length-d.index_offset) : count*width,width == 2 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT};
        if (source.tracked) read_from(source.resource, {}, D3D12_RESOURCE_STATE_INDEX_BUFFER);
        list->IASetIndexBuffer(&view);
    }

    ID3D12DescriptorHeap* tables[2]{};
    UINT table_offset[2]{};
    constexpr UINT per_stage[] = {326,32};
    const D3D12_DESCRIPTOR_HEAP_TYPE kinds[] = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER};
    bool used[2][2]{}, writes_uav = false, biased[2]{};
    uint32_t bias[2][2]{}; // air_to_dxil.h kBufferBiasWord, per stage
    for (unsigned stage = 0; stage < 2; ++stage) {
        const auto& function = stage == 0 ? pipeline.vertex : pipeline.fragment;
        if (!function) continue;
        for (size_t index = 0; index < function->bindings.size(); ++index) {
            const auto& arg = function->bindings[index];
            const unsigned table = arg.kind == MetalShaderBinding::Sampler || arg.kind == MetalShaderBinding::ConstantSampler;
            if (arg.writable && arg.kind != MetalShaderBinding::Buffer && arg.kind != MetalShaderBinding::Texture)
                throw std::invalid_argument("Metal render-stage writable binding kind " + std::to_string(arg.kind));
            if (!tables[table]) {
                const UINT slots = 2*per_stage[table];
                if (!pages.current[table] || pages.used[table] == pages.draws_per_page) {
                    auto& kept = pages.pages[table];
                    if (pages.next_page[table] == kept.size()) {
                        D3D12_DESCRIPTOR_HEAP_DESC desc{kinds[table],slots*pages.draws_per_page,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
                        Ptr<ID3D12DescriptorHeap> heap;
                        if (FAILED(device_->CreateDescriptorHeap(&desc,IID_PPV_ARGS(&heap)))) throw std::runtime_error("Metal draw descriptor heap");
                        kept.push_back(std::move(heap));
                    }
                    pages.current[table] = kept[pages.next_page[table]++].Get();
                    pages.used[table] = 0;
                }
                tables[table] = pages.current[table];
                table_offset[table] = slots * pages.used[table]++;
            }
            used[stage][table] = true;
            unsigned offset = arg.slot;
            if (arg.kind == MetalShaderBinding::Buffer) offset += 128;
            if (arg.kind == MetalShaderBinding::ConstantSampler) offset += 16;
            if (arg.kind == MetalShaderBinding::Attachment) offset += 318;
            // initialize_graphics_root: u0..u127 (space0) at 159, u0..u30 (space1) at 287.
            if (arg.writable) offset += arg.kind == MetalShaderBinding::Buffer ? 287 - 128 : 159;
            if ((table && arg.slot >= 16) || (arg.kind == MetalShaderBinding::Buffer && arg.slot >= 31) ||
                (arg.kind == MetalShaderBinding::Texture && arg.slot >= 128) || arg.argument_buffer >= 31)
                throw std::invalid_argument("Metal shader binding index " + std::to_string(arg.slot));
            auto dst = tables[table]->GetCPUDescriptorHandleForHeapStart();
            const UINT step = descriptor_step_[table];
            dst.ptr += size_t(table_offset[table]+stage*per_stage[table]+offset)*step;
            if (arg.kind == MetalShaderBinding::ConstantSampler) {
                auto src = constant_samplers(*function)->GetCPUDescriptorHandleForHeapStart();
                src.ptr += index*step;
                device_->CopyDescriptorsSimple(1,dst,src,kinds[table]);
                continue;
            }
            // A member of an argument buffer is bound from the handle the
            // client stored there: gpuAddress plus offset, or gpuResourceID.
            const bool member = arg.argument_buffer >= 0;
            const uint64_t stored = member ? argument_handle(pending, d.stages[stage].buffers[arg.argument_buffer], arg) : 0;
            if (arg.kind == MetalShaderBinding::Sampler) {
                auto id = member ? stored : d.stages[stage].samplers[arg.slot];
                if (id && !samplers_.contains(id)) throw std::invalid_argument("Metal argument buffer holds no gpuResourceID of a sampler");
                auto src = (id ? sampler_descriptors(id, arg.integer_sampler).Get() : default_sampler())->GetCPUDescriptorHandleForHeapStart();
                src.ptr += arg.comparison ? step : 0;
                device_->CopyDescriptorsSimple(1,dst,src,kinds[table]);
                continue;
            } else {
                ID3D12Resource* resource;
                SubresourceRange range;
                bool tracked = true;
                if (arg.kind == MetalShaderBinding::Buffer) {
                    auto binding = d.stages[stage].buffers[arg.slot];
                    if (member) binding = {stored >> kMetalAddressOffsetBits, stored & ((uint64_t(1) << kMetalAddressOffsetBits) - 1)};
                    if (!binding.handle) { null_view(device_.Get(),arg,dst); continue; }
                    if (!buffers_.contains(binding.handle)) throw std::invalid_argument("Metal argument buffer holds no gpuAddress of a buffer");
                    auto& b = live(buffers_, "buffer", binding.handle);
                    auto stride = arg.stride ? arg.stride : 4;
                    if (binding.offset >= b.length || binding.offset % stride)
                        throw std::invalid_argument("Metal shader buffer view offset " + std::to_string(binding.offset) +
                            " length " + std::to_string(b.length) + " stride " + std::to_string(stride));
                    if (arg.offset_bias) {
                        biased[stage] = true;
                        const auto rest = binding.offset % D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT;
                        bias[stage][arg.slot / 16] |= uint32_t(rest / 4) << (arg.slot % 16 * 2);
                        binding.offset -= rest;
                    }
                    const auto count = arg.stride ? (b.length-binding.offset)/stride : (b.length-binding.offset+3)/4;
                    if (count > UINT_MAX || !count)
                        throw std::invalid_argument("Metal shader buffer view offset " + std::to_string(binding.offset) +
                            " length " + std::to_string(b.length) + " stride " + std::to_string(stride));
                    const auto source = shader_readable(pending,binding.handle,binding.offset,arg.stride);
                    resource = source.resource;
                    tracked = source.tracked;
                    if (arg.writable) {
                        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
                        uav.Format = arg.stride ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32_TYPELESS;
                        uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
                        uav.Buffer = {source.offset/stride,UINT(count),arg.stride,0,
                            arg.stride ? D3D12_BUFFER_UAV_FLAG_NONE : D3D12_BUFFER_UAV_FLAG_RAW};
                        device_->CreateUnorderedAccessView(resource,nullptr,&uav,dst);
                    } else {
                        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
                        srv.Format = arg.stride ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32_TYPELESS;
                        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                        srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                        srv.Buffer = {source.offset/stride,UINT(count),arg.stride,
                            arg.stride ? D3D12_BUFFER_SRV_FLAG_NONE : D3D12_BUFFER_SRV_FLAG_RAW};
                        device_->CreateShaderResourceView(resource,&srv,dst);
                    }
                } else if (arg.kind == MetalShaderBinding::Attachment) {
                    auto& t = live(textures_, "texture", arg.slot < 8 ? d.color[arg.slot] : 0);
                    const auto view = fetch_attachment(list,pending,t,area,active_states);
                    resource = t.fetch.Get();
                    device_->CopyDescriptorsSimple(1,dst,view->GetCPUDescriptorHandleForHeapStart(),kinds[table]);
                } else {
                    auto id = member ? stored : d.stages[stage].textures[arg.slot];
                    if (!id) { null_view(device_.Get(),arg,dst); continue; }
                    if (!textures_.contains(id)) throw std::invalid_argument("Metal argument buffer holds no gpuResourceID of a texture");
                    auto& t = live(textures_, "texture", id);
                    resource = t.resource.Get();
                    range = t.all;
                    activate(list,resource,t.shared->activate);
                    if (!arg.writable) device_->CopyDescriptorsSimple(1,dst,texture_srv(t)->GetCPUDescriptorHandleForHeapStart(),kinds[table]);
                    else {
                        const auto uav = writable_view(t);
                        // The compute path converts sRGB through root constants
                        // that the graphics root signature does not carry.
                        if (uav.Format != texture_format(t.descriptor.format))
                            throw std::invalid_argument("Metal render-stage write to an sRGB texture");
                        device_->CreateUnorderedAccessView(resource,nullptr,&uav,dst);
                    }
                }
                if (arg.writable) writes_uav = true;
                if (!tracked) continue;
                read_from(resource, range, arg.writable ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS :
                          stage ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
        }
    }
    ID3D12DescriptorHeap* active[2]{};
    UINT active_count = 0;
    for (auto* heap : tables) if (heap) active[active_count++] = heap;
    // Heaps of both kinds stay bound until a draw moves to another page.
    if (active_count && ((tables[0] && tables[0] != pages.bound[0]) || (tables[1] && tables[1] != pages.bound[1]))) {
        for (int i = 0; i < 2; ++i) if (tables[i]) pages.bound[i] = tables[i];
        active_count = 0;
        for (auto* heap : pages.bound) if (heap) active[active_count++] = heap;
        list->SetDescriptorHeaps(active_count, active);
    }
    for (unsigned stage = 0; stage < 2; ++stage) for (unsigned table = 0; table < 2; ++table) {
        if (!used[stage][table]) continue;
        auto base = tables[table]->GetGPUDescriptorHandleForHeapStart();
        base.ptr += uint64_t(table_offset[table]+stage*per_stage[table])*descriptor_step_[table];
        list->SetGraphicsRootDescriptorTable(stage*2+table,base);
    }
    for (size_t i = 0; i < use_count; ++i) active_states.use(uses[i].resource, uses[i].range, uses[i].state);
    active_states.flush(list);
    list->OMSetRenderTargets(pipeline.base.NumRenderTargets,colors,FALSE,depth_attached ? &depth : nullptr);
    list->OMSetStencilRef(d.stencil_ref);
    list->OMSetBlendFactor(d.blend_color);
    D3D12_VIEWPORT viewport{float(d.viewport[0]),float(d.viewport[1]),float(d.viewport[2]),float(d.viewport[3]),
        float(d.viewport[4]),float(d.viewport[5])};
    // Metal allows znear > zfar (reversed depth) and a negative height (y
    // flipped). A precompiled vertex function makes both D3D12 viewports with
    // the same window coordinates (air_to_dxil.h viewport_flips, bits of
    // `flips`). Otherwise the device maps them itself (D3D12_OPTIONS13), or an
    // ordered depth range draws the same because the window depth is not
    // observable: no depth or stencil attachment and no fragment use of it.
    UINT flips = 0;
    float gl_blend = 0.5f; // air_to_dxil.cpp: z' = z + b (w - z) in OpenGL clip space
    const bool can_flip = pipeline.vertex->linkage.viewport_flips;
    const auto* fragment = pipeline.fragment.get();
    const bool depth_observable = depth_attached || (fragment && (fragment->linkage.window_depth ? *fragment->linkage.window_depth
                                                                                                : reads_position_z(fragment->dxil)));
    if (pipeline.info.gl_clip) {
        // OpenGL clip space: window depth znear + z/w (zfar - znear) for z/w
        // in [-1, 1] is the D3D12 range 2 znear - zfar .. zfar of (z + w)/2.
        if (!can_flip) throw std::invalid_argument("Metal OpenGL mode pipeline with a vertex function compiled from source");
        flips |= 4;
        const float n = viewport.MinDepth, f = viewport.MaxDepth;
        viewport.MinDepth = 2 * n - f;
        // A GL viewport (glDepthRangef clamps n and f to [0, 1]) gives n here,
        // but AppleMetalGLRenderer also draws with znear 0, zfar 1 (its clear
        // quads, which write the clear depth): -1 is no D3D12 depth. Then
        // b = n/f gives the window depth n + z/w (f - n) from a range of 0 to
        // f; window depths below 0, which no D3D12 viewport has, are clipped.
        if (viewport.MinDepth < 0 && n >= 0) {
            gl_blend = n / f;
            viewport.MinDepth = 0;
        } else if (viewport.MinDepth < 0 && !depth_observable) viewport.MinDepth = 0;
    }
    if (viewport.MinDepth > viewport.MaxDepth && (can_flip || !inverted_depth_)) {
        if (can_flip) flips |= 1;
        else if (depth_observable)
            throw std::invalid_argument("Metal viewport znear > zfar on a D3D12 device without inverted viewport depth, vertex "
                                        "function from source, with " + (depth_attached ? std::string("a depth attachment") :
                                        "fragment " + fragment->name + " reading [[position]].z"));
        std::swap(viewport.MinDepth, viewport.MaxDepth);
    }
    if (viewport.Height < 0 && can_flip) {
        flips |= 2;
        viewport.TopLeftY += viewport.Height;
        viewport.Height = -viewport.Height;
    }
    if (viewport.Width < 0 || (viewport.Height < 0 && !inverted_height_) ||
        (std::min)(viewport.MinDepth, viewport.MaxDepth) < 0 || (std::max)(viewport.MinDepth, viewport.MaxDepth) > 1) {
        char text[320];
        std::snprintf(text, sizeof text, "Metal viewport bounds/depth: origin %g,%g size %g,%g depth %g..%g, vertex function %s%s",
                      d.viewport[0], d.viewport[1], d.viewport[2], d.viewport[3], d.viewport[4], d.viewport[5],
                      pipeline.vertex->name.c_str(), can_flip ? "" : " (compiled from source)");
        throw std::invalid_argument(text);
    }
    list->RSSetViewports(1,&viewport);
    if (topology == D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT && !pipeline.vertex->linkage.point_geometry.empty()) {
        const float scale[] = {viewport.Width ? 1.0f/viewport.Width : 0, viewport.Height ? 1.0f/viewport.Height : 0};
        list->SetGraphicsRoot32BitConstants(5,2,scale,0);
    }
    // Words 2 and 3 of b0, space3 in the pixel stage (air_to_dxil.cpp): bit 3
    // flips [[point_coord]] in y (render pass SPI pointCoordYFlipEnabled; a
    // yInvert pass flips it once more), bit 4 marks a yInvert pass, whose
    // [[position]].y is the target height (word 3, a float) minus the window y
    // here and whose dfdy changes sign.
    if (pipeline.fragment) {
        const float height = float(d.y_invert);
        UINT words[2] = {(d.point_coord_flip ? 8u : 0u) ^ (d.y_invert ? 8u : 0u) | (d.y_invert ? 16u : 0u), 0};
        std::memcpy(&words[1], &height, sizeof height);
        list->SetGraphicsRoot32BitConstants(6,2,words,2);
    }
    list->RSSetScissorRects(1,&scissor);
    if (pipeline.vertex->linkage.base_ids || pipeline.vertex->linkage.viewport_flips) {
        UINT words[] = {d.index_buffer ? UINT(base_vertex) : first, base_instance, flips, 0};
        std::memcpy(&words[3], &gl_blend, sizeof gl_blend);
        list->SetGraphicsRoot32BitConstants(4,4,words,0);
    }
    for (unsigned stage = 0; stage < 2; ++stage)
        if (biased[stage]) list->SetGraphicsRoot32BitConstants(stage ? 6 : 4,2,bias[stage],air::kBufferBiasWord);
    if (!pages.fetched.empty())
        for (auto id : d.color) if (id) {
            const auto& t = live(textures_, "texture", id);
            pages.fetched.erase({t.resource.Get(), t.first_level + t.first_slice * t.resource->GetDesc().MipLevels});
        }
    if (indirect.resource) list->ExecuteIndirect(indirect_signature(d.index_buffer ? D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED : D3D12_INDIRECT_ARGUMENT_TYPE_DRAW),
                                                 1, indirect.resource, indirect.offset + d.indirect_offset, nullptr, 0);
    else if (d.index_buffer) list->DrawIndexedInstanced(count,instances,first_index,base_vertex,base_instance);
    else list->DrawInstanced(count,instances,first,base_instance);
    // D3D12 orders UAV accesses of consecutive draws only through a UAV
    // barrier; later draws and passes then observe these device writes.
    if (writes_uav) {
        D3D12_RESOURCE_BARRIER barrier{D3D12_RESOURCE_BARRIER_TYPE_UAV};
        list->ResourceBarrier(1,&barrier);
    }
}

// The handle a client stored in an argument buffer for one resource member.
// The buffer contents are the guest's: they are read when the commands are
// encoded, which is when Metal's GPU would read them.
uint64_t MetalGraphics::argument_handle(PendingCommands& pending, const IPAMetalBufferBinding& holder, const MetalShaderBinding& arg) {
    if (!holder.handle) throw std::invalid_argument("Metal argument buffer " + std::to_string(arg.argument_buffer) + " is not bound");
    const auto& buffer = live(buffers_, "buffer", holder.handle);
    if (holder.offset > buffer.length || buffer.length - holder.offset < uint64_t(arg.argument_offset) + 8)
        throw std::invalid_argument("Metal argument buffer is shorter than its structure");
    uint64_t stored = 0;
    if (!read_shared(pending, holder.handle, holder.offset + arg.argument_offset, &stored, sizeof stored))
        throw std::invalid_argument("Metal argument buffer without CPU-visible contents (private storage or written on the GPU)");
    return stored;
}

namespace {
bool is_sampler(const MetalShaderBinding& arg) {
    return arg.kind == MetalShaderBinding::Sampler || arg.kind == MetalShaderBinding::ConstantSampler;
}
}

uint32_t MetalGraphics::compute_width() const {
    if (!compute_width_)
        throw std::invalid_argument("MTLComputePipelineState threadExecutionWidth requires a fixed or selectable D3D12 wave width");
    return compute_width_;
}

void MetalGraphics::prepare_compute(uint64_t id) {
    auto& fn = *live(functions_, "function", id);
    if (!fn.profile.starts_with("cs_")) throw std::invalid_argument("Metal compute pipeline needs a kernel function");
    if (fn.compute_state) return;
    std::vector<D3D12_DESCRIPTOR_RANGE> ranges[2];
    for (const auto& arg : fn.bindings) {
        bool sampler = is_sampler(arg);
        if (arg.argument_buffer >= 31 || arg.slot >= (sampler ? 16u : arg.kind == MetalShaderBinding::Buffer ? 31u : 128u))
            throw std::invalid_argument("Metal compute binding index " + std::to_string(arg.slot));
        auto type = sampler ? D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER :
                    arg.writable ? D3D12_DESCRIPTOR_RANGE_TYPE_UAV : D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        UINT space = arg.kind == MetalShaderBinding::Buffer ? 1 : arg.kind == MetalShaderBinding::ConstantSampler ? 2 : 0;
        UINT reg = arg.slot;
        if (arg.level >= 0) space = 16 + arg.slot, reg = UINT(arg.level); // a view of one mipmap level
        // Consecutive registers in consecutive descriptors form one range: an
        // array bound directly is indexed at run time inside a single range.
        auto& list = ranges[sampler];
        UINT offset = 0;
        for (const auto& range : list) offset += range.NumDescriptors;
        if (!list.empty()) {
            auto& last = list.back();
            if (last.RangeType == type && last.RegisterSpace == space && last.BaseShaderRegister + last.NumDescriptors == reg) {
                ++last.NumDescriptors;
                continue;
            }
        }
        list.push_back({type,1,reg,space,offset});
    }
    D3D12_ROOT_PARAMETER params[3]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    // b0, space3: uint3 grid, padding, four sRGB texture-slot masks, buffer offset bias.
    params[0].Constants = {0,3,air::kBufferBiasWord + 2};
    UINT count = 1;
    for (const auto& table : ranges) if (!table.empty()) {
        params[count].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[count++].DescriptorTable = {UINT(table.size()),table.data()};
    }
    D3D12_ROOT_SIGNATURE_DESC desc{count,params,0,nullptr,D3D12_ROOT_SIGNATURE_FLAG_NONE};
    Ptr<ID3DBlob> bytes, error;
    if (FAILED(D3D12SerializeRootSignature(&desc,D3D_ROOT_SIGNATURE_VERSION_1,&bytes,&error)))
        throw std::runtime_error(error ? static_cast<const char*>(error->GetBufferPointer()) : "Metal compute root signature");
    Ptr<ID3D12RootSignature> root;
    if (FAILED(device_->CreateRootSignature(0,bytes->GetBufferPointer(),bytes->GetBufferSize(),IID_PPV_ARGS(&root))))
        throw std::runtime_error("CreateRootSignature for Metal compute");
    D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline{};
    pipeline.pRootSignature = root.Get();
    pipeline.CS = {fn.dxil.data(),fn.dxil.size()};
    if (FAILED(device_->CreateComputePipelineState(&pipeline,IID_PPV_ARGS(&fn.compute_state))))
        throw std::runtime_error("CreateComputePipelineState for " + fn.name);
    fn.compute_root = std::move(root);
}

void MetalGraphics::encode_dispatch(ID3D12GraphicsCommandList* list, PendingCommands& pending, DescriptorTables& pages,
                                    const IPAMetalDispatch& d, ResourceStates& active_states) {
    uint32_t groups[3]{d.groups[0], d.groups[1], d.groups[2]}, grid[3]{d.grid[0], d.grid[1], d.grid[2]};
    BufferView indirect{};
    if (d.indirect_buffer) { // `grid` holds the threadgroup size
        if (read_indirect(pending, d.indirect_buffer, d.indirect_offset, groups)) {
            if (!groups[0] || !groups[1] || !groups[2]) return;
            for (int i = 0; i < 3; ++i) grid[i] *= groups[i];
        } else indirect = readable(pending, d.indirect_buffer, 0);
    }
    auto& heaps = pages.compute;
    pages.bound[0] = pages.bound[1] = nullptr; // this call binds heaps of its own
    auto& fn = *live(functions_, "function", d.function);
    prepare_compute(d.function);
    list->SetPipelineState(fn.compute_state.Get());
    list->SetComputeRootSignature(fn.compute_root.Get());
    list->SetComputeRoot32BitConstants(0,3,grid,0);
    uint32_t srgb_slots[4]{}, bias[2]{};
    constexpr D3D12_DESCRIPTOR_HEAP_TYPE kinds[]{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER};
    UINT sizes[2]{}, offsets[2]{}, active_count = 0;
    ID3D12DescriptorHeap* tables[2]{}, *active[2]{};
    for (const auto& arg : fn.bindings) ++sizes[is_sampler(arg)];
    for (unsigned i = 0; i < 2; ++i) if (sizes[i]) {
        D3D12_DESCRIPTOR_HEAP_DESC desc{kinds[i],sizes[i],D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
        Ptr<ID3D12DescriptorHeap> heap;
        if (FAILED(device_->CreateDescriptorHeap(&desc,IID_PPV_ARGS(&heap)))) throw std::runtime_error("Metal compute descriptor heap");
        tables[i] = active[active_count++] = heap.Get();
        heaps.push_back(std::move(heap));
    }
    if (active_count) list->SetDescriptorHeaps(active_count,active);
    for (UINT i = 0; i < active_count; ++i)
        list->SetComputeRootDescriptorTable(i+1,active[i]->GetGPUDescriptorHandleForHeapStart());
    struct Use { ID3D12Resource* resource; SubresourceRange range; D3D12_RESOURCE_STATES state; };
    std::vector<Use> uses;
    if (indirect.tracked) uses.push_back({indirect.resource, {}, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT});
    for (const auto& arg : fn.bindings) {
        unsigned table = is_sampler(arg);
        auto dst = tables[table]->GetCPUDescriptorHandleForHeapStart();
        UINT step = device_->GetDescriptorHandleIncrementSize(kinds[table]);
        dst.ptr += size_t(offsets[table]++)*step;
        if (arg.kind == MetalShaderBinding::ConstantSampler) {
            auto sampler = constant_sampler(arg.configuration);
            device_->CreateSampler(&sampler,dst);
            continue;
        }
        // A member of an argument buffer is bound from the handle the client
        // stored there: gpuAddress plus offset, or gpuResourceID.
        const bool member = arg.argument_buffer >= 0;
        const uint64_t stored = member ? argument_handle(pending, d.bindings.buffers[arg.argument_buffer], arg) : 0;
        if (arg.kind == MetalShaderBinding::Sampler) {
            auto id = member ? stored : d.bindings.samplers[arg.slot];
            if (id && !samplers_.contains(id)) throw std::invalid_argument("Metal argument buffer holds no gpuResourceID of a sampler");
            auto src = (id ? sampler_descriptors(id, arg.integer_sampler).Get() : default_sampler())->GetCPUDescriptorHandleForHeapStart();
            if (arg.comparison) src.ptr += step;
            device_->CopyDescriptorsSimple(1,dst,src,kinds[table]);
            continue;
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        ID3D12Resource* resource;
        SubresourceRange range;
        bool tracked = true;
        if (arg.kind == MetalShaderBinding::Buffer) {
            auto binding = d.bindings.buffers[arg.slot];
            if (member) binding = {stored >> kMetalAddressOffsetBits, stored & ((uint64_t(1) << kMetalAddressOffsetBits) - 1)};
            if (!binding.handle) { null_view(device_.Get(),arg,dst); continue; }
            if (!buffers_.contains(binding.handle)) throw std::invalid_argument("Metal argument buffer holds no gpuAddress of a buffer");
            auto& buf = live(buffers_, "buffer", binding.handle);
            auto stride = arg.stride ? arg.stride : 4;
            if (binding.offset >= buf.length || binding.offset % stride || (buf.length-binding.offset+3)/stride > UINT_MAX ||
                (arg.stride && buf.length-binding.offset < stride)) throw std::invalid_argument("Metal compute buffer range or stride");
            if (arg.offset_bias) { // air_to_dxil.h kBufferBiasWord
                const auto rest = binding.offset % D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT;
                bias[arg.slot / 16] |= uint32_t(rest / 4) << (arg.slot % 16 * 2);
                binding.offset -= rest;
            }
            const auto source = shader_readable(pending,binding.handle,binding.offset,arg.stride);
            auto first = source.offset/stride;
            auto count = UINT(arg.stride ? (buf.length-binding.offset)/stride : (buf.length-binding.offset+3)/4);
            resource = source.resource;
            tracked = source.tracked;
            srv.Format = uav.Format = arg.stride ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32_TYPELESS;
            srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srv.Buffer = {first,count,arg.stride,arg.stride ? D3D12_BUFFER_SRV_FLAG_NONE : D3D12_BUFFER_SRV_FLAG_RAW};
            uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            uav.Buffer = {first,count,arg.stride,0,arg.stride ? D3D12_BUFFER_UAV_FLAG_NONE : D3D12_BUFFER_UAV_FLAG_RAW};
        } else {
            auto id = member ? stored : d.bindings.textures[arg.slot];
            if (!id) { null_view(device_.Get(),arg,dst); continue; }
            if (!textures_.contains(id)) throw std::invalid_argument("Metal argument buffer holds no gpuResourceID of a texture");
            auto& t = live(textures_, "texture", id);
            resource = t.resource.Get();
            range = t.all;
            activate(list,resource,t.shared->activate);
            if (!arg.writable) device_->CopyDescriptorsSimple(1,dst,texture_srv(t)->GetCPUDescriptorHandleForHeapStart(),kinds[table]);
            else {
                uav = writable_view(t);
                if (arg.level > 0) {
                    // Levels past the view's are left unbound: Metal leaves such writes undefined.
                    const auto desc = resource->GetDesc();
                    const UINT levels = t.all.levels ? t.all.levels : desc.MipLevels - std::min<UINT>(desc.MipLevels, t.first_level);
                    if (UINT(arg.level) >= levels) { device_->CreateUnorderedAccessView(nullptr,nullptr,&uav,dst); continue; }
                    auto& slice = uav.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2D ? uav.Texture2D.MipSlice :
                                  uav.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE2DARRAY ? uav.Texture2DArray.MipSlice : uav.Texture3D.MipSlice;
                    slice += UINT(arg.level);
                    if (uav.ViewDimension == D3D12_UAV_DIMENSION_TEXTURE3D) uav.Texture3D.WSize = UINT(-1);
                }
                if (uav.Format != texture_format(t.descriptor.format)) {
                    if (!arg.srgb_uav) throw std::invalid_argument("Metal shader lacks sRGB UAV conversion");
                    srgb_slots[arg.slot / 32] |= 1u << (arg.slot % 32);
                }
            }
        }
        auto state = arg.writable ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        if (tracked) {
            bool known = false;
            for (auto& use : uses) {
                if (use.resource != resource || !use.range.overlaps(range)) continue;
                if (use.state != state && (use.state | state) & D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
                    throw std::invalid_argument("Metal compute simultaneous SRV and UAV on one resource");
                state = use.state |= state;
                known |= use.range == range;
            }
            if (!known) uses.push_back({resource, range, state});
        }
        if (arg.writable) device_->CreateUnorderedAccessView(resource,nullptr,&uav,dst);
        else if (arg.kind == MetalShaderBinding::Buffer) device_->CreateShaderResourceView(resource,&srv,dst);
    }
    list->SetComputeRoot32BitConstants(0,4,srgb_slots,4);
    list->SetComputeRoot32BitConstants(0,2,bias,air::kBufferBiasWord);
    for (const auto& use : uses) active_states.use(use.resource, use.range, use.state);
    active_states.flush(list);
    if (indirect.resource) {
        list->ExecuteIndirect(indirect_signature(D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH), 1, indirect.resource, indirect.offset + d.indirect_offset, nullptr, 0);
        return;
    }
    for (auto n : groups) if (n > D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION)
        throw std::invalid_argument("D3D12 dispatch group count exceeds 65535");
    list->Dispatch(groups[0],groups[1],groups[2]);
}
} // namespace ipa
