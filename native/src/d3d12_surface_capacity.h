#pragma once
#include <d3d12.h>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <stdexcept>

namespace ipa::surface_capacity {
struct Extent { UINT width,height; };
struct Choice { Extent allocation; bool retained; };
inline constexpr std::uint64_t extra_budget=8*1024*1024;

inline bool valid(Extent e) noexcept {
    return e.width && e.height && e.width<=D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION &&
           e.height<=D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION;
}
inline std::uint64_t linear_bytes_unchecked(Extent e,std::size_t stride) noexcept {
    const auto row=std::uint64_t(e.width)*stride;
    constexpr auto align=std::uint64_t(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT);
    const auto pitch=(row+align-1)/align*align;
    return pitch*(e.height-1)+row;
}
inline std::uint64_t estimate_unchecked(Extent e,std::size_t stride,std::size_t buffers) noexcept {
    // Active bytes for opaque swap-chain targets; explicit pitched footprint
    // for the optional full upload and full readback. Not a driver allocation.
    return std::uint64_t(e.width)*e.height*stride*buffers+2*linear_bytes_unchecked(e,stride);
}

inline Choice for_growth(Extent before,Extent wanted,std::size_t stride,std::size_t buffers) {
    if (!valid(before) || !valid(wanted) || !buffers || buffers>16 ||
        (wanted.width<=before.width && wanted.height<=before.height))
        throw std::invalid_argument("invalid surface growth capacity");
    if (stride!=4 && stride!=8) return {wanted,false};
    const Extent retained{(std::max)(before.width,wanted.width),(std::max)(before.height,wanted.height)};
    const auto area=std::uint64_t(wanted.width)*wanted.height;
    const auto extra=std::uint64_t(retained.width)*retained.height-area;
    if (!extra || extra>area/4 || extra*stride*(buffers+2)>extra_budget)
        return {wanted,false}; // Do not weaken either pre-existing budget.
    const auto addition=estimate_unchecked(retained,stride,buffers)-estimate_unchecked(wanted,stride,buffers);
    if (addition>extra_budget) return {wanted,false};
    return {retained,true};
}
} // namespace ipa::surface_capacity
