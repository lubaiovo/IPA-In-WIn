#pragma once
#include "../guest/shim/pointer_bridge.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <deque>

namespace ipa {
enum class PointerBacklog { PreserveTail, CompactOldMotion, CompactBeforeEnd };

// A stationary finger may have moved in a report we are dropping.
// Its latest coordinates are already in the surviving hand.
inline void carry_pointer_moves(IPAPointerEvent& kept, const IPAPointerEvent& dropped) {
    if (!kept.reserved) return;
    for (unsigned i = 0; i < IPAMaxFingers; ++i)
        if (kept.fingers[i].phase == IPAPointerStationary && dropped.fingers[i].phase == IPAPointerMove)
            kept.fingers[i].phase = IPAPointerMove;
}

// Invoked only for an overloaded queue. Leave recent samples intact and
// thin just the older part of the last contiguous motion run. Keep endpoints,
// evenly spaced samples, and independently retain the X/Y extrema.
inline bool compact_pointer_tail(std::deque<IPAPointerEvent>& pending, const IPAPointerEvent& next) {
    constexpr size_t keep_recent = 64, minimum_run = 128;
    size_t start = pending.size();
    while (start && pending[start-1].phase == IPAPointerMove && pending[start-1].reserved == next.reserved) --start;
    if (pending.size() - start < minimum_run) return false;
    const size_t end = pending.size() - keep_recent;
    const size_t last = end - 1;
    size_t min_x = start, max_x = start, min_y = start, max_y = start;
    for (size_t i = start + 1; i < end; ++i) {
        const auto& sample = pending[i];
        if (sample.x < pending[min_x].x) min_x = i;
        if (sample.x > pending[max_x].x) max_x = i;
        if (sample.y < pending[min_y].y) min_y = i;
        if (sample.y > pending[max_y].y) max_y = i;
    }
    const size_t quarter = (last - start) / 4;
    std::array kept{start, start + quarter, start + 2 * quarter, start + 3 * quarter, last,
                    min_x, max_x, min_y, max_y};
    std::sort(kept.begin(),kept.end());
    const auto unique_end = std::unique(kept.begin(),kept.end());
    size_t out = start, from = start;
    for (auto i = kept.begin(); i != unique_end; ++i) {
        if (next.reserved)
            for (size_t j = from; j < *i; ++j) carry_pointer_moves(pending[*i], pending[j]);
        pending[out++] = pending[*i];
        from = *i + 1;
    }
    pending.erase(pending.begin() + static_cast<std::ptrdiff_t>(out),
                  pending.begin() + static_cast<std::ptrdiff_t>(end));
    return true;
}

// Does not issue wakeups. Caller retains the original empty-to-nonempty
// notification and owns the queue lock.
inline void enqueue_pointer_sample(std::deque<IPAPointerEvent>& pending, const IPAPointerEvent& next,
                                   PointerBacklog policy = PointerBacklog::PreserveTail) {
    constexpr size_t move_backlog_limit=256, ending_backlog_limit=128;
    if (policy==PointerBacklog::CompactBeforeEnd && pending.size()>=ending_backlog_limit &&
        (next.phase==IPAPointerUp || next.phase==IPAPointerCancel)) {
        // Only the finishing contact's final uninterrupted run can be thinned.
        // Its latest samples and the terminal packet itself keep their order.
        compact_pointer_tail(pending,next);
    }
    if (pending.size() >= move_backlog_limit && next.phase == IPAPointerMove &&
        pending.back().phase == IPAPointerMove) {
        if (policy != PointerBacklog::PreserveTail && compact_pointer_tail(pending,next))
            pending.push_back(next);
        else {
            auto replacement = next;
            carry_pointer_moves(replacement, pending.back());
            pending.back() = replacement;
        }
    } else {
        pending.push_back(next);
    }
}
} // namespace ipa
