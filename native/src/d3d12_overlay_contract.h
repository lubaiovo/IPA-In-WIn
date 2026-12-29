#pragma once
#include <d3d12.h>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <span>
#include <limits>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace ipa::overlay_contract {
struct BackdropConstants {
    float texel[2],size[2],axis[2],saturation,reduction,taps[4][4],curve[4],curve_amount,brightness;
    float padding[2],crop[4],color_matrix[12];
    std::uint32_t color_matrix_mode;
};
static_assert(std::is_standard_layout_v<BackdropConstants> && std::is_trivially_copyable_v<BackdropConstants>);
static_assert(sizeof(float)==4 && sizeof(BackdropConstants)==196 && alignof(BackdropConstants)==4);
static_assert(offsetof(BackdropConstants,texel)==0 && offsetof(BackdropConstants,size)==8 &&
              offsetof(BackdropConstants,axis)==16 && offsetof(BackdropConstants,saturation)==24 &&
              offsetof(BackdropConstants,reduction)==28 && offsetof(BackdropConstants,taps)==32 &&
              offsetof(BackdropConstants,curve)==96 && offsetof(BackdropConstants,curve_amount)==112 &&
              offsetof(BackdropConstants,brightness)==116 && offsetof(BackdropConstants,padding)==120 &&
              offsetof(BackdropConstants,crop)==128 && offsetof(BackdropConstants,color_matrix)==144 &&
              offsetof(BackdropConstants,color_matrix_mode)==192);
inline constexpr std::size_t max_overlay_planes=128;
inline constexpr UINT max_bitmap_dimension=D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION;

inline void preflight_rgba_bitmap(UINT width,UINT height,std::size_t bytes) {
    // Empty RGBA is the existing GPU-only/empty plane representation. Its
    // geometry is not a CPU bitmap allocation and is checked separately.
    if (!bytes) return;
    if (!width || !height || width>max_bitmap_dimension || height>max_bitmap_dimension)
        throw std::invalid_argument("UIKit overlay bitmap size");
    // With the known Texture2D bound this product is exact even in size_t32.
    constexpr auto max_bytes=std::uint64_t(max_bitmap_dimension)*max_bitmap_dimension*4;
    static_assert(max_bytes<=(std::numeric_limits<std::size_t>::max)());
    const auto expected=std::size_t(width)*height*4;
    if (bytes!=expected) throw std::invalid_argument("UIKit overlay bitmap size");
}

template<class Overlay>
std::span<const Overlay> preflight_overlay_planes(const Overlay& overlay) {
    const auto planes=overlay.layers.empty()
        ? std::span<const Overlay>(&overlay,1)
        : std::span<const Overlay>(overlay.layers.data(),overlay.layers.size());
    if (planes.size()>max_overlay_planes) throw std::invalid_argument("too many UIKit overlay planes");
    for (const auto& layer:planes) preflight_rgba_bitmap(layer.width,layer.height,layer.rgba.size());
    return planes;
}
template<class Overlay>
std::span<const Overlay> preflight_overlay_planes(const Overlay&&)=delete;

// Non-owning result of all selected overlay input checks for a presentation.
// Use synchronously while the original root/layers remain alive and unchanged.
// An empty result preserves the old base-only selection, without requiring a revision.
template<class Overlay>
class PresentOverlayPlanes {
    std::span<const Overlay> planes_;
    explicit PresentOverlayPlanes(std::span<const Overlay> planes) noexcept : planes_(planes) {}
public:
    static PresentOverlayPlanes check(const Overlay* overlay) {
        if (!overlay || (!overlay->texture && overlay->rgba.empty() && overlay->layers.empty()))
            return PresentOverlayPlanes(std::span<const Overlay>{});
        if (!overlay->revision) throw std::invalid_argument("invalid UIKit overlay");
        const auto planes=preflight_overlay_planes(*overlay);
        for (const auto& layer:planes) {
            // Backdrop branches before masked in blend_overlay.
            if (layer.masked && !layer.backdrop && (!layer.texture || layer.rgba.empty()))
                throw std::invalid_argument("masked UIKit overlay plane");
        }
        return PresentOverlayPlanes(planes);
    }
    bool empty() const noexcept { return planes_.empty(); }
    std::span<const Overlay> planes() const noexcept { return planes_; }
};

inline constexpr unsigned texture_table_srvs=3;
inline constexpr unsigned table_slot=0, constants_slot=1;
inline constexpr unsigned root_words=sizeof(BackdropConstants)/sizeof(std::uint32_t);
inline constexpr unsigned crop_offset_words=offsetof(BackdropConstants,crop)/sizeof(std::uint32_t);
inline constexpr unsigned crop_words=sizeof(BackdropConstants::crop)/sizeof(std::uint32_t);
static_assert(root_words==49 && crop_offset_words==32 && crop_words==4);

// The old heap/capacity/descriptor identities remain coherent if allocation
// fails or the slot vector cannot grow. Existing-capacity sizes reuse their tables.
template<class Heap,class Slots,class Create>
bool ensure_descriptor_heap(std::size_t count,UINT views_per_plane,Heap& heap,
                            std::size_t& capacity,Slots& slots,Create&& create) {
    static_assert(std::is_nothrow_move_assignable_v<Heap>);
    static_assert(std::is_nothrow_move_constructible_v<typename Slots::value_type>);
    if (!count || count>max_overlay_planes || !views_per_plane ||
        count>(std::numeric_limits<UINT>::max)()/views_per_plane)
        throw std::invalid_argument("invalid overlay descriptor heap extent");
    const auto needed=static_cast<UINT>(count*views_per_plane);
    if (heap && capacity>=needed) {
        slots.resize(count);
        return false;
    }
    auto next=std::forward<Create>(create)(needed);
    if (!next) throw std::runtime_error("Create UIKit overlay SRV heap returned no heap");
    slots.resize(count);
    heap=std::move(next);
    capacity=needed;
    for (auto& slot : slots) slot.ordinary_views={};
    return true;
}

// Tier 1 requires even unused slots of the bound range to be populated.
// Populate the actual prefix and invalidate stale tails with typed null SRVs.
template<class Resource,class Writer>
void populate_texture_table(D3D12_CPU_DESCRIPTOR_HANDLE first,UINT stride,
                            std::initializer_list<Resource*> prefix,Writer&& write) {
    constexpr auto last=texture_table_srvs-1;
    constexpr auto max_handle=(std::numeric_limits<SIZE_T>::max)();
    if (!first.ptr || !stride || !prefix.size() || prefix.size()>texture_table_srvs ||
        SIZE_T(stride)>(max_handle-first.ptr)/last)
        throw std::invalid_argument("invalid overlay SRV table shape");
    for (auto* resource:prefix)
        if (!resource) throw std::invalid_argument("null live overlay SRV resource");

    D3D12_SHADER_RESOURCE_VIEW_DESC nil{};
    nil.Format=DXGI_FORMAT_R8G8B8A8_UNORM;
    nil.ViewDimension=D3D12_SRV_DIMENSION_TEXTURE2D;
    nil.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    nil.Texture2D={0,1,0,0.f};
    unsigned index=0;
    for (auto* resource:prefix)
        write(resource,nullptr,D3D12_CPU_DESCRIPTOR_HANDLE{first.ptr+SIZE_T(stride)*index++});
    for (;index<texture_table_srvs;++index)
        write(static_cast<Resource*>(nullptr),&nil,D3D12_CPU_DESCRIPTOR_HANDLE{first.ptr+SIZE_T(stride)*index});
}

// Pointers in the view refer to this owner. Keep it alive through serialization.
class RootLayout {
    D3D12_DESCRIPTOR_RANGE range_{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,texture_table_srvs,0,0,0};
    D3D12_ROOT_PARAMETER params_[2]{};
    D3D12_STATIC_SAMPLER_DESC sampler_{};
public:
    RootLayout() noexcept {
        auto& table=params_[table_slot];
        table.ParameterType=D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        table.DescriptorTable={1,&range_};
        table.ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
        auto& constants=params_[constants_slot];
        constants.ParameterType=D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        constants.Constants={0,0,root_words};
        constants.ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;

        sampler_.Filter=D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        sampler_.AddressU=sampler_.AddressV=sampler_.AddressW=D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler_.MaxAnisotropy=1;
        sampler_.ComparisonFunc=D3D12_COMPARISON_FUNC_ALWAYS;
        sampler_.ShaderVisibility=D3D12_SHADER_VISIBILITY_PIXEL;
    }
    RootLayout(const RootLayout&)=delete;
    RootLayout& operator=(const RootLayout&)=delete;
    D3D12_ROOT_SIGNATURE_DESC description() const noexcept {
        return {2,params_,1,&sampler_,D3D12_ROOT_SIGNATURE_FLAG_NONE};
    }
};
} // namespace ipa::overlay_contract
