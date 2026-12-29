#include "d3d12_pipeline_library.h"
#include "graphics_cache.h"
#include "d3d12_tessellation.h"
#include "air_to_dxil.h"
#include <algorithm>
#include <condition_variable>
#include <array>
#include <atomic>
#include <cstdio>
#include <d3d12sdklayers.h>
#include <cstring>
#include <cmath>
#include <fstream>
#include <stdexcept>
#include <thread>
#include <bcrypt.h>

namespace ipa {
namespace {
DXGI_FORMAT vertex_format(uint32_t f) {
    // MTLVertexDescriptor.h. Native IA fetch requires an exact component layout.
    // The translated vertex function reads the others (ipa_fetched_vertex_format).
    switch (f) {
    case 1: return DXGI_FORMAT_R8G8_UINT;
    case 3: return DXGI_FORMAT_R8G8B8A8_UINT;
    case 4: return DXGI_FORMAT_R8G8_SINT;
    case 6: return DXGI_FORMAT_R8G8B8A8_SINT;
    case 7: return DXGI_FORMAT_R8G8_UNORM;
    case 9: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case 10: return DXGI_FORMAT_R8G8_SNORM;
    case 12: return DXGI_FORMAT_R8G8B8A8_SNORM;
    case 13: return DXGI_FORMAT_R16G16_UINT;
    case 15: return DXGI_FORMAT_R16G16B16A16_UINT;
    case 16: return DXGI_FORMAT_R16G16_SINT;
    case 18: return DXGI_FORMAT_R16G16B16A16_SINT;
    case 19: return DXGI_FORMAT_R16G16_UNORM;
    case 21: return DXGI_FORMAT_R16G16B16A16_UNORM;
    case 22: return DXGI_FORMAT_R16G16_SNORM;
    case 24: return DXGI_FORMAT_R16G16B16A16_SNORM;
    case 25: return DXGI_FORMAT_R16G16_FLOAT;
    case 27: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case 28: return DXGI_FORMAT_R32_FLOAT;
    case 29: return DXGI_FORMAT_R32G32_FLOAT;
    case 30: return DXGI_FORMAT_R32G32B32_FLOAT;
    case 31: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case 32: return DXGI_FORMAT_R32_SINT;
    case 33: return DXGI_FORMAT_R32G32_SINT;
    case 34: return DXGI_FORMAT_R32G32B32_SINT;
    case 35: return DXGI_FORMAT_R32G32B32A32_SINT;
    case 36: return DXGI_FORMAT_R32_UINT;
    case 37: return DXGI_FORMAT_R32G32_UINT;
    case 38: return DXGI_FORMAT_R32G32B32_UINT;
    case 39: return DXGI_FORMAT_R32G32B32A32_UINT;
    case 41: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case 42: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case 45: return DXGI_FORMAT_R8_UINT;
    case 46: return DXGI_FORMAT_R8_SINT;
    case 47: return DXGI_FORMAT_R8_UNORM;
    case 48: return DXGI_FORMAT_R8_SNORM;
    case 49: return DXGI_FORMAT_R16_UINT;
    case 50: return DXGI_FORMAT_R16_SINT;
    case 51: return DXGI_FORMAT_R16_UNORM;
    case 52: return DXGI_FORMAT_R16_SNORM;
    case 53: return DXGI_FORMAT_R16_FLOAT;
    case 54: return DXGI_FORMAT_R11G11B10_FLOAT;
    default: throw std::invalid_argument("MTLVertexFormat " + std::to_string(f));
    }
}

D3D12_BLEND blend_factor(uint32_t f, bool alpha) {
    // MTLRenderPipeline.h: RGB constant alpha is a distinct blend operation;
    // D3D12_BLEND_BLEND_FACTOR uses the corresponding channel. A pipeline that
    // blends RGB with the constant alpha is drawn with that in every channel
    // (Pipeline::blend_alpha).
    constexpr D3D12_BLEND factors[] = {D3D12_BLEND_ZERO, D3D12_BLEND_ONE,
        D3D12_BLEND_SRC_COLOR, D3D12_BLEND_INV_SRC_COLOR, D3D12_BLEND_SRC_ALPHA, D3D12_BLEND_INV_SRC_ALPHA,
        D3D12_BLEND_DEST_COLOR, D3D12_BLEND_INV_DEST_COLOR, D3D12_BLEND_DEST_ALPHA, D3D12_BLEND_INV_DEST_ALPHA,
        D3D12_BLEND_SRC_ALPHA_SAT, D3D12_BLEND_BLEND_FACTOR, D3D12_BLEND_INV_BLEND_FACTOR,
        D3D12_BLEND_BLEND_FACTOR, D3D12_BLEND_INV_BLEND_FACTOR, D3D12_BLEND_SRC1_COLOR,
        D3D12_BLEND_INV_SRC1_COLOR, D3D12_BLEND_SRC1_ALPHA, D3D12_BLEND_INV_SRC1_ALPHA};
    if (f >= std::size(factors)) throw std::invalid_argument("MTLBlendFactor " + std::to_string(f));
    if (alpha && (f == 2 || f == 3 || f == 6 || f == 7 || f == 15 || f == 16)) f += 2;
    return factors[f];
}

D3D12_BLEND_OP blend_operation(uint32_t op) {
    if (op > 4) throw std::invalid_argument("MTLBlendOperation " + std::to_string(op));
    return D3D12_BLEND_OP(D3D12_BLEND_OP_ADD + op);
}
}

namespace {
using GraphicsDesc = D3D12_GRAPHICS_PIPELINE_STATE_DESC;
using Bytes = std::vector<uint8_t>;
using Digest = std::array<uint8_t, 32>;

std::wstring pipeline_name(const Digest& digest) {
    std::wstring name;
    for (auto b : digest) { name += L"0123456789abcdef"[b >> 4]; name += L"0123456789abcdef"[b & 15]; }
    return name;
}

// A pointer-free description. The five bytecode ranges follow the input
// elements. Keep the shader bytes too: a library name alone cannot load a PSO.
struct Recipe {
    Digest name;
    D3D12_BLEND_DESC blend;
    UINT mask;
    D3D12_RASTERIZER_DESC raster;
    D3D12_DEPTH_STENCIL_DESC depth;
    UINT elements;
    D3D12_INDEX_BUFFER_STRIP_CUT_VALUE cut;
    D3D12_PRIMITIVE_TOPOLOGY_TYPE topology;
    UINT targets;
    DXGI_FORMAT formats[8], depth_format;
    DXGI_SAMPLE_DESC samples;
    UINT sizes[5];
};
struct Attribute {
    UINT index;
    DXGI_FORMAT format;
    UINT slot, offset;
    D3D12_INPUT_CLASSIFICATION classification;
    UINT rate;
};
constexpr size_t max_recipes = 256, max_bytes = 16 << 20;

Bytes describe(const Digest& name, const GraphicsDesc& d) {
    if (d.StreamOutput.NumEntries || d.StreamOutput.NumStrides || d.StreamOutput.RasterizedStream ||
        d.NodeMask || d.CachedPSO.CachedBlobSizeInBytes || d.Flags || d.InputLayout.NumElements > 32) return {};
    Recipe r{};
    r.name = name;
    r.blend = d.BlendState;
    r.mask = d.SampleMask;
    r.raster = d.RasterizerState;
    r.depth = d.DepthStencilState;
    r.elements = d.InputLayout.NumElements;
    r.cut = d.IBStripCutValue;
    r.topology = d.PrimitiveTopologyType;
    r.targets = d.NumRenderTargets;
    std::copy_n(d.RTVFormats, 8, r.formats);
    r.depth_format = d.DSVFormat;
    r.samples = d.SampleDesc;
    const D3D12_SHADER_BYTECODE shaders[]{d.VS,d.PS,d.GS,d.HS,d.DS};
    size_t size = sizeof r + sizeof(Attribute) * r.elements;
    for (unsigned i = 0; i < 5; ++i) {
        if (shaders[i].BytecodeLength > max_bytes - size) return {};
        size += r.sizes[i] = UINT(shaders[i].BytecodeLength);
    }
    Bytes bytes(size);
    auto* p = bytes.data();
    std::memcpy(p, &r, sizeof r);
    p += sizeof r;
    for (unsigned i = 0; i < r.elements; ++i) {
        const auto& a = d.InputLayout.pInputElementDescs[i];
        if (std::strcmp(a.SemanticName, "ATTR")) return {};
        const Attribute item{a.SemanticIndex,a.Format,a.InputSlot,a.AlignedByteOffset,a.InputSlotClass,a.InstanceDataStepRate};
        std::memcpy(p, &item, sizeof item);
        p += sizeof item;
    }
    for (auto& s : shaders) if (s.BytecodeLength) {
        std::memcpy(p, s.pShaderBytecode, s.BytecodeLength);
        p += s.BytecodeLength;
    }
    return bytes;
}

struct Decoded {
    GraphicsDesc desc{};
    D3D12_INPUT_ELEMENT_DESC attributes[32]{};
    Digest name{};

    bool read(std::span<const uint8_t> bytes) {
        Recipe r;
        if (bytes.size() < sizeof r) return false;
        std::memcpy(&r, bytes.data(), sizeof r);
        bytes = bytes.subspan(sizeof r);
        if (r.elements > std::size(attributes) || r.targets > 8 || !r.sizes[0] ||
            bytes.size() < r.elements * sizeof(Attribute) || bool(r.sizes[3]) != bool(r.sizes[4])) return false;
        name = r.name;
        desc.BlendState = r.blend;
        desc.SampleMask = r.mask;
        desc.RasterizerState = r.raster;
        desc.DepthStencilState = r.depth;
        desc.InputLayout = {attributes,r.elements};
        desc.IBStripCutValue = r.cut;
        desc.PrimitiveTopologyType = r.topology;
        desc.NumRenderTargets = r.targets;
        std::copy_n(r.formats, 8, desc.RTVFormats);
        desc.DSVFormat = r.depth_format;
        desc.SampleDesc = r.samples;
        for (unsigned i = 0; i < r.elements; ++i) {
            Attribute a;
            std::memcpy(&a, bytes.data(), sizeof a);
            bytes = bytes.subspan(sizeof a);
            if (a.slot >= 32) return false;
            attributes[i] = {"ATTR",a.index,a.format,a.slot,a.offset,a.classification,a.rate};
        }
        D3D12_SHADER_BYTECODE* shaders[]{&desc.VS,&desc.PS,&desc.GS,&desc.HS,&desc.DS};
        for (unsigned i = 0; i < 5; ++i) if (auto n = r.sizes[i]) {
            if (n > bytes.size()) return false;
            *shaders[i] = {bytes.data(),n};
            bytes = bytes.subspan(n);
        }
        return bytes.empty();
    }
};
// The native D3D12 blob follows the header, then length-prefixed recipes
// in order of first use. Older files contain only the native blob.
struct Header {
    char magic[8] = {'I','P','A','P','S','O','0','1'};
    Digest checksum;
    uint64_t driver_size;
};
bool checksum(std::span<const uint8_t> bytes, Digest& digest) {
    return bytes.size() <= UINT32_MAX &&
        BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, const_cast<PUCHAR>(bytes.data()),
                   ULONG(bytes.size()), digest.data(), ULONG(digest.size())) >= 0;
}
}

bool MetalGraphics::PipelineLibrary::persist() {
    Header header{};
    Bytes bytes;
    {
        std::lock_guard lock(mutex);
        header.driver_size = library->GetSerializedSize();
        if (!header.driver_size || header.driver_size > 512 * 1024 * 1024 - sizeof header - max_bytes) return false;
        bytes.resize(sizeof header + header.driver_size);
        if (FAILED(library->Serialize(bytes.data() + sizeof header, header.driver_size))) return false;
        std::lock_guard guard(ready_mutex);
        bytes.insert(bytes.end(), recipes.begin(), recipes.end());
    }
    std::memcpy(bytes.data(), &header, sizeof header);
    if (!checksum(std::span<const uint8_t>(bytes).subspan(offsetof(Header, driver_size)), header.checksum)) return false;
    std::memcpy(bytes.data(), &header, sizeof header);
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    // Guest processes can save different libraries from the same host
    // process. Only publish a complete file from this particular writer.
    auto partial = path;
    partial += L"." + std::to_wstring(GetCurrentProcessId()) + L"." + std::to_wstring(GetCurrentThreadId()) + L".tmp";
    std::ofstream out(partial, std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
    out.close();
    if (out && MoveFileExW(partial.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING)) return true;
    std::filesystem::remove(partial, ec);
    return false;
}

void MetalGraphics::PipelineLibrary::remember(const Digest& name, const Bytes& recipe, bool known) noexcept {
    if (recipe.empty() || used.size() >= max_recipes ||
        recipes.size() + sizeof(UINT) + recipe.size() > max_bytes) return;
    try {
        if (!used.insert(name).second) return;
        const auto offset = recipes.size();
        const auto size = UINT(recipe.size());
        recipes.resize(offset + sizeof size + size);
        std::memcpy(recipes.data() + offset, &size, sizeof size);
        std::memcpy(recipes.data() + offset + sizeof size, recipe.data(), size);
        // A snapshot taken mid-session lacks any later first uses,
        // even those prepared from the old snapshot.
        if (!known || replaced) mark_dirty();
    } catch (...) {} // saving a recipe is optional
}

void MetalGraphics::open_pipeline_library(const std::filesystem::path& directory, bool prewarm,
                                          const std::filesystem::path& common, const std::filesystem::path& earlier) {
    Ptr<ID3D12Device1> device;
    if (FAILED(device_.As(&device))) return;
    auto open = [&](const std::filesystem::path& dir, bool shared) -> std::shared_ptr<PipelineLibrary> {
        auto cache = std::make_shared<PipelineLibrary>();
        cache->path = dir / L"graphics-pipelines.bin";
        auto source = cache->path;
        if (!shared && !common.empty()) {
            // A pre-split installation only has the old shared file. Seed the
            // first private library from it until public preparation has run.
            std::error_code ec;
            if (!std::filesystem::exists(source, ec) && !std::filesystem::exists(common / source.filename(), ec))
                source = earlier / source.filename();
        }
        if (std::ifstream in(source, std::ios::binary | std::ios::ate); in) {
            const std::streamoff size = in.tellg();
            if (size > 0 && size <= 512 * 1024 * 1024) {
                cache->loaded.resize(size_t(size));
                if (!in.seekg(0).read(reinterpret_cast<char*>(cache->loaded.data()), size)) cache->loaded.clear();
            }
        }
        std::span<const uint8_t> driver(cache->loaded), recipes;
        Header header;
        if (driver.size() >= 6 && !std::memcmp(driver.data(), header.magic, 6)) {
            const auto cache_span = driver;
            auto data = driver;
            driver = {};
            if (data.size() >= sizeof header && !std::memcmp(data.data(), header.magic, sizeof header.magic)) {
                std::memcpy(&header, data.data(), sizeof header);
                data = data.subspan(sizeof header);
                Digest hash;
                if (header.driver_size <= data.size() && data.size() - header.driver_size <= max_bytes &&
                    checksum(cache_span.subspan(offsetof(Header, driver_size)), hash) && hash == header.checksum) {
                    driver = data.first(header.driver_size);
                    recipes = data.subspan(header.driver_size);
                }
            }
        }
        if (shared && recipes.empty()) return {};
        auto hr = driver.empty() ? E_FAIL : device->CreatePipelineLibrary(driver.data(), driver.size(), IID_PPV_ARGS(&cache->library));
        if (FAILED(hr)) {
            // D3D12_ERROR_ADAPTER_NOT_FOUND, D3D12_ERROR_DRIVER_VERSION_MISMATCH or damaged bytes: start again.
            if (shared) {
                // Retain the checksummed, pointer-free recipes across a driver change.
                if (hr != D3D12_ERROR_ADAPTER_NOT_FOUND && hr != D3D12_ERROR_DRIVER_VERSION_MISMATCH) return {};
                cache->rebuild = true;
            } else {
                recipes = {};
                cache->loaded.clear();
            }
            if (FAILED(device->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&cache->library)))) return {};
        }
        cache->stored = recipes;
        return cache;
    };
    auto cache = open(directory, false);
    if (!cache) return;
    if (!common.empty()) cache->common = open(common, true);
    cache->record_hits = prewarm;
    library_ = std::move(cache);
    // Only the application device opened ahead of time needs a worker.
    // Other guest processes may open Metal just to query the adapter.
    if (!prewarm || (!library_->common && library_->stored.empty())) return;
    try {
        prewarm_ = std::jthread([this](std::stop_token stop) {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
            auto warm = [&](PipelineLibrary& source) {
                auto recipes = source.stored;
                for (size_t i = 0; i < max_recipes && recipes.size() >= sizeof(UINT) && !stop.stop_requested(); ++i) {
                    UINT size;
                    std::memcpy(&size, recipes.data(), sizeof size);
                    recipes = recipes.subspan(sizeof size);
                    if (size > recipes.size()) return;
                    auto recipe = recipes.first(size);
                    recipes = recipes.subspan(size);
                    Decoded item;
                    if (!item.read(recipe)) return;
                    const bool patch = item.desc.HS.BytecodeLength != 0;
                    std::call_once(patch ? patch_root_once_ : graphics_root_once_, [this,patch] { initialize_graphics_root(patch); });
                    item.desc.pRootSignature = patch ? patch_root_.Get() : graphics_root_.Get();
                    const auto name = pipeline_name(item.name);
                    if (source.common) {
                        std::lock_guard guard(source.common->ready_mutex);
                        if (source.common->ready.contains(item.name)) continue;
                    }
                    while (auto n = source.waiting.load()) source.waiting.wait(n);
                    std::lock_guard lock(source.mutex);
                    {
                        std::lock_guard guard(source.ready_mutex);
                        if (source.used.contains(item.name)) continue;
                    }
                    Ptr<ID3D12PipelineState> state;
                    if (source.rebuild) {
                        if (FAILED(device_->CreateGraphicsPipelineState(&item.desc, IID_PPV_ARGS(&state))) ||
                            FAILED(source.library->StorePipeline(name.c_str(), state.Get()))) return;
                    } else if (FAILED(source.library->LoadGraphicsPipeline(name.c_str(), &item.desc, IID_PPV_ARGS(&state)))) {
                        continue;
                    }
                    std::lock_guard guard(source.ready_mutex);
                    source.ready.emplace(item.name, PipelineLibrary::Prepared{recipe,std::move(state)});
                }
                if (source.rebuild && recipes.empty() && !stop.stop_requested()) {
                    // Compete for publication only after a complete rebuild.
                    auto path = source.path.parent_path() / L"writer.lock";
                    auto handle = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                    if (handle == INVALID_HANDLE_VALUE) return;
                    try {
                        // A preparation job could have published newer recipes
                        // while the driver was working. Never replace that snapshot.
                        std::ifstream in(source.path, std::ios::binary | std::ios::ate);
                        Header old{};
                        if (in && std::streamoff(in.tellg()) == std::streamoff(source.loaded.size()) &&
                            in.seekg(0).read(reinterpret_cast<char*>(&old), sizeof old) &&
                            !std::memcmp(&old, source.loaded.data(), sizeof old)) {
                            in.close();
                            source.recipes.assign(source.stored.begin(), source.stored.end());
                            source.persist();
                        }
                    } catch (...) {}
                    CloseHandle(handle);
                }
            };
            try {
                if (library_->common) warm(*library_->common);
                warm(*library_);
            } catch (...) {} // fall back to the ordinary on-demand path
        });
    } catch (...) {}
}

// D3D12_GRAPHICS_PIPELINE_STATE_DESC has one pair of stencil masks. Masks for each face need a pipeline state stream.
HRESULT MetalGraphics::create_faces_state(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc, const D3D12_DEPTH_STENCIL_DESC2& masks,
                                          Ptr<ID3D12PipelineState>& state) {
    if (!stencil_faces_) throw std::invalid_argument("Metal per-face stencil masks on a D3D12 device with one pair for both");
    const auto& one = desc.DepthStencilState;
    const auto face = [&](const D3D12_DEPTH_STENCILOP_DESC& f, const D3D12_DEPTH_STENCILOP_DESC1& m) {
        return D3D12_DEPTH_STENCILOP_DESC1{f.StencilFailOp, f.StencilDepthFailOp, f.StencilPassOp, f.StencilFunc,
                                           m.StencilReadMask, m.StencilWriteMask};
    };
    const D3D12_DEPTH_STENCIL_DESC2 depth{one.DepthEnable, one.DepthWriteMask, one.DepthFunc, one.StencilEnable,
                                    face(one.FrontFace, masks.FrontFace), face(one.BackFace, masks.BackFace), FALSE};
    D3D12_RT_FORMAT_ARRAY targets{{}, desc.NumRenderTargets};
    std::copy(std::begin(desc.RTVFormats), std::end(desc.RTVFormats), targets.RTFormats);
    struct alignas(void*) {
        alignas(void*) D3D12_PIPELINE_STATE_SUBOBJECT_TYPE root_type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE; ID3D12RootSignature* root;
        alignas(void*) D3D12_PIPELINE_STATE_SUBOBJECT_TYPE vs_type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS; D3D12_SHADER_BYTECODE vs;
        alignas(void*) D3D12_PIPELINE_STATE_SUBOBJECT_TYPE hs_type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_HS; D3D12_SHADER_BYTECODE hs;
        alignas(void*) D3D12_PIPELINE_STATE_SUBOBJECT_TYPE ds_type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DS; D3D12_SHADER_BYTECODE ds;
        alignas(void*) D3D12_PIPELINE_STATE_SUBOBJECT_TYPE ps_type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS; D3D12_SHADER_BYTECODE ps;
        alignas(void*) D3D12_PIPELINE_STATE_SUBOBJECT_TYPE gs_type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_GS; D3D12_SHADER_BYTECODE gs;
        alignas(void*) D3D12_PIPELINE_STATE_SUBOBJECT_TYPE blend_type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_BLEND; D3D12_BLEND_DESC blend;
        alignas(void*) D3D12_PIPELINE_STATE_SUBOBJECT_TYPE mask_type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_MASK; UINT mask;
        alignas(void*) D3D12_PIPELINE_STATE_SUBOBJECT_TYPE raster_type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER; D3D12_RASTERIZER_DESC raster;
        alignas(void*) D3D12_PIPELINE_STATE_SUBOBJECT_TYPE depth_type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL2; D3D12_DEPTH_STENCIL_DESC2 depth;
        alignas(void*) D3D12_PIPELINE_STATE_SUBOBJECT_TYPE input_type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_INPUT_LAYOUT; D3D12_INPUT_LAYOUT_DESC input;
        alignas(void*) D3D12_PIPELINE_STATE_SUBOBJECT_TYPE cut_type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_IB_STRIP_CUT_VALUE; D3D12_INDEX_BUFFER_STRIP_CUT_VALUE cut;
        alignas(void*) D3D12_PIPELINE_STATE_SUBOBJECT_TYPE topology_type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY; D3D12_PRIMITIVE_TOPOLOGY_TYPE topology;
        alignas(void*) D3D12_PIPELINE_STATE_SUBOBJECT_TYPE targets_type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS; D3D12_RT_FORMAT_ARRAY targets;
        alignas(void*) D3D12_PIPELINE_STATE_SUBOBJECT_TYPE format_type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL_FORMAT; DXGI_FORMAT format;
        alignas(void*) D3D12_PIPELINE_STATE_SUBOBJECT_TYPE samples_type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_SAMPLE_DESC; DXGI_SAMPLE_DESC samples;
    } stream{.root = desc.pRootSignature, .vs = desc.VS, .hs = desc.HS, .ds = desc.DS, .ps = desc.PS, .gs = desc.GS, .blend = desc.BlendState, .mask = desc.SampleMask,
             .raster = desc.RasterizerState, .depth = depth, .input = desc.InputLayout, .cut = desc.IBStripCutValue,
             .topology = desc.PrimitiveTopologyType, .targets = targets, .format = desc.DSVFormat, .samples = desc.SampleDesc};
    const D3D12_PIPELINE_STATE_STREAM_DESC streams{sizeof stream, &stream};
    Ptr<ID3D12Device2> device;
    const auto hr = device_->QueryInterface(IID_PPV_ARGS(&device));
    return FAILED(hr) ? hr : device->CreatePipelineState(&streams, IID_PPV_ARGS(&state));
}

HRESULT MetalGraphics::create_graphics_state(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc, std::span<const uint8_t> key,
                                             std::span<const uint8_t> variant, Ptr<ID3D12PipelineState>& state) {
    if (!library_) return device_->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&state));
    static constexpr char layout[] = "graphics-root-4"; // bump together with initialize_graphics_root
    Digest digest;
    BCRYPT_HASH_HANDLE hash = nullptr;
    bool named = BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &hash, nullptr, 0, nullptr, 0, 0) >= 0;
    auto add = [&](const void* data, size_t size) {
        uint64_t length = size;
        named = named && BCryptHashData(hash, reinterpret_cast<PUCHAR>(&length), sizeof length, 0) >= 0 &&
                (!size || BCryptHashData(hash, static_cast<PUCHAR>(const_cast<void*>(data)), ULONG(size), 0) >= 0);
    };
    add(layout, sizeof layout);
    add(key.data(), key.size());
    add(variant.data(), variant.size());
    named = named && BCryptFinishHash(hash, digest.data(), ULONG(digest.size()), 0) >= 0;
    if (hash) BCryptDestroyHash(hash);
    if (!named) return device_->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&state));
    const auto name = pipeline_name(digest);
    Bytes recipe;
    try { recipe = describe(digest, desc); } catch (...) {}
    static const bool trace = std::getenv("IPA_TRACE_AIR") != nullptr;
    const auto report = [&](const char* kind) {
        if (trace) std::fprintf(stderr, "[graphics-pso] key=%.16ls source=%s variant=%d\n", name.c_str(), kind, int(!variant.empty()));
    };
    if (library_->common && library_->common->take(digest, recipe, state)) {
        report("public");
        return S_OK;
    }
    if (library_->take(digest, recipe, state)) {
        report("local");
        return S_OK;
    }
    {
        auto lock = library_->foreground();
        if (library_->take(digest, recipe, state)) { report("local"); return S_OK; }
        // E_INVALIDARG: no such name, or an entry with a different description.
        if (SUCCEEDED(library_->library->LoadGraphicsPipeline(name.c_str(), &desc, IID_PPV_ARGS(&state)))) {
            std::lock_guard guard(library_->ready_mutex);
            report("load");
            if (library_->record_hits) library_->remember(digest, recipe, false);
            return S_OK;
        }
    }
    report("create");
    auto hr = device_->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&state));
    if (FAILED(hr)) return hr;
    auto lock = library_->foreground();
    if (SUCCEEDED(library_->library->StorePipeline(name.c_str(), state.Get()))) {
        std::lock_guard guard(library_->ready_mutex);
        library_->remember(digest, recipe, false);
        library_->mark_dirty();
    }
    return hr;
}

void MetalGraphics::finish_pipeline_library() {
    if (prewarm_.joinable()) {
        prewarm_.request_stop();
        prewarm_.join();
    }
    save_pipeline_library(true);
    if (library_ && library_->record_hits && graphics_cache::preparing) {
        std::lock_guard guard(library_->ready_mutex);
        graphics_cache::pipelines_ok = !library_->dirty && !library_->recipes.empty();
    }
}

void MetalGraphics::save_pipeline_library(bool flush) {
    if (!library_) return;
    {
        std::unique_lock lock(library_->ready_mutex, std::defer_lock);
        if (flush) {
            lock.lock();
            library_->saved.wait(lock, [&] { return !library_->saving; });
        } else if (!lock.try_lock() || library_->saving ||
                   std::chrono::steady_clock::now() - library_->changed < std::chrono::seconds(2)) return;
        if (!library_->dirty) return;
        library_->dirty = false;
        library_->replaced = true;
        library_->saving = true;
    }
    const auto finish = [cache = library_](bool saved) {
        std::lock_guard lock(cache->ready_mutex);
        cache->saving = false;
        cache->saved.notify_all();
        if (!saved) {
            cache->dirty = true;
            cache->changed = std::chrono::steady_clock::now();
        }
    };
    // Cache persistence is optional. Allocation failure in a detached
    // thread would otherwise terminate the entire runner.
    try {
        auto persist = [cache = library_, finish] {
            bool saved = false;
            try { saved = cache->persist(); }
            catch (...) {}
            finish(saved);
        };
        if (flush) persist();
        else std::thread(persist).detach();
    } catch (...) { finish(false); }
}

void MetalGraphics::initialize_graphics_root(bool patch) {
    auto& root = patch ? patch_root_ : graphics_root_;
    // msl_to_hlsl emits t/u in space0 for textures, space1 for buffers.
    // Dynamic samplers occupy space0, constexpr samplers space2. Vertex and
    // fragment bindings have independent namespaces in Metal.
    // Translated AIR adds the colour attachments that a fragment function
    // reads (t, or u for ordered views, in space4) and the base vertex and
    // base instance (b0, space3).
    constexpr D3D12_DESCRIPTOR_RANGE views[] = {
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV,128,0,0,0}, {D3D12_DESCRIPTOR_RANGE_TYPE_SRV,31,0,1,128},
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV,128,0,0,159}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV,31,0,1,287},
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV,8,0,4,318}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV,8,0,4,326}};
    constexpr D3D12_DESCRIPTOR_RANGE samplers[] = {
        {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER,16,0,0,0}, {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER,16,0,2,16}};
    D3D12_ROOT_PARAMETER tables[9]{};
    for (unsigned i = 0; i < 4; ++i) {
        tables[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        tables[i].DescriptorTable = i % 2 ? D3D12_ROOT_DESCRIPTOR_TABLE{2,samplers} :
                                             D3D12_ROOT_DESCRIPTOR_TABLE{6,views};
        tables[i].ShaderVisibility = i < 2 ? D3D12_SHADER_VISIBILITY_VERTEX : D3D12_SHADER_VISIBILITY_PIXEL;
    }
    // Vertex: base vertex, base instance, depth flip (air_to_dxil.h
    // Translation), then at words 8 and 9 the buffer offset bias (also pixel).
    tables[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    tables[4].Constants = {0,3,air::kBufferBiasWord + 2};
    tables[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    tables[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    tables[5].Constants = {0,3,2}; // inverse viewport dimensions for point sprites
    tables[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_GEOMETRY;
    tables[6].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    tables[6].Constants = {0,3,air::kBufferBiasWord + 2};
    tables[6].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    if (patch) {
        // The post-tessellation vertex function applies viewport transforms.
        tables[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_DOMAIN;
        tessellation::parameters(tables[7], tables[8]);
    }
    D3D12_ROOT_SIGNATURE_DESC desc{patch ? 9u : 7u,tables,0,nullptr,D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
    Ptr<ID3DBlob> bytes, error;
    if (FAILED(D3D12SerializeRootSignature(&desc,D3D_ROOT_SIGNATURE_VERSION_1,&bytes,&error)))
        throw std::runtime_error(error ? static_cast<const char*>(error->GetBufferPointer()) : "Metal graphics root signature");
    if (FAILED(device_->CreateRootSignature(0,bytes->GetBufferPointer(),bytes->GetBufferSize(),IID_PPV_ARGS(&root))))
        throw std::runtime_error("CreateRootSignature for Metal graphics stages");
}

uint64_t MetalGraphics::new_pipeline(const IPAMetalPipelineInfo& info, MetalLock* lock) {
    auto vertex = live(functions_, "function", info.vertex);
    auto fragment = info.fragment ? live(functions_, "function", info.fragment) : nullptr;
    if (!vertex->profile.starts_with("vs_") || (fragment && !fragment->profile.starts_with("ps_"))) return 0;
    if (std::getenv("IPA_TRACE_AIR"))
        std::fprintf(stderr, "[graphics-stages] vs=%.16s ps=%.16s\n", vertex->digest.c_str(), fragment ? fragment->digest.c_str() : "-");
    if (const char* v = std::getenv("IPA_METAL_TRACE"); v && v[0] == '2')
        std::fprintf(stderr, "[metal-pipe] next=%llu vs=%s fs=%s color=%u mask=%x blend=%u %u/%u/%u depth=%u stencil=%u samples=%u dswd=%u\n",
                     (unsigned long long)next_handle_, vertex->name.c_str(), fragment ? fragment->name.c_str() : "-",
                     info.colors[0].format, info.colors[0].mask, info.colors[0].blend, info.colors[0].src_rgb, info.colors[0].dst_rgb,
                     info.colors[0].rgb_op, info.depth_format, info.stencil_format, info.samples, info.depth_stencil_write_disabled);
    if (const char* v = std::getenv("IPA_METAL_TRACE"); v && v[0] == '2')
        for (unsigned i = 0; i < 31; ++i)
            if (info.attributes[i].format)
                std::fprintf(stderr, "[metal-pipe]   attr %u format=%u offset=%u slot=%u stride=%u step=%u\n", i, info.attributes[i].format,
                             info.attributes[i].offset, info.attributes[i].slot, info.layouts[info.attributes[i].slot % 31].stride,
                             info.layouts[info.attributes[i].slot % 31].step);
    const auto& tess = info.tessellation;
    if (bool(tess.type) != bool(vertex->linkage.hull_offset) || tess.type > 2 ||
        (tess.type && ((info.topology && info.topology != 3) || tess.format || tess.step > 3 ||
                       tess.index_type > 2 || tess.winding > 1 || tess.partition > 3 ||
                       !tess.maximum || tess.maximum > 64 || !vertex->bindings.empty()))) return 0;
    // SPI clipDistanceEnableMask: D3D12 clips with every SV_ClipDistance the
    // vertex function writes, so each one it writes must be enabled.
    if ((info.clip_distances & 0xff) != 0xff) {
        if (!vertex->linkage.clip_distances)
            throw std::invalid_argument("Metal clipDistanceEnableMask with a vertex function compiled from source");
        const unsigned written = (1u << *vertex->linkage.clip_distances) - 1;
        if ((info.clip_distances & written) != written)
            throw std::invalid_argument("Metal clipDistanceEnableMask disables a clip distance of " + vertex->name);
    }
    // A colour attachment in a format that 21D61 Metal names but this backend
    // does not implement (format_name) makes a valid pipeline that cannot
    // draw: it has no D3D12 state and a draw with it stops.
    for (const auto& c : info.colors) {
        if (!c.format) continue;
        const char* name = nullptr;
        try {
            texture_format(c.format);
            continue;
        } catch (const std::invalid_argument&) {
            name = format_name(c.format);
            if (!name) throw;
        }
        if (info.topology > 3 || !info.samples) return 0;
        auto pipeline = std::make_shared<Pipeline>();
        pipeline->info = info;
        pipeline->vertex = std::move(vertex);
        if (info.rasterization) pipeline->fragment = std::move(fragment);
        pipeline->unexecutable = std::string("render target MTLPixelFormat") + name + " (" + std::to_string(c.format) + ") is not implemented";
        auto id = next_handle_++;
        pipelines_.emplace(id, std::move(pipeline));
        return id;
    }
    // Use executable digests instead of temporary MTLLibrary/MTLFunction IDs.
    // The bridge structure is zero initialized before filling descriptor fields.
    auto normalized = info;
    normalized.vertex = normalized.fragment = 0;
    // Keep the ABI 27 key (including zero tail padding) for ordinary draws.
    const size_t bytes = offsetof(IPAMetalPipelineInfo, tessellation) + (tess.type ? sizeof(tess) : 0);
    std::vector<uint8_t> key((bytes + 7) & ~size_t(7));
    std::memcpy(key.data(), &normalized, bytes);
    key.insert(key.end(), vertex->digest.begin(), vertex->digest.end());
    if (fragment) key.insert(key.end(), fragment->digest.begin(), fragment->digest.end());
    // DXIL uses register slots for constexpr samplers. Their filtering and
    // address modes live in Metal metadata and participate in cache identity.
    key.push_back(0);
    key.insert(key.end(), vertex->metadata.begin(), vertex->metadata.end());
    key.push_back(0);
    if (fragment) key.insert(key.end(), fragment->metadata.begin(), fragment->metadata.end());
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.VS = {vertex->dxil.data(), vertex->dxil.size()};
    // Disabled rasterization executes the vertex stage. The draw installs
    // an empty scissor so depth and stencil also receive no fragments.
    if (!info.rasterization) fragment.reset();
    else if (fragment) desc.PS = {fragment->dxil.data(), fragment->dxil.size()};
    if (info.topology > 3 || !info.samples) return 0;
    desc.PrimitiveTopologyType = info.topology ? D3D12_PRIMITIVE_TOPOLOGY_TYPE(info.topology) : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    if (tess.type) {
        const auto hs = vertex->linkage.hull_offset, ds = vertex->linkage.domain_offset;
        auto* data = vertex->dxil.data();
        tessellation::stages(desc, {data,hs}, {data+hs,ds-hs}, {data+ds,vertex->dxil.size()-ds});
    }
    if (fragment && fragment->linkage.point_coordinates) {
        if (vertex->linkage.point_geometry.empty()) throw std::invalid_argument("Metal point coordinates require a vertex point size");
        if (info.topology && desc.PrimitiveTopologyType != D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT) return 0;
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
    }
    if (info.rasterization && desc.PrimitiveTopologyType == D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT && !vertex->linkage.point_geometry.empty())
        desc.GS = {vertex->linkage.point_geometry.data(), vertex->linkage.point_geometry.size()};
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.RasterizerState.MultisampleEnable = info.samples > 1;
    desc.SampleMask = UINT_MAX;
    desc.SampleDesc = {info.samples,0};
    desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    desc.DepthStencilState.FrontFace = desc.DepthStencilState.BackFace = {
        D3D12_STENCIL_OP_KEEP,D3D12_STENCIL_OP_KEEP,D3D12_STENCIL_OP_KEEP,D3D12_COMPARISON_FUNC_ALWAYS};
    // Depth32Float with a separate Stencil8 attachment draws into the Stencil8
    // storage, which keeps a depth plane (Metal.m, copy_depth_plane).
    const bool split = info.depth_format == 252 && info.stencil_format == 253;
    if (info.depth_format && info.stencil_format && info.stencil_format != info.depth_format && !split)
        throw std::invalid_argument("separate Metal depth/stencil pipeline formats " + std::to_string(info.depth_format) + " and " +
                                    std::to_string(info.stencil_format));
    if (info.depth_format || info.stencil_format)
        desc.DSVFormat = texture_format(info.stencil_format ? info.stencil_format : info.depth_format);
    desc.BlendState.AlphaToCoverageEnable = info.alpha_to_coverage;
    desc.BlendState.IndependentBlendEnable = TRUE;
    const auto constant = [&](uint32_t factor) {
        return std::any_of(std::begin(info.colors), std::end(info.colors), [&](const auto& c) {
            return c.format && c.blend && (c.src_rgb == factor || c.src_rgb == factor + 1 || c.dst_rgb == factor || c.dst_rgb == factor + 1);
        });
    };
    const bool blend_alpha = constant(13);
    if (blend_alpha && constant(11)) throw std::invalid_argument("Metal pipeline that blends RGB with both the constant colour and its alpha");
    for (unsigned i = 0; i < std::size(info.colors); ++i) {
        const auto& c = info.colors[i];
        if (!c.format) continue;
        desc.NumRenderTargets = i + 1;
        desc.RTVFormats[i] = texture_format(c.format);
        auto& b = desc.BlendState.RenderTarget[i];
        b.BlendEnable = c.blend;
        b.SrcBlend = blend_factor(c.src_rgb,false); b.DestBlend = blend_factor(c.dst_rgb,false);
        b.BlendOp = blend_operation(c.rgb_op);
        b.SrcBlendAlpha = blend_factor(c.src_alpha,true); b.DestBlendAlpha = blend_factor(c.dst_alpha,true);
        b.BlendOpAlpha = blend_operation(c.alpha_op);
        b.LogicOp = D3D12_LOGIC_OP_NOOP;
        b.RenderTargetWriteMask = UINT8(((c.mask & 8)>>3) | ((c.mask & 4)>>1) | ((c.mask & 2)<<1) | ((c.mask & 1)<<3));
        if (metal_short_srgb(c.format) || metal_alpha_one(c.format)) {
            b.RenderTargetWriteMask &= c.format == metal_r8_srgb ? D3D12_COLOR_WRITE_ENABLE_RED :
                c.format == metal_rg8_srgb ? (D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN) :
                (D3D12_COLOR_WRITE_ENABLE_RED | D3D12_COLOR_WRITE_ENABLE_GREEN | D3D12_COLOR_WRITE_ENABLE_BLUE);
            // Metal's destinations without alpha (R, RG, BGR10_XR, RGBX) supply 1 to the RGB blend.
            const auto red_factor = [](D3D12_BLEND f) {
                if (f == D3D12_BLEND_DEST_ALPHA) return D3D12_BLEND_ONE;
                if (f == D3D12_BLEND_INV_DEST_ALPHA || f == D3D12_BLEND_SRC_ALPHA_SAT) return D3D12_BLEND_ZERO;
                return f;
            };
            b.SrcBlend = red_factor(b.SrcBlend);
            b.DestBlend = red_factor(b.DestBlend);
        }
    }
    // Ordered views stand for the attachments when the colour that the function
    // returns is the colour stored: no blending, no write mask, a format with
    // typed UAV loads, and no depth test left to run after the function.
    unsigned ordered = fragment && info.samples == 1 && !info.alpha_to_coverage &&
        (desc.DSVFormat == DXGI_FORMAT_UNKNOWN || !fragment->linkage.ordered_late) ? fragment->linkage.ordered_slots : 0;
    for (unsigned i = 0; i < std::size(info.colors); ++i)
        if (ordered >> i & 1 && (!info.colors[i].format || info.colors[i].blend || info.colors[i].mask != 15 ||
                                 !ordered_format(info.colors[i].format))) ordered = 0;
    if (ordered) desc.PS = {fragment->linkage.ordered_dxil.data(), fragment->linkage.ordered_dxil.size()};
    // Include the ordered-view bit in both the lookup and insertion key.
    key.push_back(uint8_t(ordered != 0));
    if (auto it = pipeline_cache_.find(key); it != pipeline_cache_.end()) {
        if (auto cached = it->second.lock()) {
            auto id = next_handle_++;
            pipelines_.emplace(id, cached);
            ++cached->handles;
            return id;
        }
    }
    std::vector<D3D12_INPUT_ELEMENT_DESC> attributes;
    for (unsigned i = 0; i < std::size(info.attributes); ++i) {
        const auto& a = info.attributes[i];
        if (!a.format || vertex->linkage.fetched >> i & 1) continue;
        if (a.slot >= std::size(info.layouts)) return 0;
        const auto& layout = info.layouts[a.slot];
        if (tess.type) {
            if (layout.step != 3 && layout.step != 4) return 0;
            continue;
        }
        if (layout.step > 2) throw std::invalid_argument("MTLVertexStepFunction " + std::to_string(layout.step));
        auto classification = layout.step == 1 ? D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA :
                                                 D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA;
        attributes.push_back({"ATTR",i,vertex_format(a.format),a.slot,a.offset,classification,layout.step == 2 ? layout.rate : 0});
    }
    // Pin every byte referenced by the D3D12 descriptor before unlocking.
    auto pipeline = std::make_shared<Pipeline>();
    pipeline->info = info;
    pipeline->vertex = std::move(vertex);
    pipeline->fragment = std::move(fragment);
    pipeline->attributes = std::move(attributes);
    pipeline->base = desc;
    pipeline->blend_alpha = blend_alpha;
    pipeline->ordered = ordered;
    pipeline->base.InputLayout = {pipeline->attributes.data(), UINT(pipeline->attributes.size())};
    pipeline->key = std::move(key);
    pipeline = build_pipeline(graphics_builds_, pipeline->key, lock, [&] { return build_graphics(pipeline); });
    if (!pipeline) return 0;
    // An earlier caller can release its handle before a waiter relocks.
    // Prefer any live entry published in the meantime.
    auto& cached = pipeline_cache_[pipeline->key];
    if (auto live = cached.lock()) pipeline = std::move(live);
    else cached = pipeline;
    const auto id = next_handle_++;
    pipelines_.emplace(id, pipeline);
    ++pipeline->handles;
    return id;
}

std::shared_ptr<MetalGraphics::Pipeline> MetalGraphics::build_graphics(std::shared_ptr<Pipeline> pipeline) {
    const bool patch = pipeline->info.tessellation.type != 0;
    std::call_once(patch ? patch_root_once_ : graphics_root_once_, [this,patch] { initialize_graphics_root(patch); });
    pipeline->base.pRootSignature = patch ? patch_root_.Get() : graphics_root_.Get();
    const auto hr = create_graphics_state(pipeline->base, pipeline->key, {}, pipeline->state);
    if (FAILED(hr)) {
        Ptr<ID3D12InfoQueue> messages;
        if (SUCCEEDED(device_.As(&messages))) {
            for (UINT64 i = 0; i < messages->GetNumStoredMessagesAllowedByRetrievalFilter(); ++i) {
                SIZE_T size = 0;
                if (FAILED(messages->GetMessage(i, nullptr, &size)) || !size) continue;
                std::vector<uint8_t> bytes(size);
                auto* m = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
                if (SUCCEEDED(messages->GetMessage(i, m, &size)))
                    std::fprintf(stderr, "[D3D12] %s\n", m->pDescription);
            }
            messages->ClearStoredMessages();
        }
        if (hr == E_INVALIDARG) return {};
    }
    if (FAILED(hr)) throw std::runtime_error("CreateGraphicsPipelineState HRESULT " + std::to_string(uint32_t(hr)));
    return pipeline;
}
ID3D12PipelineState* MetalGraphics::draw_state(Pipeline& p, const IPAMetalDraw& d, D3D12_PRIMITIVE_TOPOLOGY_TYPE topology) {
    if (p.info.topology && p.base.PrimitiveTopologyType != topology)
        throw std::invalid_argument("Metal primitive topology does not match the render pipeline");
    if (d.cull > 2 || d.winding > 1) throw std::invalid_argument("Metal cull mode or front-facing winding");
    // A yInvert pass draws through a viewport flipped in y (IPAMetalDraw
    // y_invert), which reverses the window-space winding of every triangle.
    const uint32_t winding = d.winding ^ (d.y_invert ? 1u : 0u);
    if (d.clip_mode > 1 || d.fill_mode > 1) throw std::invalid_argument("Metal depth clip or triangle fill mode");
    // D3D12 takes flat values from the first vertex of a primitive. The last
    // vertex convention differs only for a fragment function with flat inputs.
    if (d.provoking_vertex > 1) throw std::invalid_argument("Metal provoking vertex mode " + std::to_string(d.provoking_vertex));
    if (d.provoking_vertex && p.fragment && topology != D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT &&
        p.fragment->linkage.flat_inputs.value_or(true))
        throw std::invalid_argument("Metal last provoking vertex with fragment " + p.fragment->name +
                                    (p.fragment->linkage.flat_inputs ? " reading flat inputs" : " compiled from source"));
    if (!std::isfinite(d.depth_bias) || !std::isfinite(d.slope_scale) || !std::isfinite(d.bias_clamp) ||
        double(d.depth_bias) < INT32_MIN || double(d.depth_bias) > INT32_MAX)
        throw std::invalid_argument("Metal depth bias requires finite parameters and a representable D3D12 constant bias");
    // Metal restarts an indexed strip at the all-ones index (D3D12
    // IBStripCutValue) unless primitive restart is turned off (SPI).
    if (d.index_type > 1) throw std::invalid_argument("MTLIndexType");
    const bool strip = d.primitive == 2 || d.primitive == 4;
    const auto cut = !strip || !d.index_buffer || d.no_restart ? D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED
                   : d.index_type ? D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFFFFFF : D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF;
    if (topology == p.base.PrimitiveTopologyType && !d.cull && !winding && !d.depth_state && !d.fill_mode &&
        !d.clip_mode && !d.depth_bias && !d.slope_scale && !d.bias_clamp && cut == p.base.IBStripCutValue) return p.state.Get();
    std::optional<D3D12_DEPTH_STENCIL_DESC2> faces; // with other stencil masks for back faces
    auto desc = p.base;
    desc.PrimitiveTopologyType = topology;
    desc.IBStripCutValue = cut;
    const auto& geometry = p.vertex->linkage.point_geometry;
    const bool sprite = p.info.rasterization && topology == D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT && !geometry.empty();
    if (p.fragment && p.fragment->linkage.point_coordinates && !sprite)
        throw std::invalid_argument("Metal point coordinates on non-point primitive");
    desc.GS = sprite ? D3D12_SHADER_BYTECODE{geometry.data(),geometry.size()} : D3D12_SHADER_BYTECODE{};
    desc.RasterizerState.CullMode = sprite ? D3D12_CULL_MODE_NONE : D3D12_CULL_MODE(D3D12_CULL_MODE_NONE + d.cull);
    desc.RasterizerState.FrontCounterClockwise = winding;
    desc.RasterizerState.FillMode = d.fill_mode && !sprite ? D3D12_FILL_MODE_WIREFRAME : D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.DepthClipEnable = !d.clip_mode;
    desc.RasterizerState.DepthBias = INT(std::lround(d.depth_bias)); // in units of the smallest depth step
    desc.RasterizerState.SlopeScaledDepthBias = d.slope_scale;
    desc.RasterizerState.DepthBiasClamp = d.bias_clamp;
    if (d.depth_state) {
        const auto& s = live(depth_states_, "depth stencil state", d.depth_state);
        if (s.StencilEnable && p.info.stencil_format && (s.FrontFace.StencilReadMask != s.BackFace.StencilReadMask ||
                                                         s.FrontFace.StencilWriteMask != s.BackFace.StencilWriteMask)) faces = s;
        auto copy_face = [](const D3D12_DEPTH_STENCILOP_DESC1& f) {
            return D3D12_DEPTH_STENCILOP_DESC{f.StencilFailOp, f.StencilDepthFailOp, f.StencilPassOp, f.StencilFunc};
        };
        desc.DepthStencilState = {s.DepthEnable,s.DepthWriteMask,s.DepthFunc,s.StencilEnable,
            s.FrontFace.StencilReadMask,s.FrontFace.StencilWriteMask,copy_face(s.FrontFace),copy_face(s.BackFace)};
        if (p.info.depth_stencil_write_disabled) {
            desc.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
            desc.DepthStencilState.StencilWriteMask = 0;
            if (faces) faces->FrontFace.StencilWriteMask = faces->BackFace.StencilWriteMask = 0;
        }
        // A pass without a depth (or stencil) attachment skips that test in
        // Metal. A stencil-only attachment is stored with a depth plane here
        // (texture_format 253), which must not take part.
        if (!p.info.depth_format) desc.DepthStencilState.DepthEnable = FALSE;
        if (!p.info.stencil_format) desc.DepthStencilState.StencilEnable = FALSE;
    }
    std::vector<uint8_t> key{uint8_t(topology), uint8_t(cut)};
    const auto* raster = reinterpret_cast<const uint8_t*>(&desc.RasterizerState);
    key.insert(key.end(), raster, raster + sizeof(desc.RasterizerState));
    const auto* state = reinterpret_cast<const uint8_t*>(&desc.DepthStencilState);
    key.insert(key.end(),state,state+sizeof(desc.DepthStencilState));
    if (faces) key.insert(key.end(), {faces->FrontFace.StencilWriteMask, faces->BackFace.StencilReadMask, faces->BackFace.StencilWriteMask});
    if (auto it = p.variants.find(key); it != p.variants.end()) return it->second.Get();
    Ptr<ID3D12PipelineState> variant;
    if (faces ? FAILED(create_faces_state(desc, *faces, variant)) : FAILED(create_graphics_state(desc, p.key, key, variant)))
        throw std::runtime_error("CreateGraphicsPipelineState for Metal depth, winding and primitive topology");
    return p.variants.emplace(std::move(key),std::move(variant)).first->second.Get();
}
} // namespace ipa
