#include "audio_queue_budget.h"
#include "audio_packets.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <vector>

namespace {
using ipa::audio_queue_budget::Budget;
using ipa::audio_queue_budget::checked;
using U=std::uint32_t;
using W=std::uint64_t;
constexpr U max_ms=(std::numeric_limits<U>::max)();
void require(bool value,const char* label) { if(!value) throw std::runtime_error(label); }

Budget independent(W rate,W frame,U time,U silence) {
    const auto per_packet=frame*1000;
    const auto requested=rate*time, intro=rate*silence;
    U packets=3,pad=1;
    while (packets<64 && packets*per_packet<requested) ++packets;
    if (!silence) return {packets,packets/2};
    while (pad<packets-1 && pad*per_packet<intro) ++pad;
    return {packets,pad};
}
Budget old_defined(U rate,U frame,U time,U silence) {
    const U denom=frame*1000;
    const auto p=std::clamp((rate*time+denom-1)/denom,3u,64u);
    return {p,silence ? U((std::min)(W(p)-1,(W(rate)*silence+denom-1)/denom)) : p/2};
}
std::array<unsigned,2> grids() {
    unsigned old=0,wide=0;
    for(U rate : {8000u,11025u,22050u,44100u,48000u,96000u,192000u})
        for(U frame : {1u,2u,8u,80u,441u,480u,512u,1024u,8192u,65536u}) {
            for(U time : {0u,1u,15u,79u,80u,81u,128u,400u,800u,1200u,10000u})
                for(U silence : {0u,1u,7u,17u,40u,80u,400u,1000u}) {
                    require(W(rate)*time+W(frame)*1000-1<=max_ms, "legacy defined-domain guard");
                    const auto got=checked(rate,frame,time,silence);
                    require(got==old_defined(rate,frame,time,silence) && got==independent(rate,frame,time,silence),
                            "ordinary legacy shape or independent inequality disagree");
                    ++old;
                }
            for(U time : {22370u,89478u,89479u,max_ms}) for(U silence : {0u,80u,max_ms}) {
                require(checked(rate,frame,time,silence)==independent(rate,frame,time,silence),"wide inequality oracle");
                ++wide;
            }
        }
    require(old==6160 && wide==840,"known shape grids");
    return {old,wide};
}
unsigned anchors() {
    struct Case {U rate,frame,time,silence; Budget expected;};
    const Case cases[]{
        {48000,480,80,0,{8,4}}, {48000,480,320,80,{32,8}},
        {48000,480,0,0,{3,1}}, {48000,480,31,31,{4,3}},
        {48000,480,630,0,{63,31}}, {48000,480,631,max_ms,{64,63}},
        {44100,512,80,25,{7,3}}, {8000,8,0,1,{3,1}}, {8000,8,0,3,{3,2}},
        {8001,8,3,0,{4,2}}, {48000,480,89478,80,{64,8}},
        {48000,480,max_ms,max_ms,{64,63}}, {192000,65536,max_ms,max_ms,{64,63}}
    };
    for (const auto& c:cases) require(checked(c.rate,c.frame,c.time,c.silence)==c.expected,"independent golden budget");
    // The old rounding addition (first case) and multiplication (second) wrap
    // only in this local unsigned scalar expression, not in any device code.
    require(W(48000)*89478<=max_ms && W(48000)*89478+479999>max_ms &&
            old_defined(48000,480,89478,80)==Budget{3,2},"old rounding addition boundary");
    require(W(48000)*max_ms>max_ms && old_defined(48000,480,max_ms,max_ms)==Budget{3,2},"old multiplication boundary");
    return unsigned(std::size(cases));
}
unsigned rejected() {
    const std::array pairs{std::array{W(0),W(480)},std::array{W(7999),W(480)}, std::array{W(192001),W(480)},
        std::array{(W(1)<<32)+48000,W(480)},std::array{W(48000),W(0)},std::array{W(48000),W(65537)},
        std::array{W(48000),(W(1)<<32)+480}};
    for (const auto& p:pairs) require(!checked(p[0],p[1],80,0),"invalid raw rate/frame metadata");
    return unsigned(pairs.size());
}
struct FakePacket {std::vector<std::int16_t> pcm; bool queued=false;};
void fake_start(U time,U silence,U count,U pad) {
    constexpr U frame=480,rate=48000,channels=2;
    const auto budget=checked(rate,frame,time,silence);
    require(budget==Budget{count,pad},"generated stream shape");
    std::vector<FakePacket> packets(budget->packets);
    for(auto& p:packets) p.pcm.assign(frame*channels,-1234);
    std::vector<float> source(frame*channels,.25f);
    bool started=false; FakePacket* filling=nullptr; U filled=0, writes=0, swept=0;
    ipa::audio_packet_detail::SilencePrime priming;
    const auto done=ipa::audio_packet_detail::submit<FakePacket>(packets,frame,channels,false,budget->silence,priming,started,filling,filled,
        source.data(),frame,[&](FakePacket& p,U reported) {
            require(&p==&packets[writes] && reported==frame,"fake hardware-free queue order");
            if (writes<pad) require(std::all_of(p.pcm.begin(),p.pcm.end(),[](auto x){return x==0;}),"silence slot zeroed");
            else require(std::all_of(p.pcm.begin(),p.pcm.end(),[](auto x){return x>0;}),"actual CPU PCM conversion reached one data slot");
            ++writes;
            return true;
        },[&]{ ++swept; });
    require(writes==pad+1 && writes<=count && swept==0 && done.accepted==frame && !done.dropped && started && !filling &&
            !done.refilled,"fake priming never consumes its final payload slot");
}
} // namespace

int main() {
    try {
        const auto [old,wide]=grids();
        const auto fixed=anchors(),bad=rejected();
        fake_start(80,0,8,4);
        fake_start(320,80,32,8);
        fake_start(max_ms,max_ms,64,63);
        std::printf("audio-queue-budget-cpu: ordinary=%u wide=%u anchors=%u invalid=%u fake_prime_sequences=3 legacy_wrap=2\n",
            old,wide,fixed,bad);
        std::puts("audio-queue-budget-cpu: default 8/4 and IOAudio 32/8 unchanged; queue max 64/63; modeled packets only, no device");
    } catch (const std::exception& e) {
        std::fprintf(stderr,"audio-queue-budget-cpu: %s\n",e.what()); return 1;
    }
}
