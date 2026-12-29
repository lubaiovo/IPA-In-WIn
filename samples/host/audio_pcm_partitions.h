#pragma once

// Test-only channel/chunk matrix. No application, operating-system audio
// endpoint, file or media input, audio clock, or platform driver is involved.
#include "audio_pcm16.h"
#include "audio_packets.h"
#include "audio_ring.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <span>
#include <stdexcept>
#include <vector>

namespace owned_pcm_partitions {
using Word = std::int16_t;
using Count = std::uint32_t;
constexpr std::size_t ring_frames = 16384;
constexpr unsigned packets_count = 12, prime = 2;
constexpr Word fresh = 0x5a5a;

struct Sample { float input; Word pcm; };
struct Packet {
    std::vector<Word> pcm;
    bool queued = false;
};

void require(bool state,const char* reason) {
    if (!state) throw std::runtime_error(reason);
}

constexpr Sample synthesize(Count frame,unsigned channel) {
    // Independent PCM words derived first; synthesize exact floats on either
    // side of the word's truncation boundary. The two channels have different
    // signed waveforms, and there are left-only, right-only and silent frames.
    if (frame%17==0 || (channel==0 && frame%11==0) || (channel==1 && frame%13==0))
        return {channel ? -.25f/32768.f : .25f/32768.f,0};
    if (frame%43==11) return channel ? Sample{1.25f,32767} : Sample{-1.25f,-32768};
    const int n = channel ? int((frame*127+23)%18000)-9000 : int((frame*37+9)%20000)-10000;
    return {(float(n)+(n>=0 ? .25f : -.25f))/32768.f,static_cast<Word>(n)};
}

enum class Split { Whole, Single, Mixed, Seams };

Count part(Split split,Count i,Count position,Count left,Count capacity,Count before_wrap) {
    constexpr std::array<Count,8> mixed{3,1,4,2,5,7,8,17};
    switch (split) {
        case Split::Whole: return left;
        case Split::Single: return 1;
        case Split::Mixed: return std::min(left,mixed[i%mixed.size()]);
        case Split::Seams:
            // Request a split just before and just at the original physical
            // ring seam, then alternate relative packet edges and scalar tails.
            if (before_wrap>position+1) return std::min(left,before_wrap-position-1);
            if (before_wrap>position) return 1;
            return std::min(left, position%capacity==capacity-1 ? 1u :
                std::max(1u,capacity-position%capacity-1));
    }
    return 0;
}

struct Results {
    std::uint64_t cases=0, frames=0, words=0, writes=0, emits=0, calls=0, zeros=0;
    // Non-cryptographic checksum for checking that both observed paths agree.
    std::uint64_t checksum=14695981039346656037ull;
    void record(Word pcm) {
        checksum=(checksum^std::uint16_t(pcm))*1099511628211ull;
        ++words;
    }
};

template<unsigned Channels>
void run_case(Split split,Count capacity,Count before_wrap,bool mute,Results& evidence) {
    const Count tail=1+capacity/3;
    const Count first_total=4*capacity+tail, total=5*capacity;
    const auto start = before_wrap ? std::uint64_t(ring_frames)-before_wrap : 0;
    std::vector<float> rings(ring_frames*Channels,-.9375f);
    std::vector<Word> reference(total*Channels);
    for (Count i=0;i<total;++i) {
        const auto ring_frame=(start+i)%ring_frames;
        for (unsigned c=0;c<Channels;++c) {
            const auto v=synthesize(i,c);
            rings[ring_frame*Channels+c]=v.input;
            reference[i*Channels+c]=v.pcm;
        }
    }
    const auto original_ring=rings;
    ipa::AudioRingScratch<ring_frames,Channels> scratch;

    std::array<Packet,packets_count> packets;
    for (auto& packet:packets) packet.pcm.assign(capacity*Channels,fresh);
    Packet* filling=nullptr;
    Count filled=0, previous_audio_frames=0, ordinal=0, done=0;
    bool started=false;
    unsigned emitted=0;
    auto writer=[&](Packet& packet,Count count) {
        require(count==capacity && !packet.queued, "wrong normal packet length or ownership");
        const auto index=std::size_t(&packet-packets.data());
        require(index==emitted, "packet order went backwards or skipped an unused slot");
        if (emitted<prime) {
            require(std::all_of(packet.pcm.begin(),packet.pcm.end(),[](Word w) {return w==0;}),
                    "preroll is not all silence");
        } else {
            for (Count f=0;f<capacity;++f) {
                for (unsigned c=0;c<Channels;++c) {
                    const auto expect=mute ? Word(0) : reference[(previous_audio_frames+f)*Channels+c];
                    const auto actual=packet.pcm[f*Channels+c];
                    require(actual==expect, "audio packet changed channel order or sample at a chunk boundary");
                    evidence.record(actual);
                }
            }
            previous_audio_frames+=capacity;
            ++evidence.writes;
        }
        ++emitted;
        ++evidence.emits;
        return true;
    };
    auto sweep=[] { throw std::runtime_error("enough owned packet slots; completion sweep unexpected"); };
    const auto zero=[&] {
        const auto before=filling;
        const auto size=filled;
        const auto sends=emitted;
        const auto r=ipa::audio_packet_detail::submit<Packet>(packets,capacity,Channels,mute,prime,started,
            filling,filled,nullptr,0,writer,sweep);
        require(!r.accepted && !r.audible && !r.dropped && !r.refilled &&
                    before==filling && size==filled && sends==emitted, "empty submit changed packet state");
        ++evidence.zeros;
    };
    const auto feed=[&](Count n) {
        const auto in=scratch.read(reinterpret_cast<const std::uint8_t*>(rings.data()),start+done,n);
        require(n && in.size()==n*Channels, "unexpected owned ring sample count");
        std::uint64_t audible=0;
        for (Count f=0;f<n;++f) {
            bool heard=false;
            for (unsigned c=0;c<Channels;++c) {
                require(in[f*Channels+c]==synthesize(done+f,c).input, "ring wrap or channel alignment changed");
                heard |= reference[(done+f)*Channels+c]!=0;
            }
            audible+=unsigned(heard);
        }
        const auto r=ipa::audio_packet_detail::submit<Packet>(packets,capacity,Channels,mute,prime,
            started,filling,filled,in.data(),n,writer,sweep);
        require(r.accepted==n && r.audible==audible && !r.dropped && !r.refilled,
                "incorrect frame acceptance or intrinsic non-silent frame count");
        done+=n;
        ++evidence.calls;
    };
    zero(); // No hidden preroll or read when nothing is requested.
    while (done<first_total) {
        feed(part(split,ordinal++,done,first_total-done,capacity,before_wrap));
        zero();
    }
    require(filled==tail && filling==&packets[prime+4] && emitted==prime+4 &&
                started && !filling->queued && previous_audio_frames==4*capacity, "partial tail was lost or queued");
    for (Count f=0;f<capacity;++f)
        for (unsigned c=0;c<Channels;++c) {
            const auto expect=f>=tail ? fresh : mute ? Word(0) : reference[(4*capacity+f)*Channels+c];
            require(filling->pcm[f*Channels+c]==expect, "partial tail or untouched destination bytes differ");
        }
    feed(total-done);
    require(done==total && previous_audio_frames==total && !filling &&
                emitted==prime+5 && rings==original_ring, "completion of tail changed stream or source");
    for (unsigned p=emitted;p<packets.size();++p)
        require(!packets[p].queued && std::all_of(packets[p].pcm.begin(),packets[p].pcm.end(),[](Word w){return w==fresh;}),
                "untouched software packet changed");
    ++evidence.cases;
    evidence.frames+=total;
}

int run() {
    try {
        const bool vector=ipa::audio_pcm_detail::uses_vector(16,1);
        require(vector==ipa::audio_pcm_detail::uses_vector(16,2),"inconsistent PCM backend");
        Results r;
        for (const auto capacity : {4u,7u,16u,63u,128u,480u,1024u})
            for (const auto before_wrap : {0u,1u,3u,17u})
                for (const auto split : {Split::Whole,Split::Single,Split::Mixed,Split::Seams})
                    for (const auto mute : {false,true}) {
                        run_case<1>(split,capacity,before_wrap,mute,r);
                        run_case<2>(split,capacity,before_wrap,mute,r);
                    }
        require(r.cases==448 && r.writes==r.cases*5 && r.emits==r.cases*7,"matrix cases or packets omitted");
        std::printf("owned-pcm-partitions: backend=%s cases=%llu frames=%llu words=%llu audio_packets=%llu "
                    "packets_including_preroll=%llu chunks=%llu empty_chunks=%llu checksum=%016llx device=0\n",
                    vector?"SSE2":"scalar", static_cast<unsigned long long>(r.cases),
                    static_cast<unsigned long long>(r.frames),static_cast<unsigned long long>(r.words),
                    static_cast<unsigned long long>(r.writes),static_cast<unsigned long long>(r.emits),
                    static_cast<unsigned long long>(r.calls),static_cast<unsigned long long>(r.zeros),
                    static_cast<unsigned long long>(r.checksum));
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr,"PCM partition fixture: %s\n",e.what());
        return 1;
    }
}
} // namespace owned_pcm_partitions
