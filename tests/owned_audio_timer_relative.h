#pragma once
// Safe relative interval arithmetic for a private timing fixture, not a live audio adapter.
#include <cstdint>
#include <optional>

namespace owned_audio_timer {
inline constexpr std::uint64_t kCapNs=1'000'000'000;

constexpr std::optional<std::int64_t> relative_100ns(std::int64_t deadline_ns,std::int64_t now_ns) noexcept {
    if (deadline_ns<=now_ns) return std::nullopt;
    // With ordered signed endpoints the unsigned modular difference is exact,
    // even when the interval crosses zero and exceeds INT64_MAX.
    const auto span=std::uint64_t(deadline_ns)-std::uint64_t(now_ns);
    const auto limited=span<kCapNs ? span : kCapNs;
    return -static_cast<std::int64_t>(limited/100+(limited%100!=0));
}
} // namespace owned_audio_timer
