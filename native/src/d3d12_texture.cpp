#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "d3d12_metal.h"
#include "texture_copy_subresource.h"
#include "texture_sample_view_plan.h"
#include "astc.h"
#include "bc7_encode.h"
#include "etc.h"
#include "pvrtc_decode.h"
#include <d3dcompiler.h>
#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ppl.h>
#include <sstream>
#include <stdexcept>

// Textures, views of their mips and slices, copies between them and mipmap generation.
namespace ipa {
namespace {
template<class T> using ComPtr = Microsoft::WRL::ComPtr<T>;
void check(HRESULT hr, const char* operation) {
    if (FAILED(hr)) throw std::runtime_error(std::string(operation) + " failed " + std::to_string(uint32_t(hr)));
}
// The typeless format that can be viewed as `f`.
DXGI_FORMAT format_family(DXGI_FORMAT f) {
    static constexpr struct { DXGI_FORMAT typeless, last; } families[] = { // dxgiformat.h: consecutive members
        {DXGI_FORMAT_R32G32B32A32_TYPELESS, DXGI_FORMAT_R32G32B32A32_SINT}, {DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R16G16B16A16_SINT},
        {DXGI_FORMAT_R32G32_TYPELESS, DXGI_FORMAT_R32G32_SINT}, {DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_X32_TYPELESS_G8X24_UINT},
        {DXGI_FORMAT_R10G10B10A2_TYPELESS, DXGI_FORMAT_R10G10B10A2_UINT}, {DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_SINT},
        {DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R16G16_SINT}, {DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R32_SINT},
        {DXGI_FORMAT_R8G8_TYPELESS, DXGI_FORMAT_R8G8_SINT}, {DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_SINT},
        {DXGI_FORMAT_R8_TYPELESS, DXGI_FORMAT_R8_SINT}, {DXGI_FORMAT_BC1_TYPELESS, DXGI_FORMAT_BC1_UNORM_SRGB},
        {DXGI_FORMAT_BC2_TYPELESS, DXGI_FORMAT_BC2_UNORM_SRGB}, {DXGI_FORMAT_BC3_TYPELESS, DXGI_FORMAT_BC3_UNORM_SRGB},
        {DXGI_FORMAT_BC4_TYPELESS, DXGI_FORMAT_BC4_SNORM}, {DXGI_FORMAT_BC5_TYPELESS, DXGI_FORMAT_BC5_SNORM},
        {DXGI_FORMAT_BC6H_TYPELESS, DXGI_FORMAT_BC6H_SF16}, {DXGI_FORMAT_BC7_TYPELESS, DXGI_FORMAT_BC7_UNORM_SRGB}};
    for (const auto& family : families) if (f >= family.typeless && f <= family.last) return family.typeless;
    if (f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    return f;
}
DXGI_FORMAT uav_format(DXGI_FORMAT format) {
    if (format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) return DXGI_FORMAT_R8G8B8A8_UNORM;
    if (format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) return DXGI_FORMAT_B8G8R8A8_UNORM;
    return format;
}
bool srgb_pair(DXGI_FORMAT family) {
    return family == DXGI_FORMAT_R8G8B8A8_TYPELESS || family == DXGI_FORMAT_B8G8R8A8_TYPELESS || family == DXGI_FORMAT_BC1_TYPELESS ||
        family == DXGI_FORMAT_BC2_TYPELESS || family == DXGI_FORMAT_BC3_TYPELESS || family == DXGI_FORMAT_BC7_TYPELESS;
}
UINT slices_of(const D3D12_RESOURCE_DESC& desc) { return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : desc.DepthOrArraySize; }
UINT slices_of(const IPAMetalTextureDescriptor& info) { return info.array_length * (info.type == 5 || info.type == 6 ? 6 : 1); }
bool compatible_storage_formats(uint32_t a, uint32_t b) {
    // MTLPixelFormat.h: X32_Stencil8 reads the stencil of Depth32Float_Stencil8.
    if (b == 261) return a == 260 || a == 261;
    if (a == b) return true;
    if (metal_compact(a) || metal_compact(b)) return false;
    if (!metal_wide_compatible(a, b)) return false;
    if (!etc_format(a) && !etc_format(b)) return true;
    // A decoded DXGI RGBA resource can represent several incompatible
    // compressed formats. Only the original format and its sRGB twin share blocks.
    return a >= 178 && a <= 183 && (a & ~1u) == (b & ~1u);
}
bool pvrtc_format(uint32_t format) { return format >= 160 && format <= 167; }
// ASTC and ETC2: blocks in rows, each on its own.
struct BlockShape { uint32_t width, height, bytes; bool operator==(const BlockShape&) const = default; };
std::optional<BlockShape> block_shape(uint32_t format) {
    if (const auto astc = astc_format(format)) return BlockShape{astc->width, astc->height, 16};
    if (const auto etc = etc_format(format)) return BlockShape{4, 4, etc->block_bytes};
    return {};
}
UINT level_width(const D3D12_RESOURCE_DESC& desc, UINT level) { return std::max(1u, UINT(desc.Width) >> level); }
UINT level_height(const D3D12_RESOURCE_DESC& desc, UINT level) { return std::max(1u, desc.Height >> level); }
}

bool MetalGraphics::recompressed(const IPAMetalTextureDescriptor& info) {
    static const bool wanted = bc7_available() && !GetEnvironmentVariableW(L"IPA_D3D12_PLAIN_BLOCKS", nullptr, 0); // to compare
    // Direct3D: the sides of a block compressed texture are multiples of four. Small pictures stay exact.
    const bool flat = info.type == 2 || info.type == 3 || info.type == 5 || info.type == 6;
    if (!wanted || !flat || info.samples != 1 || (info.width | info.height) % 4 ||
        uint64_t(info.width) * info.height * slices_of(info) < 512 * 512) return false;
    const auto astc = astc_format(info.format);
    return astc ? !astc->hdr : (info.format >= 178 && info.format <= 183) || pvrtc_format(info.format); // ETC2 with RGB
}

bool MetalGraphics::recompressed(uint32_t format, DXGI_FORMAT storage) {
    return format_family(storage) == DXGI_FORMAT_BC7_TYPELESS && format != 152 && format != 153;
}

DXGI_FORMAT MetalGraphics::view_format(uint32_t format, DXGI_FORMAT storage) {
    const auto plain = texture_format(format);
    if (!recompressed(format, storage)) return plain;
    return plain == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ? DXGI_FORMAT_BC7_UNORM_SRGB : plain == DXGI_FORMAT_R8G8B8A8_UNORM ? DXGI_FORMAT_BC7_UNORM : plain;
}

MetalGraphics::StoredRegion MetalGraphics::store_region(const Texture& t, UINT level, const uint8_t* kept,
                                                        uint32_t x, uint32_t y, uint32_t width, uint32_t height) {
    const auto desc = t.resource->GetDesc();
    const uint32_t format = t.descriptor.format, w = level_width(desc, level), h = level_height(desc, level);
    const bool bc7 = recompressed(format, desc.Format);
    StoredRegion out{x, y, width, height};
    if (bc7) {
        out.x = x & ~3u, out.y = y & ~3u;
        out.width = std::min(w, (x + width + 3) & ~3u) - out.x;
        out.height = std::min(h, (y + height + 3) & ~3u) - out.y;
    }
    // The texels of the blocks that cover it.
    uint32_t left = 0, top = 0, right = w, bottom = h, texel = 4;
    std::unique_ptr<uint8_t[]> texels;
    if (pvrtc_format(format)) { // a word depends on its neighbours: always whole levels
        const auto layout = pvrtc_mip_layout(format, w, h);
        texels = std::make_unique_for_overwrite<uint8_t[]>(layout.rgba_bytes);
        decode_pvrtc_mip(format, w, h, {kept, layout.compressed_bytes}, {texels.get(), layout.rgba_bytes});
        if (out.x || out.y || out.width != w || out.height != h) throw std::invalid_argument("PVRTC region of a level");
    } else {
        const auto shape = *block_shape(format);
        const auto astc = astc_format(format);
        const auto up = [](uint32_t v, uint32_t step) { return (v + step - 1) / step * step; };
        left = out.x / shape.width * shape.width, right = std::min(w, up(out.x + out.width, shape.width));
        top = out.y / shape.height * shape.height, bottom = std::min(h, up(out.y + out.height, shape.height));
        texel = astc ? astc->texel() : etc_format(format)->texel_bytes;
        const size_t mip_row = size_t(up(w, shape.width) / shape.width) * shape.bytes, row = size_t(up(right - left, shape.width) / shape.width) * shape.bytes;
        const uint32_t rows = up(bottom - top, shape.height) / shape.height;
        const uint8_t* blocks = kept + top / shape.height * mip_row + size_t(left / shape.width) * shape.bytes;
        std::unique_ptr<uint8_t[]> packed;
        if (row != mip_row) {
            packed = std::make_unique_for_overwrite<uint8_t[]>(row * rows);
            for (uint32_t i = 0; i < rows; ++i) std::memcpy(packed.get() + i * row, blocks + i * mip_row, row);
            blocks = packed.get();
        }
        const size_t pitch = size_t(right - left) * texel;
        texels = std::make_unique_for_overwrite<uint8_t[]>(pitch * (bottom - top));
        if (astc) decode_astc(*astc, right - left, bottom - top, blocks, row * rows, texels.get());
        else {
            const uint32_t strip = row * rows < 64 * 1024 ? rows : 16; // block rows of one thread
            concurrency::parallel_for(0u, rows, strip, [&](uint32_t first) {
                const uint32_t from = first * shape.height, to = std::min(bottom - top, (first + strip) * shape.height);
                decode_etc(format, right - left, to - from, blocks + first * row, texels.get() + from * pitch);
            });
        }
    }
    const uint64_t pitch = uint64_t(right - left) * texel;
    if (!bc7) {
        out.row = pitch;
        out.size = size_t(pitch * (bottom - top));
        out.bytes = std::move(texels);
        return out;
    }
    out.row = uint64_t((out.width + 3) / 4) * 16;
    out.size = size_t(out.row * ((out.height + 3) / 4));
    out.bytes = std::make_unique_for_overwrite<uint8_t[]>(out.size);
    encode_bc7(texels.get() + (out.y - top) * pitch + uint64_t(out.x - left) * 4, out.width, out.height, pitch, out.bytes.get(), out.row);
    return out;
}

void MetalGraphics::record_region(ID3D12GraphicsCommandList* list, std::vector<Ptr<ID3D12Resource>>& temporaries, Texture& t,
                                  UINT level, UINT slice, UINT z, const StoredRegion& region) {
    const auto desc = t.resource->GetDesc();
    const UINT step = recompressed(t.descriptor.format, desc.Format) ? 4 : 1;
    const UINT width = (region.width + step - 1) / step * step, height = (region.height + step - 1) / step * step;
    const UINT pitch = UINT((region.row + D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1) & ~uint64_t(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1));
    const auto rows = region.size / region.row;
    const D3D12_HEAP_PROPERTIES props{D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = pitch * rows;
    buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    Ptr<ID3D12Resource> bytes;
    check(device_->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&bytes)),
          "Create Metal block copy buffer");
    void* mapped;
    const D3D12_RANGE none{};
    check(bytes->Map(0, &none, &mapped), "Map Metal block copy buffer");
    for (size_t i = 0; i < rows; ++i) std::memcpy(static_cast<uint8_t*>(mapped) + i * pitch, region.bytes.get() + i * region.row, size_t(region.row));
    bytes->Unmap(0, nullptr);
    ResourceStates states;
    states.use(t.resource.Get(), {level, 1, slice, 1}, D3D12_RESOURCE_STATE_COPY_DEST);
    states.flush(list);
    D3D12_TEXTURE_COPY_LOCATION write{t.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, read{bytes.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    write.SubresourceIndex = level + slice * desc.MipLevels;
    read.PlacedFootprint = {0, {view_format(t.descriptor.format, desc.Format), width, height, 1, pitch}};
    list->CopyTextureRegion(&write, region.x, region.y, z, &read, nullptr);
    states.finish(list);
    temporaries.push_back(std::move(bytes)); // until the list has run
}

bool MetalGraphics::copy_kept_blocks(ID3D12GraphicsCommandList* list, std::vector<Ptr<ID3D12Resource>>& temporaries, Texture& source, UINT source_level,
                                     UINT source_slice, Texture& destination, UINT destination_level, UINT destination_slice, const IPAMetalTextureCopy& c) {
    const auto from = source.resource->GetDesc(), to = destination.resource->GetDesc();
    const uint32_t format = destination.descriptor.format;
    const UINT from_index = source_level + source_slice * from.MipLevels, to_index = destination_level + destination_slice * to.MipLevels;
    const uint32_t from_size[]{level_width(from, source_level), level_height(from, source_level)}, to_size[]{level_width(to, destination_level), level_height(to, destination_level)};
    // Direct3D copies between equal formats. BC7 moves in blocks of four texels, whatever the size of the Metal ones.
    bool apart = format_family(from.Format) != format_family(to.Format);
    if (recompressed(format, to.Format))
        for (int i = 0; i < 2; ++i) apart = apart || (c.from[i] | c.to[i]) % 4 || (c.size[i] % 4 && c.to[i] + c.size[i] != to_size[i]);
    auto& levels = source.shared->compressed_mips;
    const auto original = levels.find(from_index);
    if (pvrtc_format(format)) {
        const bool whole = !c.from[0] && !c.from[1] && !c.to[0] && !c.to[1] && c.size[0] == from_size[0] && c.size[1] == from_size[1] &&
                           c.size[0] == to_size[0] && c.size[1] == to_size[1];
        if (apart && !whole) throw std::invalid_argument("PVRTC copy of a part of a level between textures of different size");
        std::vector<uint8_t> stream;
        if (whole && original != levels.end()) stream = original->second;
        if (apart && stream.empty()) stream.resize(pvrtc_mip_layout(format, to_size[0], to_size[1]).compressed_bytes);
        if (apart) record_region(list, temporaries, destination, destination_level, destination_slice, 0,
                                 store_region(destination, destination_level, stream.data(), 0, 0, to_size[0], to_size[1]));
        destination.shared->compressed_mips.erase(to_index);
        if (!stream.empty()) destination.shared->compressed_mips.emplace(to_index, std::move(stream));
        return apart;
    }
    const auto shape = block_shape(format);
    if (!shape) return false;
    if (original == levels.end() && !apart) { // never written, or by the graphics processor
        destination.shared->compressed_mips.erase(to_index);
        return false;
    }
    const auto count = [](uint32_t texels, uint32_t step) { return size_t(texels + step - 1) / step; };
    const auto place = [&](const uint32_t* size, const uint32_t* at, uint32_t z) { // of a block in the kept bytes
        const size_t row = count(size[0], shape->width) * shape->bytes, plane = row * count(size[1], shape->height);
        return std::pair{z * plane + at[1] / shape->height * row + size_t(at[0] / shape->width) * shape->bytes, row};
    };
    const size_t row = count(c.size[0], shape->width) * shape->bytes, rows = count(c.size[1], shape->height);
    std::vector<uint8_t> moved(row * rows * c.size[2]); // the two may be one level
    if (original != levels.end())
        for (uint32_t z = 0; z < c.size[2]; ++z) {
            const auto [at, stride] = place(from_size, c.from, c.from[2] + z);
            for (size_t i = 0; i < rows; ++i) std::memcpy(moved.data() + (z * rows + i) * row, original->second.data() + at + i * stride, row);
        }
    auto& mip = destination.shared->compressed_mips[to_index];
    const uint32_t depth = to.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? std::max(1u, UINT(to.DepthOrArraySize) >> destination_level) : 1u;
    if (mip.empty()) mip.resize(count(to_size[0], shape->width) * count(to_size[1], shape->height) * shape->bytes * depth);
    for (uint32_t z = 0; z < c.size[2]; ++z) {
        const auto [at, stride] = place(to_size, c.to, c.to[2] + z);
        for (size_t i = 0; i < rows; ++i) std::memcpy(mip.data() + at + i * stride, moved.data() + (z * rows + i) * row, row);
        const uint32_t origin[2]{};
        if (apart) record_region(list, temporaries, destination, destination_level, destination_slice, c.to[2] + z,
                                 store_region(destination, destination_level, mip.data() + place(to_size, origin, c.to[2] + z).first, c.to[0], c.to[1], c.size[0], c.size[1]));
    }
    return apart;
}

D3D12_RESOURCE_DESC MetalGraphics::texture_desc(const IPAMetalTextureDescriptor& info) {
    // MTLTexture.h: cube arrayLength counts cubes; for other arrays it counts slices.
    bool cube = info.type == 5 || info.type == 6;
    bool volume = info.type == 7;
    bool one_dimensional = info.type == 0 || info.type == 1;
    bool array = info.type == 1 || info.type == 3 || info.type == 6 || info.type == 8;
    bool multisample = info.type == 4 || info.type == 8;
    bool pvrtc = info.format >= 160 && info.format <= 167;
    const bool pairs = metal_422(info.format);
    if (pairs && (info.type != 2 || info.levels != 1 || (info.width & 1) || (info.usage & 6)))
        throw std::invalid_argument("Metal packed 422 requires an even-width, read-only 2D image without mipmaps");
    const bool blocks = pairs || astc_format(info.format).has_value() || etc_format(info.format).has_value();
    if (blocks && (one_dimensional || multisample || (info.usage & 6)))
        throw std::invalid_argument("MTLTexture compressed type " + std::to_string(info.type) + " or usage " + std::to_string(info.usage));
    if (pvrtc && (volume || one_dimensional || multisample || !std::has_single_bit(info.width) ||
                  !std::has_single_bit(info.height) || (info.usage & ~1u)))
        throw std::invalid_argument("MTLTexture PVRTC dimensions, type or usage");
    if (info.type > 8) throw std::invalid_argument("unsupported MTLTextureType " + std::to_string(info.type));
    if (!info.width || !info.height || !info.depth || !info.levels || !info.array_length ||
        (!array && info.array_length != 1) || (!volume && info.depth != 1) ||
        (one_dimensional && info.height != 1) || (cube && info.width != info.height) ||
        (multisample ? (info.samples != 2 && info.samples != 4) || info.levels != 1 : info.samples != 1) ||
        info.levels > std::bit_width(std::max({info.width,info.height,info.depth})))
        throw std::invalid_argument("MTLTextureDescriptor invalid dimensions, levels or sample count");
    uint64_t slices = volume ? info.depth : uint64_t(info.array_length) * (cube ? 6 : 1);
    if (slices > UINT16_MAX) throw std::invalid_argument("MTLTextureDescriptor array/depth overflow");
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = volume ? D3D12_RESOURCE_DIMENSION_TEXTURE3D :
                     one_dimensional ? D3D12_RESOURCE_DIMENSION_TEXTURE1D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = info.width;
    desc.Height = info.height;
    desc.DepthOrArraySize = UINT16(slices);
    desc.MipLevels = UINT16(info.levels);
    desc.SampleDesc.Count = info.samples;
    desc.Format = recompressed(info) ? view_format(info.format, DXGI_FORMAT_BC7_TYPELESS) : texture_format(info.format);
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{desc.Format};
    check(device_->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)), "D3D12 format support");
    const bool depth = info.format == 250 || info.format == 252 || info.format == 253 || info.format == 260 || info.format == 261;
    // Typeless storage: a depth view writes it and a shader view reads it. Any
    // texture has sRGB views (MTLTexture.h); MTLTextureUsagePixelFormatView allows others.
    const auto family = format_family(desc.Format);
    if (depth || (info.usage & 16) || srgb_pair(family)) desc.Format = family;
    if (depth) desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    // Render targets of B5G6R5, B5G5R5A1 and RGB9E5 are optional in
    // D3D12. OpenGL ES asks for them on every texture (21D61 AppleMetalGLRenderer),
    // nearly always only to sample it: render_view below stops if one is drawn to.
    else if (!pvrtc && !blocks && (!info.usage || (info.usage & 4)) &&
             (multisample || (support.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET)))
        desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    const auto linear = uav_format(support.Format);
    if (linear != support.Format) {
        support = {linear};
        check(device_->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)), "D3D12 linear UAV format support");
        if ((info.usage & 2) && !(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE))
            throw std::invalid_argument("D3D12 adapter lacks typed stores for Metal sRGB texture format " + std::to_string(info.format));
    }
    // D3D12_RESOURCE_FLAGS: ALLOW_DEPTH_STENCIL and ALLOW_UNORDERED_ACCESS
    // are mutually exclusive. Keep the requested Metal usage mask; binding
    // the depth resource for shader writes stops in writable_view below.
    // SHAREDEXP has no typeless family for an alternate UAV. Keep the
    // packed storage and stage compute writes in encode_dispatch.
    const bool packed_read_only = desc.Format == DXGI_FORMAT_R9G9B9E5_SHAREDEXP &&
                                  !(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE);
    if (!depth && !pvrtc && !blocks && !packed_read_only && ((info.usage & 2) ||
        (!info.usage && !multisample && (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE))))
        desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    // Keep sampled IOSurfaces eligible for small texture pages. Resolve
    // and mip generation can use scratch storage for a read-only target.
    if ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) && !multisample &&
        support.Format == DXGI_FORMAT_R16G16B16A16_FLOAT && metal_xr(info.format) && xr_typed_)
        desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    return desc;
}

// D3D12 exposes shared-exponent RGB as a sampled format, but on many
// devices not as a typed UAV. Keep the real packed texture for all copies
// and sampling. For a write-only dispatch, stage just the addressed mip
// and slices in float4. The original words survive partial dispatches,
// including non-canonical encodings of unchanged colours.
void MetalGraphics::stage_rgb9e5(ID3D12GraphicsCommandList* list, PendingCommands& pending, DescriptorTables& pages,
                                 ResourceStates& states, PackedWrite& write, bool pack) {
    static constexpr char shader[] = R"(
        cbuffer Layout : register(b0) { uint width, height, pitch, stride; };
        RWByteAddressBuffer words : register(u0);
        RWTexture2DArray<float4> colors : register(u1);
        Texture2DArray<float4> inputColors : register(t0);

        float3 decode(uint v) {
            return float3(uint3(v, v >> 9, v >> 18) & 511u) * asfloat(((v >> 27) + 103u) << 23);
        }
        uint encode(float3 v) {
            // RGB9E5: three 9-bit mantissas times 2^(E-24).
            v = min(max(v, 0.0), 65408.0);
            float peak = max(max(v.r, v.g), v.b);
            uint e = max(asuint(peak) >> 23, 111u) - 111u;
            float scale = asfloat((151u - e) << 23);
            if (peak * scale >= 511.5) { ++e; scale *= 0.5; }
            uint3 m = uint3(floor(v * scale + 0.5));
            return m.x | (m.y << 9) | (m.z << 18) | (e << 27);
        }
        [numthreads(8,8,1)]
        void unpackColors(uint3 p : SV_DispatchThreadID) {
            if (p.x < width && p.y < height)
                colors[p] = float4(decode(words.Load(p.z * stride + p.y * pitch + p.x * 4)), 1.0);
        }
        [numthreads(8,8,1)]
        void packColors(uint3 p : SV_DispatchThreadID) {
            if (p.x < width && p.y < height) {
                uint pos = p.z * stride + p.y * pitch + p.x * 4;
                float3 rgb = inputColors.Load(int4(p, 0)).rgb;
                if (any(rgb != decode(words.Load(pos)))) words.Store(pos, encode(rgb));
            }
        }
    )";
    if (!rgb9e5_root_) {
        D3D12_DESCRIPTOR_RANGE ranges[]{{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 0, 0, 0},
                                         {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 2}};
        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[0].DescriptorTable = {2, ranges};
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[1].Constants = {0, 0, 4};
        D3D12_ROOT_SIGNATURE_DESC desc{2, params};
        ComPtr<ID3DBlob> blob;
        check(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr), "Serialize RGB9E5 root");
        check(device_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&rgb9e5_root_)), "Create RGB9E5 root");
    }
    auto& pipeline = rgb9e5_pipeline_[pack];
    if (!pipeline) {
        ComPtr<ID3DBlob> code, error;
        const auto hr = D3DCompile(shader, sizeof(shader) - 1, nullptr, nullptr, nullptr, pack ? "packColors" : "unpackColors",
                                   "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &error);
        if (FAILED(hr) && error) throw std::runtime_error(static_cast<const char*>(error->GetBufferPointer()));
        check(hr, "Compile RGB9E5 conversion");
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = rgb9e5_root_.Get();
        desc.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        check(device_->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pipeline)), "Create RGB9E5 conversion");
    }

    auto desc = write.source->GetDesc();
    const auto& range = write.range;
    const UINT width = std::max(1u, UINT(desc.Width) >> range.level);
    const UINT height = std::max(1u, desc.Height >> range.level);
    const UINT pitch = (width * 4 + 255) & ~255u; // D3D12_TEXTURE_DATA_PITCH_ALIGNMENT
    const UINT stride = (pitch * height + 511) & ~511u; // D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT
    if (!pack) {
        if (UINT64(stride) * range.slices > UINT32_MAX) throw std::invalid_argument("RGB9E5 staging exceeds byte address range");
        auto temporary = [&](const D3D12_RESOURCE_DESC& d) {
            std::shared_ptr<Placement> placement;
            auto resource = allocate_resource(d, 0, placement);
            if (!resource) throw std::runtime_error("RGB9E5 staging allocation");
            keep_until_complete(pending, resource);
            return resource.Get();
        };
        D3D12_RESOURCE_DESC buffer{};
        buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer.Width = UINT64(stride) * range.slices;
        buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = buffer.SampleDesc.Count = 1;
        buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        buffer.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        write.words = temporary(buffer);
        auto colors = desc;
        colors.Alignment = 0;
        colors.Width = width;
        colors.Height = height;
        colors.DepthOrArraySize = UINT16(range.slices);
        colors.MipLevels = 1;
        colors.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
        colors.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        write.colors = temporary(colors);
        D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
        ComPtr<ID3D12DescriptorHeap> table;
        check(device_->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&table)), "RGB9E5 descriptor heap");
        auto at = table->GetCPUDescriptorHandleForHeapStart();
        D3D12_UNORDERED_ACCESS_VIEW_DESC raw{};
        raw.Format = DXGI_FORMAT_R32_TYPELESS;
        raw.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        raw.Buffer.NumElements = UINT(buffer.Width / 4);
        raw.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        device_->CreateUnorderedAccessView(write.words, nullptr, &raw, at);
        at.ptr += device_->GetDescriptorHandleIncrementSize(heap.Type);
        D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
        view.Format = colors.Format;
        view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
        view.Texture2DArray.ArraySize = range.slices;
        device_->CreateUnorderedAccessView(write.colors, nullptr, &view, at);
        at.ptr += device_->GetDescriptorHandleIncrementSize(heap.Type);
        D3D12_SHADER_RESOURCE_VIEW_DESC input{};
        input.Format = colors.Format;
        input.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        input.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        input.Texture2DArray.MipLevels = 1;
        input.Texture2DArray.ArraySize = range.slices;
        device_->CreateShaderResourceView(write.colors, &input, at);
        write.table = table.Get();
        pages.compute.push_back(std::move(table));
    }
    auto copy = [&] {
        states.use(write.source, range, pack ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COPY_SOURCE);
        states.use(write.words, {}, pack ? D3D12_RESOURCE_STATE_COPY_SOURCE : D3D12_RESOURCE_STATE_COPY_DEST);
        states.flush(list);
        for (UINT slice = 0; slice < range.slices; ++slice) {
            D3D12_TEXTURE_COPY_LOCATION tex{write.source, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            tex.SubresourceIndex = (range.slice + slice) * desc.MipLevels + range.level;
            D3D12_TEXTURE_COPY_LOCATION buf{write.words, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            buf.PlacedFootprint = {UINT64(stride) * slice, {desc.Format, width, height, 1, pitch}};
            if (pack) list->CopyTextureRegion(&tex, 0, 0, 0, &buf, nullptr);
            else list->CopyTextureRegion(&buf, 0, 0, 0, &tex, nullptr);
        }
    };
    if (!pack) copy();
    states.use(write.words, {}, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    states.use(write.colors, {}, pack ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    states.flush(list);
    list->SetPipelineState(pipeline.Get());
    list->SetComputeRootSignature(rgb9e5_root_.Get());
    list->SetDescriptorHeaps(1, &write.table);
    list->SetComputeRootDescriptorTable(0, write.table->GetGPUDescriptorHandleForHeapStart());
    const UINT layout[]{width, height, pitch, stride};
    list->SetComputeRoot32BitConstants(1, 4, layout, 0);
    list->Dispatch((width + 7) / 8, (height + 7) / 8, range.slices);
    if (pack) copy();
}

// Which part of the resource this texture or view stands for.
void MetalGraphics::set_ranges(Texture& t) {
    const auto desc = t.resource->GetDesc();
    const UINT slices = t.descriptor.type == 7 ? 1 : slices_of(t.descriptor);
    t.all = {t.first_level, t.descriptor.levels, t.first_slice, slices};
    if (t.descriptor.levels == desc.MipLevels && slices == slices_of(desc)) t.all = {};
    t.target = {t.first_level, 1, t.first_slice, slices};
    if (desc.MipLevels == 1 && slices_of(desc) == 1) t.target = {};
}

uint64_t MetalGraphics::create_texture(const IPAMetalTextureDescriptor& info, uint64_t heap_id, uint64_t offset, MetalLock* lock) {
    // A named format without host storage (21D61 MetalFilter, at
    // 0x20862d6d4..0x20862d7b0, makes YCBCR8_420_2P and other textures over a
    // 420f CVPixelBuffer and opens an empty render pass on each). A heap
    // allocation needs the format's size and is not made.
    if (!heap_id && offset == kAutomaticPlacement) {
        try { texture_format(info.format); }
        catch (const std::invalid_argument&) {
            const char* name = format_name(info.format);
            if (!name) throw;
            const auto id = next_handle_++;
            opaque_textures_.emplace(id, std::string("MTLPixelFormat") + name + " (" + std::to_string(info.format) + ")");
            return id;
        }
    }
    Texture t;
    t.descriptor = info;
    const auto desc = texture_desc(info);
    t.shared = std::make_shared<Texture::Shared>();
    // MTLTexture.h: PixelFormatView shares the same storage. DXGI's
    // RG16 and RGBA8 typeless families cannot alone expose a R32Uint view.
    // DirectX VulkanOn12 spec, Relaxed Format Casting: declare the other
    // compatible formats at allocation, never reinterpret a legacy resource.
    if (casting_device_ && !heap_id && (info.usage & 16) && info.samples == 1 &&
        (desc.Format == DXGI_FORMAT_R16G16_TYPELESS || desc.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS)) {
        const D3D12_RESOURCE_DESC1 spec{desc.Dimension, desc.Alignment, desc.Width, desc.Height,
            desc.DepthOrArraySize, desc.MipLevels, desc.Format, desc.SampleDesc, desc.Layout, desc.Flags, {}};
        // Every view format goes in the list: the typed members of the
        // family (dxgiformat.h: the five after RG16 and RGBA8 TYPELESS) as
        // well as R32Uint. Listing R32Uint alone left the family's own
        // views out; PUBG's first view of such a texture removed the
        // device (DXGI_ERROR_INVALID_CALL).
        DXGI_FORMAT casts[6];
        for (UINT i = 0; i < 5; ++i) casts[i] = DXGI_FORMAT(desc.Format + 1 + i);
        casts[5] = DXGI_FORMAT_R32_UINT;
        D3D12_HEAP_PROPERTIES props{};
        props.Type = D3D12_HEAP_TYPE_DEFAULT;
        props.CreationNodeMask = props.VisibleNodeMask = 1;
        auto hr = create_resident(t.resource, lock, [&](D3D12_HEAP_FLAGS flags) {
            return casting_device_->CreateCommittedResource3(&props, flags, &spec,
                D3D12_BARRIER_LAYOUT_COMMON, nullptr, nullptr, UINT(std::size(casts)), casts, IID_PPV_ARGS(&t.resource));
        });
        if (hr == E_OUTOFMEMORY) return 0;
        if (FAILED(hr) && hr != E_INVALIDARG && hr != DXGI_ERROR_UNSUPPORTED) check(hr, "Create castable Metal texture");
        t.shared->r32_uint_view = SUCCEEDED(hr);
    }
    if (!t.resource && !heap_id && offset == kAutomaticPlacement && !(info.usage & 16)) place_small(t, desc, lock);
    if (!t.resource) t.resource = allocate_resource(desc, heap_id, t.placement, offset, lock);
    if (!t.resource) return 0;
    if (metal_xr(info.format) && xr_typed_) xr_active_ = true;
    t.shared->activate = heap_id != 0 || t.page;
    set_ranges(t);
    const auto id = next_handle_++;
    textures_.emplace(id, std::move(t));
    return id;
}

uint64_t MetalGraphics::new_texture_view(uint64_t parent, const IPAMetalTextureView& v) {
    const auto& base = live(textures_, "texture", parent);
    if (base.shared->chroma) throw std::invalid_argument("Metal texture views of a video picture are not implemented");
    const auto desc = base.resource->GetDesc();
    Texture t;
    t.resource = base.resource;
    t.page = base.page;
    t.placement = base.placement;
    t.shared = base.shared;
    t.descriptor = v.info;
    t.first_level = base.first_level + v.level;
    t.first_slice = base.first_slice + v.slice;
    t.plane = base.plane + v.plane;
    // The HDR and the LDR formats of ASTC hold the same blocks. AppleMetalGLRenderer keeps every linear ASTC texture of
    // GL in the HDR one (its format table, 0x239d1cb20) and samples a view of the LDR one. The decoded texels are half
    // floats then, and those of an LDR block have the same values in both. (An HDR block would be the error color.)
    const auto kept = astc_format(base.descriptor.format), seen = astc_format(v.info.format);
    if (kept && seen && kept->hdr && !seen->hdr && !seen->srgb && kept->width == seen->width && kept->height == seen->height)
        t.descriptor.format = base.descriptor.format;
    const auto format = view_format(t.descriptor.format, desc.Format);
    if (!compatible_storage_formats(base.descriptor.format, t.descriptor.format) ||
        (format != desc.Format && format_family(format) != desc.Format &&
         !(base.shared->r32_uint_view && format == DXGI_FORMAT_R32_UINT)))
        throw std::invalid_argument("MTLTexture view of pixel format " + std::to_string(base.descriptor.format) + " as " + std::to_string(v.info.format));
    if (!v.info.levels || v.level >= base.descriptor.levels || v.info.levels > base.descriptor.levels - v.level || !v.info.array_length ||
        v.slice >= slices_of(base.descriptor) || slices_of(v.info) > slices_of(base.descriptor) - v.slice || v.info.samples != desc.SampleDesc.Count)
        throw std::invalid_argument("MTLTexture view levels or slices");
    set_ranges(t);
    const auto id = next_handle_++;
    textures_.emplace(id, std::move(t));
    return id;
}

// The encoder restricts attachments to the slices (or W planes) of
// renderTargetArrayLength. Clears and draws use exactly the same view.
D3D12_CPU_DESCRIPTOR_HANDLE MetalGraphics::render_view(Texture& t) {
    if (t.rtv) return t.rtv->GetCPUDescriptorHandleForHeapStart();
    const auto desc = t.resource->GetDesc();
    const bool volume = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D, array = !volume && desc.DepthOrArraySize > 1;
    const UINT slices = slices_of(t.descriptor);
    const UINT planes = (std::max)(1u, UINT(desc.DepthOrArraySize) >> t.first_level);
    if (!(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) ||
        (volume && (!t.descriptor.depth || t.plane >= planes || t.descriptor.depth > planes - t.plane)))
        throw std::invalid_argument("Metal color attachment format " + std::to_string(t.descriptor.format) + " type " + std::to_string(t.descriptor.type) +
            " usage " + std::to_string(t.descriptor.usage));
    D3D12_RENDER_TARGET_VIEW_DESC view{};
    view.Format = texture_format(t.descriptor.format);
    if (volume) {
        view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE3D;
        view.Texture3D = {t.first_level, t.plane, t.descriptor.depth};
    } else if (desc.SampleDesc.Count > 1) {
        view.ViewDimension = array ? D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY : D3D12_RTV_DIMENSION_TEXTURE2DMS;
        if (array) view.Texture2DMSArray = {t.first_slice, slices};
    } else if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
        view.ViewDimension = array ? D3D12_RTV_DIMENSION_TEXTURE1DARRAY : D3D12_RTV_DIMENSION_TEXTURE1D;
        if (array) view.Texture1DArray = {t.first_level, t.first_slice, slices};
        else view.Texture1D = {t.first_level};
    } else {
        view.ViewDimension = array ? D3D12_RTV_DIMENSION_TEXTURE2DARRAY : D3D12_RTV_DIMENSION_TEXTURE2D;
        if (array) view.Texture2DArray = {t.first_level, t.first_slice, slices, 0};
        else view.Texture2D = {t.first_level, 0};
    }
    D3D12_DESCRIPTOR_HEAP_DESC views{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    check(device_->CreateDescriptorHeap(&views, IID_PPV_ARGS(&t.rtv)), "CreateDescriptorHeap RTV");
    device_->CreateRenderTargetView(t.resource.Get(), &view, t.rtv->GetCPUDescriptorHandleForHeapStart());
    return t.rtv->GetCPUDescriptorHandleForHeapStart();
}

D3D12_CPU_DESCRIPTOR_HANDLE MetalGraphics::depth_view(Texture& t) {
    if (t.dsv) return t.dsv->GetCPUDescriptorHandleForHeapStart();
    const auto desc = t.resource->GetDesc();
    const UINT slices = slices_of(t.descriptor);
    if (!(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))
        throw std::invalid_argument("Metal depth/stencil attachment format " + std::to_string(t.descriptor.format) + " type " + std::to_string(t.descriptor.type));
    const bool array = desc.DepthOrArraySize > 1;
    D3D12_DEPTH_STENCIL_VIEW_DESC view{};
    view.Format = texture_format(t.descriptor.format);
    if (desc.SampleDesc.Count > 1) {
        view.ViewDimension = array ? D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY : D3D12_DSV_DIMENSION_TEXTURE2DMS;
        if (array) view.Texture2DMSArray = {t.first_slice, slices};
    } else {
        view.ViewDimension = array ? D3D12_DSV_DIMENSION_TEXTURE2DARRAY : D3D12_DSV_DIMENSION_TEXTURE2D;
        if (array) view.Texture2DArray = {t.first_level, t.first_slice, slices};
        else view.Texture2D = {t.first_level};
    }
    // The second view is read-only: the same pass can sample the texture.
    D3D12_DESCRIPTOR_HEAP_DESC views{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    check(device_->CreateDescriptorHeap(&views, IID_PPV_ARGS(&t.dsv)), "CreateDescriptorHeap DSV");
    auto handle = t.dsv->GetCPUDescriptorHandleForHeapStart();
    device_->CreateDepthStencilView(t.resource.Get(), &view, handle);
    view.Flags = D3D12_DSV_FLAG_READ_ONLY_DEPTH;
    if (t.descriptor.format == 253 || t.descriptor.format == 260 || t.descriptor.format == 261) view.Flags |= D3D12_DSV_FLAG_READ_ONLY_STENCIL;
    handle.ptr += device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    device_->CreateDepthStencilView(t.resource.Get(), &view, handle);
    return t.dsv->GetCPUDescriptorHandleForHeapStart();
}

ID3D12DescriptorHeap* MetalGraphics::texture_srv(Texture& t, bool kept) {
    texture_sample_view::ensure(kept ? t.kept_srv : t.srv,[&] {
        const auto& info = t.descriptor;
        const UINT levels = info.levels, first = t.first_level, slice = t.first_slice;
        D3D12_SHADER_RESOURCE_VIEW_DESC v{};
        UINT plane = 0;
        switch (info.format) {
        case 250: v.Format = DXGI_FORMAT_R16_UNORM; break;
        case 252: v.Format = DXGI_FORMAT_R32_FLOAT; break;
        case 260: v.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS; break;
        // Stencil8 and X32_Stencil8 read the stencil plane as an unsigned red.
        case 253: case 261: v.Format = DXGI_FORMAT_X32_TYPELESS_G8X24_UINT; plane = 1; break;
        default: v.Format = view_format(info.format, t.resource->GetDesc().Format);
        }
        auto representation = texture_sample_view::Representation::Regular;
        if (info.format == 253 || info.format == 261) representation = texture_sample_view::Representation::StencilGreen;
        else if (info.format == metal_r8_srgb) representation = texture_sample_view::Representation::RedSrgb;
        else if (info.format == metal_rg8_srgb) representation = texture_sample_view::Representation::RedGreenSrgb;
        else if (metal_alpha_one(info.format)) representation = texture_sample_view::Representation::AlphaOne;
        v.Shader4ComponentMapping = texture_sample_view::mapping(info.swizzle, representation);
        const bool array = t.resource->GetDesc().DepthOrArraySize > 1 && slice; // one slice in the middle
        if (t.plane) throw std::invalid_argument("Metal shader view of one depth plane");
        switch (info.type) {
        case 0: v.ViewDimension = array ? D3D12_SRV_DIMENSION_TEXTURE1DARRAY : D3D12_SRV_DIMENSION_TEXTURE1D;
                if (array) v.Texture1DArray = {first, levels, slice, 1, 0}; else v.Texture1D = {first, levels, 0}; break;
        case 1: v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1DARRAY; v.Texture1DArray = {first, levels, slice, info.array_length, 0}; break;
        case 2: v.ViewDimension = array ? D3D12_SRV_DIMENSION_TEXTURE2DARRAY : D3D12_SRV_DIMENSION_TEXTURE2D;
                if (array) v.Texture2DArray = {first, levels, slice, 1, plane, 0}; else v.Texture2D = {first, levels, plane, 0}; break;
        case 3: v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY; v.Texture2DArray = {first, levels, slice, info.array_length, plane, 0}; break;
        case 4: v.ViewDimension = array ? D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY : D3D12_SRV_DIMENSION_TEXTURE2DMS;
                if (array) v.Texture2DMSArray = {slice, 1}; break;
        case 5: if (array) { v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY; v.TextureCubeArray = {first, levels, slice, 1, 0}; }
                else { v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE; v.TextureCube = {first, levels, 0}; } break;
        case 6: v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY; v.TextureCubeArray = {first, levels, slice, info.array_length, 0}; break;
        case 7: v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D; v.Texture3D = {first, levels, 0}; break;
        case 8: v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY; v.Texture2DMSArray = {slice, info.array_length}; break;
        default: throw std::invalid_argument("Metal shader texture dimension " + std::to_string(info.type));
        }
        return v;
    },[&] {
        D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        Ptr<ID3D12DescriptorHeap> pending;
        check(device_->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&pending)), "Metal texture view heap");
        return pending;
    },[&](const Ptr<ID3D12DescriptorHeap>& pending, const D3D12_SHADER_RESOURCE_VIEW_DESC& v) {
        device_->CreateShaderResourceView(kept ? t.shared->kept.Get() : t.resource.Get(), &v, pending->GetCPUDescriptorHandleForHeapStart());
    });
    return kept ? t.kept_srv.Get() : t.srv.Get();
}

// IPAMetalKeepContents: a copy of all that the view shows, for the draws of a
// render pass that sample it and draw into it. D3D12 has no such pair of states.
void MetalGraphics::keep_contents(ID3D12GraphicsCommandList* list, Texture& t, uint32_t pass, ResourceStates& states) {
    auto& shared = *t.shared;
    const auto desc = t.resource->GetDesc();
    if (!shared.kept) {
        auto copy = desc;
        copy.Alignment = 0;
        // Only a render or depth target can have several samples.
        if (desc.SampleDesc.Count == 1) copy.Flags = D3D12_RESOURCE_FLAG_NONE;
        std::shared_ptr<Placement> none;
        shared.kept = allocate_resource(copy, 0, none);
        if (!shared.kept) throw std::runtime_error("Metal storage for the contents before a render pass");
    }
    activate(list, t.resource.Get(), shared.activate);
    states.use(t.resource.Get(), t.all, D3D12_RESOURCE_STATE_COPY_SOURCE);
    states.use(shared.kept.Get(), t.all, D3D12_RESOURCE_STATE_COPY_DEST);
    states.flush(list);
    const UINT slices = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : desc.DepthOrArraySize;
    const UINT planes = desc.Format == DXGI_FORMAT_R32G8X24_TYPELESS ? 2 : 1, plane = desc.MipLevels * slices;
    for (UINT i = 0; i < plane * planes; ++i) {
        if (!t.all.overlaps({i % plane % desc.MipLevels, 1, i % plane / desc.MipLevels, 1})) continue;
        D3D12_TEXTURE_COPY_LOCATION from{t.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, to = from;
        to.pResource = shared.kept.Get();
        from.SubresourceIndex = to.SubresourceIndex = i;
        list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    }
    shared.kept_pass = pass;
    shared.kept_range = t.all;
}

// Whether a rasterizer ordered view can stand for a colour attachment in this
// format: it reads and stores the values that the render target does.
bool MetalGraphics::ordered_format(uint32_t format) const {
    if (!ordered_attachments_ || (metal_compact(format) && format != metal_abgr4) || metal_alpha_one(format)) return false;
    const auto host = texture_format(format);
    if (uav_format(host) != host) return false; // sRGB
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{host};
    constexpr auto needed = D3D12_FORMAT_SUPPORT2_UAV_TYPED_LOAD | D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE;
    return SUCCEEDED(device_->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support))) &&
           (support.Support2 & needed) == needed;
}

D3D12_UNORDERED_ACCESS_VIEW_DESC MetalGraphics::writable_view(const Texture& t) {
    const auto& info = t.descriptor;
    // A view for writes has no component mapping to read the alpha as 1 with.
    if (metal_rgbx_storage(info.format)) throw std::invalid_argument(std::string("Metal shader writes to MTLPixelFormat") + format_name(info.format));
    D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
    view.Format = uav_format(texture_format(info.format));
    const auto desc = t.resource->GetDesc();
    if (!(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
        throw std::invalid_argument("Metal compute texture lacks shader-write usage or format support");
    const bool array = desc.DepthOrArraySize > 1;
    switch (info.type) {
    case 0:
        if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D || array)
            throw std::invalid_argument("Metal writable 1D view requires a standalone 1D resource");
        view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1D;
        view.Texture1D = {t.first_level};
        break;
    case 1:
        if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE1D)
            throw std::invalid_argument("Metal writable 1D array view requires a 1D resource");
        view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE1DARRAY;
        view.Texture1DArray = {t.first_level, t.first_slice, info.array_length};
        break;
    case 2:
        view.ViewDimension = array && t.first_slice ? D3D12_UAV_DIMENSION_TEXTURE2DARRAY : D3D12_UAV_DIMENSION_TEXTURE2D;
        if (array && t.first_slice) view.Texture2DArray = {t.first_level, t.first_slice, 1, 0};
        else view.Texture2D = {t.first_level, 0};
        break;
    case 3: case 5: case 6: // a cube is written as an array of faces
        view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
        view.Texture2DArray = {t.first_level, t.first_slice, slices_of(info), 0};
        break;
    case 7:
        view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
        view.Texture3D = {t.first_level, 0, UINT(-1)};
        break;
    default: throw std::invalid_argument("Metal compute writable texture dimension " + std::to_string(info.type));
    }
    return view;
}

void MetalGraphics::copy_texture(ID3D12GraphicsCommandList* list, std::vector<Ptr<ID3D12Resource>>& temporaries,
                                 const IPAMetalTextureCopy& given) {
    auto c = given;
    auto& source = live(textures_, "texture", c.source);
    auto& destination = live(textures_, "texture", c.destination);
    const auto from = source.resource->GetDesc(), to = destination.resource->GetDesc();
    const auto endpoint = [](const Texture& t, const D3D12_RESOURCE_DESC& desc, uint32_t level, uint32_t slice) {
        const auto& info = t.descriptor;
        return texture_copy::Endpoint{{desc.MipLevels, slices_of(desc)},
            {t.first_level, t.first_slice, info.levels, texture_copy::view_slices(info.type, info.array_length)}, {level, slice}};
    };
    const auto copy = texture_copy::resolve_pair(endpoint(source, from, c.source_level, c.source_slice),
                                                 endpoint(destination, to, c.destination_level, c.destination_slice));
    if (!copy) throw std::invalid_argument("MTLBlitCommandEncoder texture copy levels or slices outside the current texture view");
    const auto [source_level, source_slice, from_index] = copy->source;
    const auto [destination_level, destination_slice, to_index] = copy->destination;
    const auto inside = [&](const Texture& t, const D3D12_RESOURCE_DESC& desc, UINT level, UINT slice, const uint32_t* origin) {
        const bool volume = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
        const uint64_t size[]{std::max<UINT64>(1, desc.Width >> level), std::max(1u, desc.Height >> level),
                              volume ? std::max(1u, UINT(desc.DepthOrArraySize) >> level) : 1u};
        bool ok = level < desc.MipLevels && slice < slices_of(desc) && !t.plane;
        for (int i = 0; i < 3; ++i) ok = ok && c.size[i] && origin[i] <= size[i] && c.size[i] <= size[i] - origin[i];
        return ok;
    };
    uint32_t wanted[]{c.size[0], c.size[1]};
    clip_to_level(source, source_level, c.from[0], c.from[1], c.size[0], c.size[1]);
    clip_to_level(destination, destination_level, c.to[0], c.to[1], wanted[0], wanted[1]);
    // Texels beyond the edge of the source level are part of its blocks, but are not stored.
    const bool hidden = wanted[0] > c.size[0] || wanted[1] > c.size[1];
    for (int i = 0; i < 2; ++i) c.size[i] = std::min(c.size[i], wanted[i]);
    if (metal_422(source.descriptor.format) && ((c.from[0] | c.to[0] | c.size[0]) & 1))
        throw std::invalid_argument("Metal 422 blit splits a pixel pair");
    const auto blocks_from = block_shape(source.descriptor.format), blocks_to = block_shape(destination.descriptor.format);
    const bool phone = (blocks_from && blocks_from == blocks_to) ||
        (pvrtc_format(source.descriptor.format) && (source.descriptor.format & ~1u) == (destination.descriptor.format & ~1u));
    // The same blocks of a large and of a small picture: one is stored as BC7 and the other as texels.
    const bool mixed = phone && recompressed(source.descriptor.format, from.Format) != recompressed(destination.descriptor.format, to.Format);
    if (!compatible_storage_formats(source.descriptor.format, destination.descriptor.format) ||
        hidden || !inside(source, from, source_level, source_slice, c.from) || !inside(destination, to, destination_level, destination_slice, c.to) ||
        (!mixed && format_family(from.Format) != format_family(to.Format)) || from.SampleDesc.Count != to.SampleDesc.Count)
    {
        std::ostringstream detail;
        const auto side = [&](const Texture& t, const D3D12_RESOURCE_DESC& desc, UINT level, UINT slice, const uint32_t* origin) {
            detail << " pixelFormat=" << t.descriptor.format << " type=" << t.descriptor.type << " samples=" << desc.SampleDesc.Count << " texture=" << desc.Width
                   << 'x' << desc.Height << 'x' << desc.DepthOrArraySize << " levels=" << desc.MipLevels << " level=" << level << " slice=" << slice
                   << " origin=" << origin[0] << ',' << origin[1] << ',' << origin[2];
        };
        detail << "MTLBlitCommandEncoder texture copy size=" << given.size[0] << 'x' << given.size[1] << 'x' << given.size[2] << " from";
        side(source, from, source_level, source_slice, c.from);
        detail << " to";
        side(destination, to, destination_level, destination_slice, c.to);
        throw std::invalid_argument(detail.str());
    }
    const bool one_subresource = source.resource == destination.resource && from_index == to_index;
    activate(list, source.resource.Get(), source.shared->activate);
    activate(list, destination.resource.Get(), destination.shared->activate);
    if (phone && copy_kept_blocks(list, temporaries, source, source_level, source_slice, destination, destination_level, destination_slice, c)) return;
    ResourceStates states;
    if (!one_subresource) {
        states.use(source.resource.Get(), {source_level, 1, source_slice, 1}, D3D12_RESOURCE_STATE_COPY_SOURCE);
        states.use(destination.resource.Get(), {destination_level, 1, destination_slice, 1}, D3D12_RESOURCE_STATE_COPY_DEST);
        states.flush(list);
    }
    // Depth, stencil and multisample textures are copied as a whole.
    const bool whole = from.SampleDesc.Count > 1 || (from.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    if (one_subresource && whole) throw std::invalid_argument("MTLBlitCommandEncoder copy of a depth or multisample texture onto itself");
    if (whole && (c.from[0] || c.from[1] || c.to[0] || c.to[1] || c.size[0] != std::max<UINT64>(1, from.Width >> source_level) ||
                  c.size[1] != std::max(1u, from.Height >> source_level) || c.size[0] != std::max<UINT64>(1, to.Width >> destination_level) ||
                  c.size[1] != std::max(1u, to.Height >> destination_level)))
        throw std::invalid_argument("MTLBlitCommandEncoder partial copy of a depth or multisample texture");
    const bool blocks = (from.Format >= DXGI_FORMAT_BC1_TYPELESS && from.Format <= DXGI_FORMAT_BC5_SNORM) ||
                        (from.Format >= DXGI_FORMAT_BC6H_TYPELESS && from.Format <= DXGI_FORMAT_BC7_UNORM_SRGB);
    const auto edge = [&](UINT value) { return blocks ? (value + 3) & ~3u : value; };
    const D3D12_BOX box{c.from[0], c.from[1], c.from[2], edge(c.from[0] + c.size[0]), edge(c.from[1] + c.size[1]), c.from[2] + c.size[2]};
    if (one_subresource) {
        // Metal copies between regions of one mip and slice; D3D12
        // CopyTextureRegion takes two subresources. The region goes through
        // a texture of its own size, so overlapping regions copy as a whole.
        D3D12_RESOURCE_DESC desc = from;
        desc.Alignment = 0;
        desc.Width = box.right - box.left;
        desc.Height = box.bottom - box.top;
        desc.DepthOrArraySize = UINT16(from.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? box.back - box.front : 1);
        desc.MipLevels = 1;
        desc.Flags = D3D12_RESOURCE_FLAG_NONE;
        const D3D12_HEAP_PROPERTIES props{D3D12_HEAP_TYPE_DEFAULT};
        Ptr<ID3D12Resource> region;
        check(device_->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                               IID_PPV_ARGS(&region)), "Create blit region texture");
        D3D12_TEXTURE_COPY_LOCATION texture{source.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        D3D12_TEXTURE_COPY_LOCATION kept{region.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        texture.SubresourceIndex = from_index;
        kept.SubresourceIndex = 0;
        states.use(source.resource.Get(), {source_level, 1, source_slice, 1}, D3D12_RESOURCE_STATE_COPY_SOURCE);
        states.flush(list);
        list->CopyTextureRegion(&kept, 0, 0, 0, &texture, &box);
        D3D12_RESOURCE_BARRIER readable{};
        readable.Transition = {region.Get(), 0, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE};
        list->ResourceBarrier(1, &readable);
        states.use(destination.resource.Get(), {destination_level, 1, destination_slice, 1}, D3D12_RESOURCE_STATE_COPY_DEST);
        states.flush(list);
        const D3D12_BOX all{0, 0, 0, UINT(desc.Width), desc.Height, desc.DepthOrArraySize};
        list->CopyTextureRegion(&texture, c.to[0], c.to[1], c.to[2], &kept, &all);
        states.finish(list);
        temporaries.push_back(std::move(region)); // until the list has run
        return;
    }
    for (UINT plane = 0; plane < (from.Format == DXGI_FORMAT_R32G8X24_TYPELESS ? 2u : 1u); ++plane) {
        D3D12_TEXTURE_COPY_LOCATION read{source.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        D3D12_TEXTURE_COPY_LOCATION write{destination.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        read.SubresourceIndex = from_index + plane * from.MipLevels * slices_of(from);
        write.SubresourceIndex = to_index + plane * to.MipLevels * slices_of(to);
        list->CopyTextureRegion(&write, c.to[0], c.to[1], c.to[2], &read, whole ? nullptr : &box);
    }
    states.finish(list);
    if (!phone) destination.shared->compressed_mips.erase(to_index);
}

// A pass with a Depth32Float texture and a separate Stencil8 one (Metal.m)
// draws into the Stencil8 storage, which has a depth plane (texture_format).
// The depth moves between the two through a buffer: copies between a buffer
// and a whole depth subresource are defined for each plane by its footprint.
void MetalGraphics::copy_depth_plane(ID3D12GraphicsCommandList* list, std::vector<Ptr<ID3D12Resource>>& temporaries,
                                     const IPAMetalTextureCopy& c) {
    auto& source = live(textures_, "texture", c.source);
    auto& destination = live(textures_, "texture", c.destination);
    const auto from = source.resource->GetDesc(), to = destination.resource->GetDesc();
    const UINT source_level = c.source_level + source.first_level, source_slice = c.source_slice + source.first_slice;
    const UINT destination_level = c.destination_level + destination.first_level, destination_slice = c.destination_slice + destination.first_slice;
    const auto size = [](const D3D12_RESOURCE_DESC& d, UINT level) {
        return std::pair{std::max<UINT64>(1, d.Width >> level), std::max(1u, d.Height >> level)};
    };
    const bool depth_planes = (from.Flags & to.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) && from.SampleDesc.Count == 1 &&
        to.SampleDesc.Count == 1 && from.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && to.Dimension == from.Dimension;
    if (!depth_planes || source_level >= from.MipLevels || source_slice >= slices_of(from) || destination_level >= to.MipLevels ||
        destination_slice >= slices_of(to) || size(from, source_level) != size(to, destination_level) || source.resource == destination.resource)
        throw std::invalid_argument("Metal depth plane copy from pixel format " + std::to_string(source.descriptor.format) + " to " +
                                    std::to_string(destination.descriptor.format));
    D3D12_TEXTURE_COPY_LOCATION read{source.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION write{destination.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    read.SubresourceIndex = source_level + source_slice * from.MipLevels;           // plane 0
    write.SubresourceIndex = destination_level + destination_slice * to.MipLevels;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT out{}, in{};
    UINT64 bytes = 0, other = 0;
    device_->GetCopyableFootprints(&from, read.SubresourceIndex, 1, 0, &out, nullptr, nullptr, &bytes);
    device_->GetCopyableFootprints(&to, write.SubresourceIndex, 1, 0, &in, nullptr, nullptr, &other);
    // The pitch of a planar depth plane may be wider than its texels (WARP
    // gives D32_FLOAT_S8X24 plane 0 eight bytes a texel); both sides use the wider one.
    const auto same = [](const D3D12_SUBRESOURCE_FOOTPRINT& a, const D3D12_SUBRESOURCE_FOOTPRINT& b) {
        return a.Format == b.Format && a.Width == b.Width && a.Height == b.Height && a.Depth == b.Depth;
    };
    if (bytes == UINT64_MAX || other == UINT64_MAX || !same(out.Footprint, in.Footprint))
        throw std::invalid_argument("Metal depth plane copy between depth formats of different sizes: pixel format " +
            std::to_string(source.descriptor.format) + " (DXGI " + std::to_string(out.Footprint.Format) + ", row " +
            std::to_string(out.Footprint.RowPitch) + ", " + std::to_string(bytes) + " bytes) to " + std::to_string(destination.descriptor.format) +
            " (DXGI " + std::to_string(in.Footprint.Format) + ", row " + std::to_string(in.Footprint.RowPitch) + ", " + std::to_string(other) + " bytes)");
    out.Footprint.RowPitch = in.Footprint.RowPitch = std::max(out.Footprint.RowPitch, in.Footprint.RowPitch);
    out.Offset = in.Offset = 0;
    // One buffer for each texture with a stencil plane: a pass loads from and
    // stores to the same pair, in the order of the queue.
    auto& owner = from.Format == DXGI_FORMAT_R32G8X24_TYPELESS ? *source.shared : *destination.shared;
    const UINT64 length = UINT64(out.Footprint.RowPitch) * out.Footprint.Height * out.Footprint.Depth;
    if (!owner.depth_staging || owner.depth_staging->GetDesc().Width < length) {
        D3D12_HEAP_PROPERTIES props{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC buffer{};
        buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer.Width = length;
        buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = 1;
        buffer.SampleDesc.Count = 1;
        buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (owner.depth_staging) temporaries.push_back(std::move(owner.depth_staging)); // earlier copies may still use it
        check(device_->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                               IID_PPV_ARGS(&owner.depth_staging)), "Create depth plane staging buffer");
    }
    auto* staging = owner.depth_staging.Get();
    activate(list, source.resource.Get(), source.shared->activate);
    activate(list, destination.resource.Get(), destination.shared->activate);
    ResourceStates states;
    states.use(source.resource.Get(), {source_level, 1, source_slice, 1}, D3D12_RESOURCE_STATE_COPY_SOURCE);
    states.use(destination.resource.Get(), {destination_level, 1, destination_slice, 1}, D3D12_RESOURCE_STATE_COPY_DEST);
    states.flush(list);
    // The buffer is in COMMON between uses (created so, and returned below).
    D3D12_RESOURCE_BARRIER turn{};
    turn.Transition = {staging, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST};
    list->ResourceBarrier(1, &turn);
    D3D12_TEXTURE_COPY_LOCATION middle{staging, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    middle.PlacedFootprint = out;
    list->CopyTextureRegion(&middle, 0, 0, 0, &read, nullptr);
    turn.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    turn.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    list->ResourceBarrier(1, &turn);
    middle.PlacedFootprint = in;
    list->CopyTextureRegion(&write, 0, 0, 0, &middle, nullptr);
    turn.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    turn.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    list->ResourceBarrier(1, &turn);
    states.finish(list);
}

// MTLBlitCommandEncoder.h generateMipmapsForTexture: each level is filtered
// from the one before. The texture itself may lack render target usage.
// On a volume the D3D12 subresource is the whole mip, not a depth plane.
// Render the destination one depth plane at a time, but transition the mip
// once and refer to the previous level as a 3D texture for linear Z filtering.
void MetalGraphics::generate_volume_mipmaps(ID3D12GraphicsCommandList* list, DescriptorTables& pages,
                                             std::vector<Ptr<ID3D12Resource>>& temporaries, Texture& t) {
    const auto desc=t.resource->GetDesc();
    const auto format=texture_format(t.descriptor.format);
    const UINT levels=t.descriptor.levels;
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{format};
    check(device_->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT,&support,sizeof(support)), "3D mipmap format support");
    constexpr auto required = D3D12_FORMAT_SUPPORT1_TEXTURE3D | D3D12_FORMAT_SUPPORT1_RENDER_TARGET |
                              D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE;
    if (t.descriptor.type!=7 || t.plane || t.first_slice || t.placement || t.shared->address ||
        t.shared->linear_buffer || desc.SampleDesc.Count!=1 || astc_format(t.descriptor.format) ||
        etc_format(t.descriptor.format) || (support.Support1 & required)!=required)
        throw std::invalid_argument("MTLBlitCommandEncoder generateMipmapsForTexture 3D format " + std::to_string(t.descriptor.format));
    static constexpr char shader[]=R"(
        struct Vertex { float4 pos : SV_Position; float2 uv : TEXCOORD; };
        Vertex vertex(uint id : SV_VertexID) {
            Vertex v;
            v.uv = float2((id << 1) & 2, id & 2);
            v.pos = float4(v.uv * float2(2,-2) + float2(-1,1), 0, 1);
            return v;
        }
        Texture3D<float4> source : register(t0);
        SamplerState filtering : register(s0);
        cbuffer MipPlane : register(b0) { float center_z; }
        float4 pixel(Vertex v) : SV_Target { return source.SampleLevel(filtering, float3(v.uv, center_z), 0); }
    )";
    if (!volume_mipmap_root_) {
        D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,1,0,0,0};
        D3D12_ROOT_PARAMETER params[2]{};
        params[0].ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[0].DescriptorTable={1,&range};
        params[0].ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
        params[1].ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[1].Constants={0,0,1};
        params[1].ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter=D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        sampler.AddressU=sampler.AddressV=sampler.AddressW=D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MaxAnisotropy=1;
        sampler.ComparisonFunc=D3D12_COMPARISON_FUNC_ALWAYS;
        sampler.ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC root{2,params,1,&sampler,D3D12_ROOT_SIGNATURE_FLAG_NONE};
        Ptr<ID3DBlob> root_blob;
        check(D3D12SerializeRootSignature(&root,D3D_ROOT_SIGNATURE_VERSION_1,&root_blob,nullptr),"Serialize 3D mipmap root");
        check(device_->CreateRootSignature(0,root_blob->GetBufferPointer(),root_blob->GetBufferSize(),
              IID_PPV_ARGS(&volume_mipmap_root_)),"Create 3D mipmap root");
    }
    auto& pipeline=volume_mipmap_pipelines_[format];
    if (!pipeline) {
        Ptr<ID3DBlob> vs,ps,error;
        check(D3DCompile(shader,sizeof(shader)-1,nullptr,nullptr,nullptr,"vertex","vs_5_0",D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&vs,&error),"3D mipmap vertex shader");
        check(D3DCompile(shader,sizeof(shader)-1,nullptr,nullptr,nullptr,"pixel","ps_5_0",D3DCOMPILE_OPTIMIZATION_LEVEL3,0,&ps,&error),"3D mipmap pixel shader");
        D3D12_GRAPHICS_PIPELINE_STATE_DESC state{};
        state.pRootSignature=volume_mipmap_root_.Get();
        state.VS={vs->GetBufferPointer(),vs->GetBufferSize()};
        state.PS={ps->GetBufferPointer(),ps->GetBufferSize()};
        state.BlendState.RenderTarget[0].RenderTargetWriteMask=D3D12_COLOR_WRITE_ENABLE_ALL;
        state.RasterizerState.FillMode=D3D12_FILL_MODE_SOLID;
        state.RasterizerState.CullMode=D3D12_CULL_MODE_NONE;
        state.RasterizerState.DepthClipEnable=TRUE;
        state.PrimitiveTopologyType=D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        state.SampleMask=UINT_MAX;
        state.SampleDesc.Count=state.NumRenderTargets=1;
        state.RTVFormats[0]=format;
        check(device_->CreateGraphicsPipelineState(&state,IID_PPV_ARGS(&pipeline)),"Create 3D mipmap pipeline");
    }
    auto chain=desc;
    chain.Width=std::max<UINT64>(1,desc.Width>>t.first_level);
    chain.Height=std::max(1u,desc.Height>>t.first_level);
    chain.DepthOrArraySize=UINT16(std::max(1u,UINT(desc.DepthOrArraySize)>>t.first_level));
    chain.MipLevels=UINT16(levels);
    chain.Format=format;
    chain.Alignment=0;
    chain.Flags=D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    const bool round_xr = xr_typed_ && metal_xr(t.descriptor.format);
    if (round_xr) chain.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    const auto layer_count=[&](UINT level) { return std::max(1u,UINT(chain.DepthOrArraySize)>>level); };
    std::vector<UINT> first_target(levels+1);
    for (UINT level=1;level<levels;++level) first_target[level+1]=first_target[level]+layer_count(level);
    static const bool force_scratch=std::getenv("IPA_METAL_MIP_FORCE_SCRATCH")!=nullptr;
    const bool direct=(!round_xr || (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) && !force_scratch && (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) &&
        !(desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) &&
        (desc.Format==format || desc.Format==format_family(format));
    Ptr<ID3D12Resource> work;
    if (!direct) {
        std::shared_ptr<Placement> none;
        work=allocate_resource(chain,0,none);
        if (!work) throw std::runtime_error("3D mipmap scratch volume");
    }
    auto* filtered=direct ? t.resource.Get() : work.Get();
    const UINT base_mip=direct ? t.first_level : 0;
    Ptr<ID3D12DescriptorHeap> sources,targets;
    D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,levels-1,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
    check(device_->CreateDescriptorHeap(&heap,IID_PPV_ARGS(&sources)),"3D mipmap views");
    heap={D3D12_DESCRIPTOR_HEAP_TYPE_RTV,first_target.back(),D3D12_DESCRIPTOR_HEAP_FLAG_NONE,0};
    check(device_->CreateDescriptorHeap(&heap,IID_PPV_ARGS(&targets)),"3D mipmap targets");
    const UINT target_step=device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    for (UINT level=1;level<levels;++level) {
        auto source=sources->GetCPUDescriptorHandleForHeapStart();
        source.ptr+=size_t(level-1)*descriptor_step_[0];
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format=format;
        srv.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE3D;
        srv.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture3D={base_mip+level-1,1,0};
        device_->CreateShaderResourceView(filtered,&srv,source);
        for (UINT z=0;z<layer_count(level);++z) {
            auto target=targets->GetCPUDescriptorHandleForHeapStart();
            target.ptr+=size_t(first_target[level]+z)*target_step;
            D3D12_RENDER_TARGET_VIEW_DESC rtv{};
            rtv.Format=format;
            rtv.ViewDimension=D3D12_RTV_DIMENSION_TEXTURE3D;
            rtv.Texture3D={base_mip+level,z,1};
            device_->CreateRenderTargetView(filtered,&rtv,target);
        }
    }
    static const bool trace=std::getenv("IPA_TRACE_METAL_MIP")!=nullptr;
    if (trace)
        std::fprintf(stderr,"[metal-mip] path=%s base=%u depth=%u levels=%u views=%u copies=%u\n",
                     direct ? "volume-direct" : "volume-scratch",t.first_level,UINT(chain.DepthOrArraySize),levels,
                     first_target.back(),direct ? 0u : levels);
    activate(list,t.resource.Get(),t.shared->activate);
    pages.bound[0]=pages.bound[1]=nullptr;
    list->SetDescriptorHeaps(1,sources.GetAddressOf());
    list->SetPipelineState(pipeline.Get());
    list->SetGraphicsRootSignature(volume_mipmap_root_.Get());
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ResourceStates states;
    D3D12_TEXTURE_COPY_LOCATION original{t.resource.Get(),D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION part{work.Get(),D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    if (!direct) {
        original.SubresourceIndex=t.first_level;
        part.SubresourceIndex=0;
        states.use(t.resource.Get(),{t.first_level,1,0,1},D3D12_RESOURCE_STATE_COPY_SOURCE);
        states.use(work.Get(),{0,1,0,1},D3D12_RESOURCE_STATE_COPY_DEST);
        states.flush(list);
        list->CopyTextureRegion(&part,0,0,0,&original,nullptr);
    }
    for (UINT level=1;level<levels;++level) {
        states.use(filtered,{base_mip+level-1,1,0,1},D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        states.use(filtered,{base_mip+level,1,0,1},D3D12_RESOURCE_STATE_RENDER_TARGET);
        states.flush(list);
        auto source=sources->GetGPUDescriptorHandleForHeapStart();
        source.ptr+=uint64_t(level-1)*descriptor_step_[0];
        list->SetGraphicsRootDescriptorTable(0,source);
        const D3D12_RECT area{0,0,LONG(std::max<UINT64>(1,chain.Width>>level)),LONG(std::max(1u,chain.Height>>level))};
        const D3D12_VIEWPORT vp{0,0,float(area.right),float(area.bottom),0,1};
        list->RSSetViewports(1,&vp);
        list->RSSetScissorRects(1,&area);
        const UINT depth=layer_count(level);
        for (UINT z=0;z<depth;++z) {
            auto target=targets->GetCPUDescriptorHandleForHeapStart();
            target.ptr+=size_t(first_target[level]+z)*target_step;
            list->OMSetRenderTargets(1,&target,FALSE,nullptr);
            const float z_center=(float(z)+0.5f)/float(depth);
            list->SetGraphicsRoot32BitConstant(1,std::bit_cast<uint32_t>(z_center),0);
            list->DrawInstanced(3,1,0,0);
        }
        if (round_xr) {
            const XRWrite w{filtered, t.descriptor.format, base_mip+level, 0, 1};
            finish_xr(list, pages, states, {&w, 1});
            list->SetDescriptorHeaps(1,sources.GetAddressOf());
            list->SetPipelineState(pipeline.Get());
        }
    }
    if (!direct) {
        states.use(work.Get(),{1,levels-1,0,1},D3D12_RESOURCE_STATE_COPY_SOURCE);
        states.use(t.resource.Get(),{t.first_level+1,levels-1,0,1},D3D12_RESOURCE_STATE_COPY_DEST);
        states.flush(list);
    }
    for (UINT level=1;level<levels;++level) {
        const UINT target_level=t.first_level+level;
        if (!direct) {
            original.SubresourceIndex=target_level;
            part.SubresourceIndex=level;
            list->CopyTextureRegion(&original,0,0,0,&part,nullptr);
        }
        t.shared->compressed_mips.erase(target_level);
    }
    states.finish(list);
    pages.compute.push_back(std::move(sources));
    if (work) temporaries.push_back(std::move(work));
}

// MTLRenderPass.h: the resolved depth is that of sample 0, or the least or
// greatest of the pixel; the resolved stencil is that of sample 0 or of the
// sample whose depth was taken. D3D12 has no such resolve for every format and
// filter, so a draw reads the samples and writes the plane. Stencil is written
// one bit at a time: SV_StencilRef needs a feature that NVIDIA lacks.
void MetalGraphics::resolve_depth(ID3D12GraphicsCommandList* list, DescriptorTables& pages, const IPAMetalTextureCopy& c) {
    static constexpr char shader[] = R"(
        Texture2DMSArray<float> depths : register(t0);
        Texture2DMSArray<uint2> stencils : register(t1);
        cbuffer Resolve : register(b0) { uint samples, depth_filter, stencil_filter, bit; };
        float4 vertex(uint id : SV_VertexID) : SV_Position {
            return float4(float2((id << 1) & 2, id & 2) * float2(2,-2) + float2(-1,1), 0, 1);
        }
        float chosen(int3 at, out uint sample_index) {
            float value = depths.Load(at, 0);
            sample_index = 0;
            for (uint i = 1; depth_filter && i < samples; ++i) {
                float other = depths.Load(at, i);
                if (depth_filter == 1 ? other < value : other > value) { value = other; sample_index = i; }
            }
            return value;
        }
        float depth(float4 pos : SV_Position) : SV_Depth {
            uint ignored;
            return chosen(int3(pos.xy, 0), ignored);
        }
        void stencil(float4 pos : SV_Position) {
            int3 at = int3(pos.xy, 0);
            uint from = 0;
            if (stencil_filter) chosen(at, from);
            if (!(stencils.Load(at, from).y & bit)) discard;
        }
    )";
    auto& source = live(textures_, "texture", c.source);
    auto& destination = live(textures_, "texture", c.destination);
    const auto from = source.resource->GetDesc(), to = destination.resource->GetDesc();
    const UINT level = destination.first_level + c.destination_level, slice = destination.first_slice + c.destination_slice;
    const bool stencil = c.from[2], planar = from.Format == DXGI_FORMAT_R32G8X24_TYPELESS;
    if (!(from.Flags & to.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) || from.SampleDesc.Count < 2 || to.SampleDesc.Count != 1 ||
        to.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || level >= to.MipLevels || slice >= slices_of(to) ||
        from.Width != std::max<UINT64>(1, to.Width >> level) || from.Height != std::max(1u, to.Height >> level) ||
        (from.Format == DXGI_FORMAT_R16_TYPELESS) != (to.Format == DXGI_FORMAT_R16_TYPELESS) ||
        (stencil && (!planar || to.Format != DXGI_FORMAT_R32G8X24_TYPELESS)) || c.from[0] > 2 || c.from[1] > 1)
        throw std::invalid_argument("Metal depth or stencil resolve from pixel format " + std::to_string(source.descriptor.format) +
                                    " to " + std::to_string(destination.descriptor.format));
    if (!depth_resolve_root_) {
        D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0};
        D3D12_ROOT_PARAMETER parameters[2]{};
        parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        parameters[0].DescriptorTable = {1, &range};
        parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        parameters[1].Constants = {0, 0, 4};
        parameters[0].ShaderVisibility = parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC root{2, parameters, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        Ptr<ID3DBlob> blob;
        check(D3D12SerializeRootSignature(&root, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr), "Serialize depth resolve root");
        check(device_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&depth_resolve_root_)), "Create depth resolve root");
    }
    const auto format = to.Format == DXGI_FORMAT_R16_TYPELESS ? DXGI_FORMAT_D16_UNORM
        : to.Format == DXGI_FORMAT_R32_TYPELESS ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    const auto pipeline_for = [&](unsigned mask) {
        auto& pipeline = depth_resolve_pipelines_[{format, mask}];
        if (pipeline) return pipeline.Get();
        Ptr<ID3DBlob> vs, ps, error;
        check(D3DCompile(shader, sizeof(shader) - 1, nullptr, nullptr, nullptr, "vertex", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vs, &error), "depth resolve vertex shader");
        check(D3DCompile(shader, sizeof(shader) - 1, nullptr, nullptr, nullptr, mask ? "stencil" : "depth", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &ps, &error), "depth resolve pixel shader");
        D3D12_GRAPHICS_PIPELINE_STATE_DESC state{};
        state.pRootSignature = depth_resolve_root_.Get();
        state.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        state.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        state.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        state.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        state.DepthStencilState.DepthEnable = !mask;
        state.DepthStencilState.DepthWriteMask = mask ? D3D12_DEPTH_WRITE_MASK_ZERO : D3D12_DEPTH_WRITE_MASK_ALL;
        state.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        state.DepthStencilState.StencilEnable = mask != 0;
        state.DepthStencilState.StencilWriteMask = UINT8(mask);
        state.DepthStencilState.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_REPLACE, D3D12_COMPARISON_FUNC_ALWAYS};
        state.DepthStencilState.BackFace = state.DepthStencilState.FrontFace;
        state.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        state.SampleMask = UINT_MAX;
        state.SampleDesc.Count = 1;
        state.DSVFormat = format;
        check(device_->CreateGraphicsPipelineState(&state, IID_PPV_ARGS(&pipeline)), "Create depth resolve pipeline");
        return pipeline.Get();
    };
    Ptr<ID3D12DescriptorHeap> sources, targets;
    D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    check(device_->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&sources)), "depth resolve views");
    heap = {D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    check(device_->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&targets)), "depth resolve target");
    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY;
    srv.Texture2DMSArray = {source.first_slice, 1};
    srv.Format = planar ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS : from.Format == DXGI_FORMAT_R16_TYPELESS ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R32_FLOAT;
    auto view = sources->GetCPUDescriptorHandleForHeapStart();
    device_->CreateShaderResourceView(source.resource.Get(), &srv, view);
    view.ptr += descriptor_step_[0];
    srv.Format = DXGI_FORMAT_X32_TYPELESS_G8X24_UINT;
    device_->CreateShaderResourceView(planar ? source.resource.Get() : nullptr, &srv, view);
    D3D12_DEPTH_STENCIL_VIEW_DESC dsv{};
    dsv.Format = format;
    dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2DARRAY;
    dsv.Texture2DArray = {level, slice, 1};
    const auto target = targets->GetCPUDescriptorHandleForHeapStart();
    device_->CreateDepthStencilView(destination.resource.Get(), &dsv, target);
    activate(list, source.resource.Get(), source.shared->activate);
    activate(list, destination.resource.Get(), destination.shared->activate);
    ResourceStates states;
    states.use(source.resource.Get(), {0, 1, source.first_slice, 1}, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    states.use(destination.resource.Get(), {level, 1, slice, 1}, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    states.flush(list);
    pages.bound[0] = pages.bound[1] = nullptr; // this call binds a heap of its own
    list->SetDescriptorHeaps(1, sources.GetAddressOf());
    list->SetGraphicsRootSignature(depth_resolve_root_.Get());
    list->SetGraphicsRootDescriptorTable(0, sources->GetGPUDescriptorHandleForHeapStart());
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    const D3D12_RECT area{0, 0, LONG(from.Width), LONG(from.Height)};
    const D3D12_VIEWPORT viewport{0, 0, float(area.right), float(area.bottom), 0, 1};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &area);
    list->OMSetRenderTargets(0, nullptr, FALSE, &target);
    list->OMSetStencilRef(0xff);
    if (stencil) list->ClearDepthStencilView(target, D3D12_CLEAR_FLAG_STENCIL, 0, 0, 0, nullptr);
    for (unsigned bit = stencil ? 1 : 0;; bit <<= 1) {
        const UINT constants[]{from.SampleDesc.Count, c.from[0], c.from[1], bit};
        list->SetPipelineState(pipeline_for(bit));
        list->SetGraphicsRoot32BitConstants(1, 4, constants, 0);
        list->DrawInstanced(3, 1, 0, 0);
        if (!bit || bit == 0x80) break;
    }
    states.finish(list);
    pages.compute.push_back(std::move(sources));
}

void MetalGraphics::generate_mipmaps(ID3D12GraphicsCommandList* list, DescriptorTables& pages, std::vector<Ptr<ID3D12Resource>>& temporaries, uint64_t id) {
    static constexpr char shader[] = R"(
        struct Vertex { float4 pos : SV_Position; float2 uv : TEXCOORD; };
        Vertex vertex(uint id : SV_VertexID) {
            Vertex v;
            v.uv = float2((id << 1) & 2, id & 2);
            v.pos = float4(v.uv * float2(2,-2) + float2(-1,1), 0, 1);
            return v;
        }
        SamplerState filtering : register(s0);
        #ifdef IPA_MIP_ARRAY
        Texture2DArray<float4> source : register(t0);
        float4 pixel(Vertex v) : SV_Target { return source.SampleLevel(filtering, float3(v.uv, 0), 0); }
        #else
        Texture2D<float4> source : register(t0);
        float4 pixel(Vertex v) : SV_Target { return source.SampleLevel(filtering, v.uv, 0); }
        #endif
    )";
    auto& t = live(textures_, "texture", id);
    const auto desc = t.resource->GetDesc();
    const UINT levels = t.descriptor.levels, slices = slices_of(t.descriptor);
    if (levels < 2) return;
    // MTLBlitCommandEncoder.h asks for a color-renderable format, which no block format is: the levels stay as they are.
    if (recompressed(t.descriptor.format, desc.Format)) return;
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D)
        return generate_volume_mipmaps(list,pages,temporaries,t);
    const auto format = texture_format(t.descriptor.format);
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{format};
    check(device_->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)), "D3D12 format support");
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count != 1 || !(support.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) ||
        !(support.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE))
        throw std::invalid_argument("MTLBlitCommandEncoder generateMipmapsForTexture pixel format " + std::to_string(t.descriptor.format) +
            " type " + std::to_string(t.descriptor.type));
    if (!mipmap_root_) {
        D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
        D3D12_ROOT_PARAMETER table{};
        table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        table.DescriptorTable = {1, &range};
        table.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MaxAnisotropy = 1;
        sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC root{1, &table, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        Ptr<ID3DBlob> blob;
        check(D3D12SerializeRootSignature(&root, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr), "Serialize mipmap root");
        check(device_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&mipmap_root_)), "Create mipmap root");
    }
    // Reading and writing use distinct mips of one slice. Small physical
    // arrays get one descriptor row per selected slice; keeping the physical
    // cap also bounds legacy state tracking for a one-slice view.
    static const bool force_scratch = std::getenv("IPA_METAL_MIP_FORCE_SCRATCH") != nullptr;
    const bool round_xr = xr_typed_ && metal_xr(t.descriptor.format);
    const bool ordinary = (!round_xr || (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)) &&
        !force_scratch && !t.plane && !t.placement && !t.shared->address && !t.shared->linear_buffer &&
        (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) && !(desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE) &&
        (desc.Format == format || desc.Format == format_family(format));
    const auto base_width = std::max<UINT64>(1, desc.Width >> t.first_level);
    const auto base_height = std::max(1u, desc.Height >> t.first_level);
    // Host array tests found a consistent CPU win above this per-slice base
    // area, not at the same aggregate area split across smaller slices.
    // Let the owned benchmark exercise small arrays without relaxing safety.
    static const bool try_small_arrays = std::getenv("IPA_METAL_MIP_TRY_SMALL_ARRAYS") != nullptr;
    constexpr UINT64 worthwhile_texels = 512u * 1024u;
    const bool worthwhile_array = try_small_arrays || base_width * base_height >= worthwhile_texels;
    const bool direct_single = ordinary && desc.DepthOrArraySize == 1 && t.descriptor.type == 2 && !t.first_slice;
    const bool direct_array = ordinary && worthwhile_array && desc.DepthOrArraySize > 1 && desc.DepthOrArraySize <= 8 &&
        (t.descriptor.type == 2 || t.descriptor.type == 3) && t.first_slice < desc.DepthOrArraySize &&
        slices && slices <= desc.DepthOrArraySize - t.first_slice && slices * levels <= 128;
    const bool direct = direct_single || direct_array;
    auto& pipeline = mipmap_pipelines_[{format, direct_array}];
    if (!pipeline) {
        Ptr<ID3DBlob> vs, ps, error;
        check(D3DCompile(shader, sizeof(shader) - 1, nullptr, nullptr, nullptr, "vertex", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vs, &error), "mipmap vertex shader");
        const D3D_SHADER_MACRO macros[]{{"IPA_MIP_ARRAY", "1"}, {nullptr, nullptr}};
        check(D3DCompile(shader, sizeof(shader) - 1, nullptr, direct_array ? macros : nullptr, nullptr, "pixel", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &ps, &error), "mipmap pixel shader");
        D3D12_GRAPHICS_PIPELINE_STATE_DESC state{};
        state.pRootSignature = mipmap_root_.Get();
        state.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        state.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        state.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        state.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        state.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        state.RasterizerState.DepthClipEnable = TRUE;
        state.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        state.SampleMask = UINT_MAX;
        state.SampleDesc.Count = state.NumRenderTargets = 1;
        state.RTVFormats[0] = format;
        check(device_->CreateGraphicsPipelineState(&state, IID_PPV_ARGS(&pipeline)), "Create mipmap pipeline");
    }
    auto chain = desc;
    chain.Width = base_width;
    chain.Height = base_height;
    chain.DepthOrArraySize = 1;
    chain.MipLevels = UINT16(levels);
    chain.Format = format;
    chain.Alignment = 0;
    chain.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    if (round_xr) chain.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    Ptr<ID3D12Resource> work;
    if (!direct) {
        std::shared_ptr<Placement> none;
        work = allocate_resource(chain, 0, none);
        if (!work) throw std::runtime_error("mipmap storage");
    }
    auto* filtered = direct ? t.resource.Get() : work.Get();
    const UINT filter_base = direct ? t.first_level : 0;
    static const bool trace = std::getenv("IPA_TRACE_METAL_MIP") != nullptr;
    if (trace)
        std::fprintf(stderr, "[metal-mip] path=%s base=%u slice=%u levels=%u count=%u copies=%u\n",
                     direct_array ? "direct-array" : direct_single ? "direct" : "scratch", t.first_level, t.first_slice, levels, slices,
                     direct ? 0u : levels * slices);
    Ptr<ID3D12DescriptorHeap> sources, targets;
    const UINT rows = direct_array ? slices : 1;
    D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, rows * levels, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    check(device_->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&sources)), "mipmap views");
    heap = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, rows * levels, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    check(device_->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&targets)), "mipmap targets");
    const UINT target_step = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    for (UINT row = 0; row < rows; ++row)
        for (UINT level = 0; level < levels; ++level) {
            auto source = sources->GetCPUDescriptorHandleForHeapStart(), target = targets->GetCPUDescriptorHandleForHeapStart();
            const size_t slot = size_t(row) * levels + level;
            source.ptr += slot * descriptor_step_[0];
            target.ptr += slot * target_step;
            D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
            srv.Format = format;
            srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            D3D12_RENDER_TARGET_VIEW_DESC rtv{};
            rtv.Format = format;
            if (direct_array) {
                // From this SRV/RTV's point of view its only slice is zero.
                srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
                srv.Texture2DArray = {filter_base + level, 1, t.first_slice + row, 1, 0, 0};
                rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
                rtv.Texture2DArray = {filter_base + level, t.first_slice + row, 1, 0};
            } else {
                srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                srv.Texture2D = {filter_base + level, 1, 0, 0};
                rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
                rtv.Texture2D = {filter_base + level, 0};
            }
            device_->CreateShaderResourceView(filtered, &srv, source);
            device_->CreateRenderTargetView(filtered, &rtv, target);
        }
    activate(list, t.resource.Get(), t.shared->activate);
    pages.bound[0] = pages.bound[1] = nullptr; // this call binds a heap of its own
    list->SetDescriptorHeaps(1, sources.GetAddressOf());
    list->SetPipelineState(pipeline.Get());
    list->SetGraphicsRootSignature(mipmap_root_.Get());
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ResourceStates states;
    D3D12_TEXTURE_COPY_LOCATION texture{t.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX},
        part{work.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    for (UINT slice = 0; slice < slices; ++slice) {
        const UINT first = t.first_level + (t.first_slice + slice) * desc.MipLevels;
        if (!direct) {
            states.use(t.resource.Get(), {t.first_level, 1, t.first_slice + slice, 1}, D3D12_RESOURCE_STATE_COPY_SOURCE);
            states.use(work.Get(), {0, 1, 0, 1}, D3D12_RESOURCE_STATE_COPY_DEST);
            states.flush(list);
            texture.SubresourceIndex = first;
            part.SubresourceIndex = 0;
            list->CopyTextureRegion(&part, 0, 0, 0, &texture, nullptr);
        }
        const UINT filter_slice = direct_array ? t.first_slice + slice : 0;
        const UINT row_base = direct_array ? slice * levels : 0;
        for (UINT level = 1; level < levels; ++level) {
            states.use(filtered, {filter_base + level - 1, 1, filter_slice, 1}, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            states.use(filtered, {filter_base + level, 1, filter_slice, 1}, D3D12_RESOURCE_STATE_RENDER_TARGET);
            states.flush(list);
            auto target = targets->GetCPUDescriptorHandleForHeapStart();
            target.ptr += size_t(row_base + level) * target_step;
            auto source = sources->GetGPUDescriptorHandleForHeapStart();
            source.ptr += uint64_t(row_base + level - 1) * descriptor_step_[0];
            list->SetGraphicsRootDescriptorTable(0, source);
            list->OMSetRenderTargets(1, &target, FALSE, nullptr);
            const D3D12_RECT area{0, 0, LONG(std::max<UINT64>(1, chain.Width >> level)), LONG(std::max(1u, chain.Height >> level))};
            const D3D12_VIEWPORT viewport{0, 0, float(area.right), float(area.bottom), 0, 1};
            list->RSSetViewports(1, &viewport);
            list->RSSetScissorRects(1, &area);
            list->DrawInstanced(3, 1, 0, 0);
            // The following level samples this one, even on the scratch path.
            if (round_xr) {
                const XRWrite w{filtered, t.descriptor.format, filter_base + level, filter_slice, 1};
                finish_xr(list, pages, states, {&w, 1});
                list->SetDescriptorHeaps(1, sources.GetAddressOf());
                list->SetPipelineState(pipeline.Get());
            }
        }
        if (!direct) {
            states.use(work.Get(), {1, levels - 1, 0, 1}, D3D12_RESOURCE_STATE_COPY_SOURCE);
            states.use(t.resource.Get(), {t.first_level + 1, levels - 1, t.first_slice + slice, 1}, D3D12_RESOURCE_STATE_COPY_DEST);
            states.flush(list);
        }
        for (UINT level = 1; level < levels; ++level) {
            if (!direct) {
                texture.SubresourceIndex = first + level;
                part.SubresourceIndex = level;
                list->CopyTextureRegion(&texture, 0, 0, 0, &part, nullptr);
            }
            t.shared->compressed_mips.erase(first + level);
        }
    }
    states.finish(list);
    pages.compute.push_back(std::move(sources));
    if (work) temporaries.push_back(std::move(work));
}
} // namespace ipa
