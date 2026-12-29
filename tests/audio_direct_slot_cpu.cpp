#include "audio_direct_slot.h"
#include "audio_packets.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <stdexcept>
#include <vector>

namespace {
using U=std::uint32_t;
using Sample=std::int16_t;
struct Packet {
    std::array<Sample,8> pcm{};
    bool queued=false;
    bool operator==(const Packet&) const = default;
};
using ipa::audio_direct_slot::first_free;
using ipa::audio_packet_detail::submit;
void need(bool ok,const char* message) {if(!ok) throw std::runtime_error(message);}

unsigned exhausted() {
    unsigned cases=0;
    Packet external;
    for (U n=1;n<=8;++n) {
        std::vector<Packet> packets(n);
        for (U mask=0;mask<(1u<<n);++mask) {
            for (U i=0;i<n;++i) {
                packets[i].queued=(mask&(1u<<i))!=0;
                packets[i].pcm.fill(Sample(17+i));
            }
            const auto snapshot=packets;
            for (U owned=0;owned<=n+1;++owned) {
                auto staged=owned<n?&packets[owned]:owned==n?nullptr:&external;
                const auto open_bits=((1u<<n)-1)^mask;
                const auto available=owned<n ? open_bits&~(1u<<owned) : open_bits;
                U expected=0;
                if (!available) expected=n;
                else while ((available&(1u<<expected))==0) ++expected;
                auto* actual=first_free(std::span(packets),staged);
                need(actual==(expected==n?nullptr:&packets[expected]) && packets==snapshot,
                     "selector must keep first available packet and not mutate owned bytes or queued bits");
                ++cases;
            }
        }
    }
    need(cases==4606,"covered masks and reservation values");
    return cases;
}

void partial() {
    std::vector<Packet> packets(3);
    for(auto& p:packets) p.pcm.fill(-123);
    constexpr U frame=4,channels=2;
    bool started=false;
    ipa::audio_packet_detail::SilencePrime priming;
    Packet* filling=nullptr;
    U filled=0;
    unsigned queued=0;
    const std::array<float,6> first{.5f,.5f,.5f,.5f,.5f,.5f};
    const auto a=submit<Packet>(packets,frame,channels,false,0,priming,started,filling,filled,first.data(),3,
         [&](Packet&,U){++queued; return true;}, []{});
    need(a.accepted==3 && !a.dropped && queued==0 && !started && filling==&packets[0] && filled==3 &&
        !filling->queued,"fake async partial establishes unqueued owner");
    const auto prior_holder=packets[0];
    need(first_free<Packet>(std::span(packets),nullptr)==&packets[0],"queued-only scan would pick the still-owned slot");
    auto* selected=first_free(std::span(packets),filling);
    need(selected==&packets[1],"first direct slot is a different host-owned packet");
    constexpr std::array<float,4> direct{.25f,-.25f,.25f,-.25f};
    (void)ipa::audio_pcm16(direct.data(),selected->pcm.data(),2,channels,false);
    selected->queued=true; started=true;
    need(packets[0]==prior_holder && filled==3 && selected->pcm[0]==8192 && selected->pcm[1]==-8192 &&
         selected->pcm[4]==-123,"direct fake write left reserved and trailing sample bytes intact");
    const auto direct_after=*selected;
    const std::array<float,2> last{-.5f,-.5f};
    const auto b=submit<Packet>(packets,frame,channels,false,0,priming,started,filling,filled,last.data(),1,
        [&](Packet& p,U count) {
            ++queued;
            need(&p==&packets[0] && count==4 && p.pcm==std::array<Sample,8>{16384,16384,16384,16384,
                16384,16384,-16384,-16384},"original partial PCM and added tail exactly preserved");
            return true;
        },[]{});
    need(b.accepted==1 && !b.dropped && !b.refilled && !filling && queued==1 && packets[1]==direct_after,
         "async completion retains the independent fake direct packet");
}
void rejected_full() {
    std::vector<Packet> packets(3);
    constexpr U capacity=4,channels=2;
    Packet* filling=nullptr;
    U filled=0;
    bool started=false;
    ipa::audio_packet_detail::SilencePrime priming;
    std::array<float,8> source{};
    source.fill(-.25f);
    const auto rejected=submit<Packet>(packets,capacity,channels,false,0,priming,started,filling,filled,source.data(),4,
        [](Packet&,U){return false;},[]{});
    need(rejected.accepted==4 && filling==&packets[0] && filled==4 && !packets[0].queued,
         "fake writer rejection leaves full reserved packet");
    const auto reserved=packets[0];
    need(first_free(std::span(packets),filling)==&packets[1],"failed full owner not chosen while other slot exists");
    packets[1].queued=packets[2].queued=true;
    need(!first_free(std::span(packets),filling) && packets[0]==reserved,"reserved unqueued slot is not capacity");
    const std::array<float,2> later{.5f,.5f};
    unsigned writers=0,sweeps=0;
    const auto retry=submit<Packet>(packets,capacity,channels,false,0,priming,started,filling,filled,later.data(),1,
        [&](Packet& p,U frames) {
            ++writers;
            need(&p==&packets[0] && p==reserved && frames==capacity,
                 "retry still publishes the original complete data only");
            return true;
        },[&]{++sweeps;});
    need(writers==1 && sweeps==1 && retry.accepted==0 && retry.dropped==1 && packets[0].queued && !filling,
         "pending full retry ownership and distinct new dropped frame");
}
} // namespace

int main() {
    try {
        const auto cases=exhausted();
        partial(); rejected_full();
        std::printf("audio-direct-slot-cpu: masks=%u combined_partial=1 full_retry=1 queued_only_prior_choice=1\n",cases);
        std::puts("audio-direct-slot-cpu: generated PCM and fake packet owners only; no audio endpoint or guest application");
    } catch(const std::exception& e) {
        std::fprintf(stderr,"audio-direct-slot-cpu: %s\n",e.what()); return 1;
    }
}
