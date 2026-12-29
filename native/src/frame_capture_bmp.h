#pragma once

#include "frame_capture_pixels.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <utility>

namespace ipa {

struct CaptureBmp32Header {
    static constexpr std::size_t byte_count=54;
    std::array<std::uint8_t,byte_count> bytes{};
    std::uint32_t image_bytes=0;
};

inline CaptureBmp32Header capture_bmp32_header(std::uint64_t width,std::uint64_t height) {
    constexpr auto signed_limit=(std::numeric_limits<std::int32_t>::max)();
    constexpr std::uint64_t max_pixels=
        ((std::numeric_limits<std::uint32_t>::max)()-CaptureBmp32Header::byte_count)/4u;
    if (!width || !height || width>std::uint64_t(signed_limit) ||
        height>std::uint64_t(signed_limit) || width>max_pixels/height)
        throw std::invalid_argument("swap-chain capture size cannot be represented as a 32-bit BMP");

    CaptureBmp32Header result;
    result.image_bytes=static_cast<std::uint32_t>(width*height*4u);
    // BITMAPFILEHEADER (14 bytes), followed by BITMAPINFOHEADER (40 bytes).
    // Encode explicitly to avoid relying on structure packing or host byte order.
    const auto put=[&](std::size_t at,std::uint32_t value,unsigned count=4) {
        for (unsigned i=0;i<count;++i) result.bytes[at+i]=std::uint8_t(value>>(8*i));
    };
    result.bytes[0]=0x42;
    result.bytes[1]=0x4d;
    put(2,result.image_bytes+std::uint32_t(CaptureBmp32Header::byte_count));
    put(10,std::uint32_t(CaptureBmp32Header::byte_count));
    put(14,40);
    put(18,static_cast<std::uint32_t>(width));
    put(22,std::uint32_t{0}-static_cast<std::uint32_t>(height)); // Top-down DIB.
    put(26,1,2);
    put(28,32,2);
    put(34,result.image_bytes);
    return result;
}

namespace capture_bmp_detail {
struct CheckedPixels {
    CaptureBmp32Header header;
    std::size_t raw_stride;
};

inline CheckedPixels check_pixels(const D3D12_RESOURCE_DESC& desc, std::size_t byte_count) {
    return {capture_bmp32_header(desc.Width,desc.Height),
            capture_preview_detail::checked_packed_stride(desc,byte_count)};
}

inline void pack_bgrx(D3D12_RESOURCE_DESC desc, std::vector<std::uint8_t>& pixels, const CheckedPixels& plan) {
    capture_preview_detail::standardize_validated(desc,pixels,plan.raw_stride);
    if (pixels.size()!=plan.header.image_bytes)
        throw std::runtime_error("invalid standardized capture BMP size");
    if (capture_is_rgba8(desc.Format))
        for (std::size_t i=0;i<pixels.size();i+=4) std::swap(pixels[i],pixels[i+2]);
}
} // namespace capture_bmp_detail

// One-shot export of a packed readback. On return the caller's vector is
// tightly packed B,G,R,high-byte and the original row order is unchanged.
// BI_RGB does not promise that a consumer will treat the high byte as alpha.
inline CaptureBmp32Header prepare_capture_bmp32(D3D12_RESOURCE_DESC desc,std::vector<std::uint8_t>& pixels) {
    const auto plan=capture_bmp_detail::check_pixels(desc,pixels.size());
    capture_bmp_detail::pack_bgrx(desc,pixels,plan);
    return plan.header;
}

} // namespace ipa
