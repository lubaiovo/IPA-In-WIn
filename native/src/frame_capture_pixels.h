#pragma once

#include <d3d12.h>
#if !defined(IPA_CAPTURE_FORCE_SCALAR_RGB10) && !defined(_M_ARM64EC) && \
    (defined(_M_X64) || (defined(__x86_64__) && defined(__SSE2__)))
#include <emmintrin.h>
#define IPA_CAPTURE_PREVIEW_RGB10_SSE2 1
#endif
#include "frame_capture_preview_lut.h"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <vector>

namespace ipa {
inline bool capture_is_rgba8(DXGI_FORMAT format) {
    return format == DXGI_FORMAT_R8G8B8A8_UNORM || format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
}

inline bool capture_is_bgra8(DXGI_FORMAT format) {
    return format == DXGI_FORMAT_B8G8R8A8_UNORM || format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
}

inline size_t capture_stride_or_zero(DXGI_FORMAT format) {
    if (capture_is_rgba8(format) || capture_is_bgra8(format) || format == DXGI_FORMAT_R10G10B10A2_UNORM) return 4;
    if (format == DXGI_FORMAT_R16G16B16A16_FLOAT) return 8;
    return 0;
}

inline size_t capture_pixel_stride(DXGI_FORMAT format) {
    if (const auto stride = capture_stride_or_zero(format)) return stride;
    throw std::invalid_argument("unsupported swap-chain capture format");
}

inline uint16_t capture_read_half(const uint8_t* data) {
    return uint16_t(uint16_t(data[0]) | (uint16_t(data[1]) << 8));
}

inline uint32_t capture_read_uint32(const uint8_t* data) {
    return uint32_t(data[0]) | (uint32_t(data[1]) << 8) | (uint32_t(data[2]) << 16) | (uint32_t(data[3]) << 24);
}

inline uint8_t capture_half_to_preview(uint16_t bits, bool rgb) {
    static_assert(capture_preview_detail::rgb.data[0]==0 && capture_preview_detail::alpha.data[0]==0);
    const uint32_t code=bits;
    // Out-of-table raw encodings always index zero; positive [1,+Inf] saturates.
    const uint32_t index=code & (0u-uint32_t(code<0x3c00u));
    const uint32_t saturation=0u-uint32_t(code-0x3c00u<=0x4000u);
    const auto* table=rgb ? capture_preview_detail::rgb.data : capture_preview_detail::alpha.data;
    return uint8_t(table[index] | saturation);
}

namespace capture_preview_detail {
inline constexpr auto rgb10_bytes=[] {
    std::array<uint8_t,1024> result{};
    for (unsigned code=0;code<1024;++code) result[code]=uint8_t((code*255+511)/1023);
    return result;
}();
static_assert(rgb10_bytes.size()==1024 && rgb10_bytes[2]==0 && rgb10_bytes[3]==1 &&
              rgb10_bytes[511]==127 && rgb10_bytes[512]==128 &&
              rgb10_bytes[1020]==254 && rgb10_bytes[1021]==255);
#if defined(IPA_CAPTURE_PREVIEW_RGB10_SSE2)
inline constexpr bool rgb10_sse2_enabled=true;
inline __m128i rgb10_quantize4(__m128i code) {
    // For n=255*k+511, 0<=k<=1023, this equals floor(n/1023).
    const auto n=_mm_add_epi32(_mm_sub_epi32(_mm_slli_epi32(code,8),code),_mm_set1_epi32(511));
    return _mm_srli_epi32(_mm_add_epi32(_mm_add_epi32(n,_mm_srli_epi32(n,10)),_mm_set1_epi32(1)),10);
}
inline size_t rgb10_convert_groups(uint8_t* bytes,size_t count) {
    const auto mask=_mm_set1_epi32(1023);
    size_t i=0;
    for (;count-i>=4;i+=4) {
        auto* packed=bytes+i*4;
        const auto v=_mm_loadu_si128(reinterpret_cast<const __m128i*>(packed));
        const auto r=rgb10_quantize4(_mm_and_si128(v,mask));
        const auto g=rgb10_quantize4(_mm_and_si128(_mm_srli_epi32(v,10),mask));
        const auto b=rgb10_quantize4(_mm_and_si128(_mm_srli_epi32(v,20),mask));
        const auto a2=_mm_srli_epi32(v,30);
        const auto a4=_mm_or_si128(a2,_mm_slli_epi32(a2,2));
        const auto a8=_mm_or_si128(a4,_mm_slli_epi32(a4,4));
        const auto out=_mm_or_si128(_mm_or_si128(r,_mm_slli_epi32(g,8)),
                                  _mm_or_si128(_mm_slli_epi32(b,16),_mm_slli_epi32(a8,24)));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(packed),out);
    }
    return i;
}
#else
inline constexpr bool rgb10_sse2_enabled=false;
inline size_t rgb10_convert_groups(uint8_t*,size_t) noexcept { return 0; }
#endif

inline size_t checked_packed_stride(const D3D12_RESOURCE_DESC& desc, size_t byte_count) {
    const auto stride = capture_pixel_stride(desc.Format);
    if (!desc.Width || !desc.Height || desc.Width > (std::numeric_limits<size_t>::max)() / stride / desc.Height ||
        byte_count != size_t(desc.Width) * desc.Height * stride)
        throw std::invalid_argument("invalid packed swap-chain readback size");
    return stride;
}

// The owning caller has already validated the raw format and byte count.
inline void standardize_validated(D3D12_RESOURCE_DESC& desc, std::vector<uint8_t>& pixels, size_t stride) {
    if (capture_is_rgba8(desc.Format) || capture_is_bgra8(desc.Format)) return;
    const size_t count = pixels.size() / stride;
    const size_t first=desc.Format==DXGI_FORMAT_R10G10B10A2_UNORM
        ? capture_preview_detail::rgb10_convert_groups(pixels.data(),count) : 0;
    for (size_t i = first; i < count; ++i) {
        const auto* source = pixels.data() + i * stride;
        auto* rgba = pixels.data() + i * 4;
        if (desc.Format == DXGI_FORMAT_R10G10B10A2_UNORM) {
            const uint32_t value = capture_read_uint32(source);
            for (unsigned c = 0; c < 3; ++c)
                rgba[c] = capture_preview_detail::rgb10_bytes[(value >> (c * 10)) & 1023];
            rgba[3] = uint8_t((value >> 30) * 85);
        } else {
            // The packed destination is no larger than the source, so
            // forward conversion cannot overwrite any still-needed inputs.
            for (unsigned c = 0; c < 4; ++c) {
                rgba[c] = capture_half_to_preview(capture_read_half(source + c * 2), c < 3);
            }
        }
    }
    pixels.resize(count * 4);
    desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
}
} // namespace capture_preview_detail

// Preview the current default DXGI color space. RGB10 is already sRGB code
// values; the float swap chain is linear scRGB. There is no HDR tone mapping.
inline void standardize_capture_preview(D3D12_RESOURCE_DESC& desc, std::vector<uint8_t>& pixels) {
    const auto stride = capture_preview_detail::checked_packed_stride(desc, pixels.size());
    capture_preview_detail::standardize_validated(desc, pixels, stride);
}
} // namespace ipa
#if defined(IPA_CAPTURE_PREVIEW_RGB10_SSE2)
#undef IPA_CAPTURE_PREVIEW_RGB10_SSE2
#endif
