#pragma once
#include "audio_pcm16.h"
#include <algorithm>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>

namespace ipa::audio_packet_detail {
struct Submission { uint64_t accepted=0, audible=0, dropped=0; bool refilled=false; };

template<class Packet>
bool has_output(std::span<Packet> packets) noexcept {
    return std::any_of(packets.begin(),packets.end(),[](const auto& packet){return packet.queued;});
}

// The writer lock covers this cursor, the packet flags, and the hardware
// calls. Never derive progress from live flags: a successfully submitted
// prefix may already have played by the time the next caller retries.
class SilencePrime {
    std::optional<std::size_t> next_;
public:
    bool pending() const noexcept { return next_.has_value(); }

    template<class Packet,class Writer>
    bool finish(std::span<Packet> packets,uint32_t capacity,std::size_t silence,Writer&& writer) {
        if (!next_) next_=0;
        while (*next_<silence) {
            auto& packet=packets[*next_];
            if (packet.queued) return false; // never overwrite a live slot
            std::fill(packet.pcm.begin(),packet.pcm.end(),int16_t(0));
            if (!writer(packet,capacity)) return false;
            packet.queued=true;
            ++*next_;
        }
        next_.reset();
        return true;
    }
};

template<class Packet,class Writer>
bool prime_if_idle(std::span<Packet> packets,uint32_t capacity,std::size_t silence,
                   SilencePrime& priming,const Packet* filling,Writer&& writer) {
    if (filling || (!priming.pending() && has_output(packets))) return true;
    return priming.finish(packets,capacity,silence,std::forward<Writer>(writer));
}

// Buffers are caller-owned; no hardware operation is embedded here. The
// writer either accepts a packet or leaves it unqueued. A full packet after
// a write error stays in filling to retry before consuming new samples.
// Packet addresses and order stay stable. Writer may update its own device
// header but cannot clear software queued flags or re-enter this submission;
// only the synchronous completion sweep makes preceding slots free.
template<class Packet, class Writer, class CollectCompleted>
Submission submit(std::span<Packet> packets,uint32_t capacity,unsigned channels,bool muted,
                  std::size_t silence,SilencePrime& priming,bool& started,Packet*& filling,uint32_t& filled,
                  const float* samples,uint64_t frames,Writer&& writer,CollectCompleted&& collect_completed,
                  bool* filling_audible=nullptr) {
    Submission result{};
    const auto finish=[&] { result.dropped=frames-result.accepted; return result; };
    const auto unqueued=[](const auto& packet) { return !packet.queued; };
    // The caller collects completed buffers before this submission. A
    // driver completion during the burst can create capacity before we drop.
    bool queued_output=has_output(packets);
    bool rescanned=false;
    auto search=packets.begin();
    const auto write_and_note=[&](Packet& packet,uint32_t count) {
        if (!writer(packet,count)) return false;
        result.refilled|=!queued_output && started;
        queued_output=true;
        return true;
    };
    while (result.accepted<frames) {
        if (!filling) {
            if ((priming.pending() || !queued_output) && !priming.finish(packets,capacity,silence,write_and_note))
                return finish();
            const auto it=std::find_if(search,packets.end(),unqueued);
            if (it==packets.end()) {
                if (rescanned) break;
                // One nonblocking sweep per submission. No rescan on a
                // writer failure, which keeps its filled packet for next time.
                rescanned=true;
                collect_completed();
                search=packets.begin();
                queued_output=has_output(packets);
                continue;
            }
            // The preceding prefix stays queued until the next sweep.
            search=it+1;
            filling=&*it;
            filled=0;
            if (filling_audible) *filling_audible=false;
        }
        const auto count=uint32_t(std::min<uint64_t>(frames-result.accepted,capacity-filled));
        if (count) {
            const auto audible=audio_pcm16(samples+std::size_t(result.accepted)*channels,
                                           filling->pcm.data()+std::size_t(filled)*channels,count,channels,muted);
            result.audible+=audible;
            if (filling_audible && audible) *filling_audible=true;
            filled+=count;
            result.accepted+=count;
        }
        if (filled==capacity) {
            if (!write_and_note(*filling,capacity)) break;
            filling->queued=true;
            filling=nullptr;
            started=true;
        }
    }
    return finish();
}
} // namespace ipa::audio_packet_detail

