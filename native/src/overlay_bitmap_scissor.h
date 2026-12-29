#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>

namespace ipa::overlay_scissor {
struct Rect {
    std::int32_t left, top, right, bottom;
    constexpr bool operator==(const Rect&) const = default;
};
struct Viewport { float x, y, width, height; };
enum class Action { Full, Clip, Skip };
struct Decision {
    Action action = Action::Full;
    Rect rect{};
};

// The ordinary bitmap keeps its full viewport and texture coordinates.
// Only the 1:1 identity-crop path can use its cached content and halo.
inline Decision choose(Viewport view, std::uint32_t bitmap_width, std::uint32_t bitmap_height,
    const float (&crop)[4], Rect content, std::uint32_t width, std::uint32_t height) noexcept {
    constexpr auto int_min = (std::numeric_limits<std::int32_t>::min)();
    constexpr auto int_max = (std::numeric_limits<std::int32_t>::max)();
    if (!bitmap_width || !bitmap_height || !width || !height || width > std::uint32_t(int_max) ||
        height > std::uint32_t(int_max) || double(view.width) != double(bitmap_width) ||
        double(view.height) != double(bitmap_height) || crop[0] != 0 || crop[1] != 0 || crop[2] != 1 || crop[3] != 1) return {};
    const double x = view.x, y = view.y;
    // Compare in double: float(INT32_MAX) rounds up to an invalid 2^31.
    if (!std::isfinite(x) || !std::isfinite(y) || x < int_min || x > int_max || y < int_min || y > int_max ||
        x != std::trunc(x) || y != std::trunc(y)) return {};
    if (content == Rect{}) return {Action::Skip,{}};
    if (content.left < 0 || content.top < 0 || content.left >= content.right || content.top >= content.bottom ||
        std::uint32_t(content.right) > bitmap_width || std::uint32_t(content.bottom) > bitmap_height) return {};
    const auto dx = std::int64_t(x), dy = std::int64_t(y);
    const auto left = (std::max)(std::int64_t(0),dx+content.left);
    const auto top = (std::max)(std::int64_t(0),dy+content.top);
    const auto right = (std::min)(std::int64_t(width),dx+content.right);
    const auto bottom = (std::min)(std::int64_t(height),dy+content.bottom);
    if (left >= right || top >= bottom) return {Action::Skip,{}};
    if (!left && !top && right == width && bottom == height) return {};
    // The nonempty intersection is representable because the output is.
    return {Action::Clip,{std::int32_t(left),std::int32_t(top),std::int32_t(right),std::int32_t(bottom)}};
}
} // namespace ipa::overlay_scissor
