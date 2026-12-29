#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>

namespace ipa::backdrop_panel {
struct Rect {
    std::int32_t left, top, right, bottom;
    constexpr bool operator==(const Rect&) const = default;
};
// The panel is only the integer region used to plan backdrop reads.
// Keep the original normalized geometry for the final draw viewport.
inline std::optional<Rect> clip(std::uint32_t width, std::uint32_t height,
    float x, float y, float span_x, float span_y) noexcept {
    constexpr auto limit = std::uint32_t((std::numeric_limits<std::int32_t>::max)());
    if (!width || !height || width > limit || height > limit ||
        !std::isfinite(x) || !std::isfinite(y) || !(span_x > 0) || !(span_y > 0) ||
        !std::isfinite(span_x) || !std::isfinite(span_y)) return std::nullopt;
    const float w = float(width), h = float(height);
    // These are float on purpose: preserve the existing viewport and ROI
    // rounding, including (origin + span) rounded before it is scaled.
    const float l=x*w, t=y*h, vw=span_x*w, vh=span_y*h;
    if (!std::isfinite(l) || !std::isfinite(t) || !std::isfinite(vw) || !std::isfinite(vh) ||
        !(vw > 0) || !(vh > 0)) return std::nullopt;
    const float r=(x+span_x)*w, b=(y+span_y)*h;
    if (!std::isfinite(r) || !std::isfinite(b)) return std::nullopt;
    const auto clamped = [](float v, std::uint32_t extent) { return std::clamp(double(v),0.0,double(extent)); };
    const Rect result{std::int32_t(std::floor(clamped(l,width))),std::int32_t(std::floor(clamped(t,height))),
                      std::int32_t(std::ceil(clamped(r,width))),std::int32_t(std::ceil(clamped(b,height)))};
    if (result.left >= result.right || result.top >= result.bottom) return std::nullopt;
    return result;
}
} // namespace ipa::backdrop_panel
