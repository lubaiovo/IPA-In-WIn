#pragma once
#include <algorithm>
#include <cstdint>
#include <optional>

namespace ipa::audio_queue_budget {
struct Budget {
    std::uint32_t packets, silence;
    constexpr bool operator==(const Budget&) const = default;
};

constexpr std::optional<Budget> checked(std::uint64_t rate,std::uint64_t block_frames,
    std::uint32_t queue_ms,std::uint32_t silence_ms) noexcept {
    if (rate<8000 || rate>192000 || !block_frames || block_frames>65536) return std::nullopt;
    const auto denom=block_frames*1000;
    const auto packets_for=[&](std::uint32_t ms) {
        const auto requested=rate*ms;
        return requested/denom+(requested%denom!=0);
    };
    const auto queue=std::clamp(packets_for(queue_ms),std::uint64_t(3),std::uint64_t(64));
    const auto prime=silence_ms ? (std::min)(queue-1,packets_for(silence_ms)) : queue/2;
    return Budget{std::uint32_t(queue),std::uint32_t(prime)};
}
} // namespace ipa::audio_queue_budget
