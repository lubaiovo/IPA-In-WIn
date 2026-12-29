#pragma once
#include <cstdint>
#include <limits>
#include <optional>

namespace ipa::texture_copy {
struct Backing {
    std::uint32_t levels, slices;
};
struct View {
    std::uint32_t first_level, first_slice, levels;
    std::uint64_t slices;
};
struct Relative {
    std::uint32_t level, slice;
};
struct Endpoint {
    Backing backing;
    View view;
    Relative relative;
};
struct Selection {
    std::uint32_t level, slice, index;
    constexpr bool operator==(const Selection&) const = default;
};
struct Pair {
    Selection source, destination;
};

// Metal counts cubes in arrayLength, but the blit slice indexes faces.
constexpr std::uint64_t view_slices(std::uint32_t type, std::uint32_t array_length) noexcept {
    return std::uint64_t(array_length) * (type == 5 || type == 6 ? 6u : 1u);
}

constexpr std::optional<std::uint32_t> axis(std::uint32_t backing, std::uint32_t first,
    std::uint64_t count, std::uint32_t relative) noexcept {
    if (!count || first >= backing || count > backing - first || relative >= count)
        return std::nullopt;
    return first + relative;
}

constexpr std::optional<Selection> resolve(const Endpoint& endpoint) noexcept {
    const auto [levels, slices] = endpoint.backing;
    // Existing extent math shifts a 32-bit Height; array storage is a UINT16.
    // Volumes supply one slice: depth belongs to the copy's z coordinates.
    if (levels > std::numeric_limits<std::uint32_t>::digits ||
        slices > (std::numeric_limits<std::uint16_t>::max)()) return std::nullopt;
    const auto& view = endpoint.view;
    const auto level = axis(levels, view.first_level, view.levels, endpoint.relative.level);
    const auto slice = axis(slices, view.first_slice, view.slices, endpoint.relative.slice);
    if (!level || !slice) return std::nullopt;
    // Flatten with the physical mip count (plane zero), not the view count.
    return Selection{*level, *slice, *level + *slice * levels};
}

constexpr std::optional<Pair> resolve_pair(const Endpoint& source, const Endpoint& destination) noexcept {
    const auto from = resolve(source);
    const auto to = resolve(destination);
    if (!from || !to) return std::nullopt;
    return Pair{*from, *to};
}
} // namespace ipa::texture_copy
