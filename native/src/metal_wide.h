#pragma once
#include <cstdint>

namespace ipa {
// MTLPixelFormat.h and CVPixelBuffer.h. Keep logical RGBA on the GPU.
// DXGI's R10G10B10A2 has the opposite channel order to 'l10r'.
inline constexpr uint32_t metal_bgr10a2 = 94;
// 21D61 QuartzCore four_cc_to_mtl_format('b3a8') -> 550, also used
// for a memoryless attachment. CoreVideo describes the two planes as
// 'w30r' and Unorm8 alpha, each with an independent IOSurface pitch.
inline constexpr uint32_t metal_xr_alpha_two_plane = 550;
inline constexpr uint32_t metal_xr_alpha_two_plane_srgb = 551;
inline constexpr uint32_t metal_bgra10_xr = 552;
inline constexpr uint32_t metal_bgra10_xr_srgb = 553;
inline constexpr uint32_t metal_bgr10_xr = 554;
inline constexpr uint32_t metal_bgr10_xr_srgb = 555;
constexpr bool metal_xr(uint32_t f) { return f >= metal_xr_alpha_two_plane && f <= metal_bgr10_xr_srgb; }
constexpr bool metal_xr_dual(uint32_t f) { return f == metal_xr_alpha_two_plane || f == metal_xr_alpha_two_plane_srgb; }
constexpr bool metal_xr_64(uint32_t f) { return f == metal_bgra10_xr || f == metal_bgra10_xr_srgb; }
constexpr bool metal_xr_srgb(uint32_t f) { return metal_xr(f) && (f & 1); }
constexpr bool metal_wide_conversion(uint32_t f) { return metal_xr(f) || f == metal_bgr10a2; }
// A shared DXGI type does not imply interchangeable guest bytes.
constexpr bool metal_wide_compatible(uint32_t a, uint32_t b) {
    return a == b || (!metal_wide_conversion(a) && !metal_wide_conversion(b));
}
} // namespace ipa
