#pragma once
#include "audio_packets.h"

namespace ipa::audio_drain_detail {
enum class Notice { Signal, Timeout, Failed };
enum class Outcome { Complete, TailRefused, Cancelled, TimedOut, WaitFailed };

// Caller has closed intake and owns the packet lock. Only the driver adapter
// owns the absolute deadline, and a notification is not itself completion.
// The queued prefix is already owned by the driver; submit only the final
// unqueued PCM reservation, with its exact frame count, after that prefix.
template<class Packet,class Writer,class Collect,class Stop,class Wait>
Outcome run(std::span<Packet> packets,Packet*& tail,uint32_t& filled,Writer write,
            Collect collect,Stop stopped,Wait wait) {
    collect();
    if (stopped()) return Outcome::Cancelled;
    bool refused=false;
    if (tail && filled) {
        if (write(*tail,filled)) {
            tail->queued=true;
            tail=nullptr;
            filled=0;
        } else refused=true; // still allow earlier accepted packets to finish
    }
    while (true) {
        if (stopped()) return Outcome::Cancelled;
        if (!audio_packet_detail::has_output(packets))
            return refused ? Outcome::TailRefused : Outcome::Complete;
        const auto notification=wait();
        collect();
        if (stopped()) return Outcome::Cancelled;
        if (notification==Notice::Failed) return Outcome::WaitFailed;
        if (notification==Notice::Timeout && audio_packet_detail::has_output(packets))
            return Outcome::TimedOut;
    }
}
} // namespace ipa::audio_drain_detail
