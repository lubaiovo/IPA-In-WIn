#pragma once
#include <span>

namespace ipa::audio_direct_slot {
// A partial/retry packet belongs to the batched submit path until accepted.
// It is not marked queued yet, so queued alone does not mean available.
template<class Packet>
Packet* first_free(std::span<Packet> packets,const Packet* filling) noexcept {
    for (auto& p : packets)
        if (!p.queued && &p!=filling) return &p;
    return nullptr;
}
} // namespace ipa::audio_direct_slot
