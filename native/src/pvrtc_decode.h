#pragma once

#include "PVRTDecompress.h"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>

namespace ipa {
struct PvrtcMipLayout {
    std::size_t compressed_bytes;
    std::size_t rgba_bytes;
    bool two_bpp;
    bool force_opaque;
};

// This is the host's 2D mip contract, not a parser for external containers.
inline PvrtcMipLayout pvrtc_mip_layout(std::uint32_t format,unsigned w,unsigned h) {
    constexpr unsigned max_2d=16'384; // D3D12 texture-2D resource dimension limit.
    if (format<160 || format>167 || !std::has_single_bit(w) || !std::has_single_bit(h) ||
        w>max_2d || h>max_2d)
        throw std::invalid_argument("PVRTC format or mip dimensions");
    const bool two_bpp=(format&2u)==0;
    const auto pw=std::size_t(std::max(w,two_bpp?16u:8u));
    const auto ph=std::size_t(std::max(h,8u));
    return {pw*ph/(two_bpp?4u:2u),std::size_t(w)*h*4,two_bpp,format<164};
}

inline void decode_pvrtc_mip(std::uint32_t format,unsigned w,unsigned h,
                             std::span<const std::uint8_t> compressed,std::span<std::uint8_t> rgba) {
    const auto plan=pvrtc_mip_layout(format,w,h);
    // PowerVR reads the stream as 32-bit words. The host transfer uses a
    // fresh packed buffer, not a potentially unaligned view into guest data.
    if (compressed.size()!=plan.compressed_bytes || rgba.size()!=plan.rgba_bytes ||
        reinterpret_cast<std::uintptr_t>(compressed.data())%alignof(std::uint32_t)!=0)
        throw std::invalid_argument("PVRTC packed mip buffer shape/alignment");
    if (pvr::PVRTDecompressPVRTC(compressed.data(),plan.two_bpp,w,h,rgba.data())!=plan.compressed_bytes)
        throw std::runtime_error("PVRTC decoder byte count");
    if (plan.force_opaque)
        for (std::size_t i=3;i<rgba.size();i+=4) rgba[i]=255;
}
} // namespace ipa
