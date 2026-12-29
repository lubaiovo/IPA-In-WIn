#pragma once
#include <cstdint>
#include <optional>

namespace ipa::present_extent {
struct Extent {
    std::uint32_t width, height;
    constexpr bool operator==(const Extent&) const = default;
};

// base_width is deliberately wide: check resource metadata before using UINTs.
// A display hint is a bounding box, not a request to allocate both extents.
constexpr std::optional<Extent> checked(std::uint64_t base_width, std::uint32_t base_height,
    std::uint32_t limit, Extent hint = {}) noexcept {
    if (!base_width || !base_height || base_width > limit || base_height > limit) return std::nullopt;
    std::uint64_t width = base_width, height = base_height;
    if (hint.width > width && hint.height > height) {
        const auto by_height = width*hint.height;
        const auto by_width = height*hint.width;
        if (by_height > by_width) {
            height = (by_width + width/2)/width;
            width = hint.width;
        } else {
            width = (by_height + height/2)/height;
            height = hint.height;
        }
    }
    if (width > limit || height > limit) return std::nullopt;
    return Extent{std::uint32_t(width),std::uint32_t(height)};
}
} // namespace ipa::present_extent
