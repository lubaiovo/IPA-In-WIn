#pragma once
#include <cstdint>
#include <limits>

namespace ipa::surface_fence {
enum class Status { Ready, Removed, WaitFailed, Incomplete };

constexpr Status classify(std::uint64_t completed,std::uint64_t frame) noexcept {
    if (completed==(std::numeric_limits<std::uint64_t>::max)()) return Status::Removed;
    return completed>=frame ? Status::Ready : Status::Incomplete;
}
// Keep one caller-provided bounded wait. A signaled event is a notification,
// not a completed-value result for the requested frame.
template<class Read,class Arm,class Wait>
Status wait_once(std::uint64_t frame,Read&& read,Arm&& arm,Wait&& wait) {
    const auto first=classify(read(),frame);
    if (first!=Status::Incomplete) return first;
    arm(frame);
    if (!wait()) return Status::WaitFailed;
    return classify(read(),frame);
}
} // namespace ipa::surface_fence
