#pragma once
#include "audio_cycle_levels.h"
#include <optional>

namespace ipa::audio_cycle_timeline {
// Timeline values are ordinary unsigned sample positions, not host time.
enum class Boundary { First, Adjacent, Gap };
inline constexpr Boundary classify(std::optional<std::uint64_t> next,std::uint64_t start) noexcept {
    if (!next) return Boundary::First;
    return *next==start ? Boundary::Adjacent : Boundary::Gap;
}
inline constexpr std::uint64_t following(std::uint64_t start,std::uint64_t frames) noexcept {
    return start+frames;
}
inline audio_cycle_levels::Levels measure(Boundary boundary,std::span<const float> samples,float previous_left) {
    // Do not fabricate an adjacent crossing from an older, separated cycle.
    return audio_cycle_levels::measure_stereo(samples,boundary==Boundary::Adjacent ? previous_left : 0.f);
}
} // namespace ipa::audio_cycle_timeline
