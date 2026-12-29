#pragma once
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <type_traits>
#include <vector>

namespace ipa::frame_scene {
struct Region {
    std::uint32_t left, top, right, bottom;
    constexpr bool valid() const noexcept { return left < right && top < bottom; }
};
constexpr Region center(std::uint32_t width, std::uint32_t height) noexcept {
    return {width/4, height/4, std::uint32_t(std::uint64_t(width)*3/4), std::uint32_t(std::uint64_t(height)*3/4)};
}

struct ReadLayout {
    std::size_t first, pitch, stride, read_end, columns, rows, count;
};
// "full_copy" means this frame copied the whole image into the buffer;
// a scene-only copy can reuse a large allocation but still starts at zero.
constexpr std::optional<ReadLayout> layout(Region scene, bool full_copy, std::size_t pitch,
    std::size_t stride, std::uint64_t bytes, std::uint64_t offset) noexcept {
    constexpr auto limit = (std::numeric_limits<std::size_t>::max)();
    if (!scene.valid() || (stride != 4 && stride != 8) || offset || bytes > limit) return std::nullopt;
    const auto width = scene.right - scene.left, height = scene.bottom - scene.top;
    const auto x0 = full_copy ? scene.left : 0, y0 = full_copy ? scene.top : 0;
    const auto x_end = full_copy ? scene.right : width, y_last = (full_copy ? scene.bottom : height) - 1;
    if (x_end > pitch/stride) return std::nullopt; // valid region proves pitch is nonzero here
    const std::size_t final_row_bytes = std::size_t(x_end)*stride;
    if (bytes < final_row_bytes || y_last > (bytes-final_row_bytes)/pitch) return std::nullopt;
    const std::size_t columns = (width-1)/4 + 1, rows = (height-1)/4 + 1;
    if (columns > limit/rows) return std::nullopt;
    return ReadLayout{std::size_t(y0)*pitch+std::size_t(x0)*stride, pitch, stride,
                      std::size_t(y_last)*pitch+final_row_bytes, columns, rows, columns*rows};
}
using Rgb8 = std::array<std::uint8_t,3>;
constexpr Rgb8 rgb8(const std::uint8_t* p) noexcept { return {p[0],p[1],p[2]}; }
constexpr std::uint64_t rgb10(const std::uint8_t* p) noexcept {
    return std::uint64_t(p[0]) | (std::uint64_t(p[1]) << 8) | (std::uint64_t(p[2]) << 16) | (std::uint64_t(p[3] & 63u) << 24);
}
constexpr std::uint64_t half_component(const std::uint8_t* p) noexcept {
    const auto bits = std::uint16_t(std::uint16_t(p[0]) | (std::uint16_t(p[1]) << 8));
    const auto magnitude = bits & 0x7fff;
    return !magnitude ? 0 : magnitude > 0x7c00 ? 0x7e00 : bits;
}
constexpr std::uint64_t rgb_half(const std::uint8_t* p) noexcept {
    return half_component(p) | (half_component(p+2) << 16) | (half_component(p+4) << 32);
}

template<class Key>
void reserve_history(std::vector<Key>& history, const ReadLayout& plan) {
    // Do allocation before Map, but preserve logical size and values if it fails.
    history.reserve(plan.count);
}
template<class Key, class ReadPixel>
std::optional<double> collect(const ReadLayout& plan, const std::uint8_t* data, std::vector<Key>& history,
    ReadPixel decode) noexcept {
    static_assert(std::is_trivially_copyable_v<Key> && std::is_nothrow_default_constructible_v<Key> && noexcept(decode(data)));
    assert(history.capacity() >= plan.count);
    const bool compare = history.size() == plan.count;
    // Trivial types and pre-reserved capacity: resize cannot allocate while mapped.
    history.resize(plan.count);
    const auto* scene = data + plan.first;
    std::size_t index = 0, different = 0;
    for (std::size_t y=0; y<plan.rows; ++y) for (std::size_t x=0; x<plan.columns; ++x) {
        const auto rgb = decode(scene+(y*4)*plan.pitch+(x*4)*plan.stride);
        different += compare && history[index] != rgb;
        history[index++] = rgb;
    }
    if (compare) return double(different)/double(plan.count);
    return std::nullopt;
}
} // namespace ipa::frame_scene
