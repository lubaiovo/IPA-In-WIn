#include "audio_cycle_timeline.h"
#include "audio_direct_slot.h"
#include "audio_packets.h"
#include "audio_queue_budget.h"
#include "audio_ring.h"
#include "audio_write_gate.h"
#include "owned_audio_prime_recovery.h"
#include "owned_audio_stop_tail.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <stdexcept>
#include <vector>

namespace {
using U=std::uint32_t;
using I=std::int16_t;
constexpr U frames=480, channels=2, ring_frames=16384;
constexpr std::uint64_t start=ring_frames-2;
constexpr std::array<std::array<float,2>,4> input{{{.5f,-.5f},{.25f,.125f},{-.25f,0},{0,-.125f}}};
constexpr std::array<std::array<I,2>,4> expected{{{16384,-16384},{8192,4096},{-8192,0},{0,-4096}}};
void require(bool ok,const char* label) {if(!ok) throw std::runtime_error(label);}

struct Packet {
    std::vector<I> pcm;
    bool queued=false;
    bool operator==(const Packet&) const = default;
};
enum class Kind { Silent, Direct, Batched };
struct Event {
    U slot,frames;
    Kind kind;
    bool accepted;
    bool operator==(const Event&) const = default;
};

std::array<float,2> generated(U frame) {
    switch (frame) {
    case 1: return {.375f,-.375f};
    case 2: return {.625f,-.125f};
    case 119: return {-.375f,.375f};
    case 120: return {.125f,-.625f};
    case 479: return {-.125f,.375f};
    default: return input[frame%4];
    }
}
std::array<I,2> reference(U frame) {
    switch (frame) {
    case 1: return {12288,-12288};
    case 2: return {20480,-4096};
    case 119: return {-12288,12288};
    case 120: return {4096,-20480};
    case 479: return {-4096,12288};
    default: return expected[frame%4];
    }
}

void run() {
    const auto budget=ipa::audio_queue_budget::checked(48000,frames,320,80);
    require(budget==ipa::audio_queue_budget::Budget{32,8},"ordinary IOAudio count");
    std::vector<Packet> packets(budget->packets);
    for(auto& p:packets) p.pcm.assign(frames*channels,-1234);
    std::vector<std::uint8_t> ring(std::size_t(ring_frames)*channels*sizeof(float));
    for(U i=0;i<=frames;++i) {
        const auto where=(start+i)%ring_frames;
        const auto sample=generated(i);
        std::memcpy(ring.data()+where*channels*sizeof(float),sample.data(),channels*sizeof(float));
    }
    ipa::AudioRingScratch<ring_frames,channels> scratch;
    U filled=0, sweep=0;
    Packet* filling=nullptr;
    bool started=false;
    ipa::audio_packet_detail::SilencePrime priming;
    std::vector<Event> events;
    const auto slot=[&](const Packet& p){return U(&p-packets.data());};
    const auto check_audio=[&](const Packet& p){
        for(U f=0;f<frames;++f) for(U c=0;c<channels;++c)
            require(p.pcm[f*channels+c]==reference(f)[c],"entire wrapped original PCM must match");
    };
    const auto first=scratch.read(ring.data(),start,120);
    require(first.size()==240 && first[0]==.5f && first[2]==.375f && first[4]==.625f && first[7]==-.125f,
            "two generated edge frames and two oldest ring frames");
    const auto a=ipa::audio_packet_detail::submit<Packet>(packets,frames,channels,false,budget->silence,priming,started,filling,filled,
        first.data(),120,[&](Packet& p,U n) {
            require(slot(p)<8 && n==frames && std::all_of(p.pcm.begin(),p.pcm.end(),[](I value){return value==0;}),
                    "fake initial silence packets");
            events.push_back({slot(p),n,Kind::Silent,true});
            return true;
        },[&]{++sweep;});
    require(a.accepted==120 && a.audible==120 && !a.dropped && !a.refilled && filled==120 &&
            filling==&packets[8] && !filling->queued && events.size()==8 && !started,"cross-ring partial owner");
    for (U f=0;f<120;++f) require(packets[8].pcm[f*2]==reference(f)[0] &&
                                  packets[8].pcm[f*2+1]==reference(f)[1],"first partial PCM exactly");
    const Packet partial=packets[8];

    const std::array<float,6> d{.25f,-.25f,0,0,.5f,.125f};
    auto* direct=ipa::audio_direct_slot::first_free(std::span(packets),filling);
    require(direct==&packets[9],"one-shot slot skips partial owner");
    bool cancelled=false;
    const auto attempt=ipa::audio_write_gate::submit([&]{return cancelled;},[&] {
        constexpr std::array<float,6> other{-.25f,0,-.25f,0,-.25f,0};
        (void)ipa::audio_pcm16(other.data(),direct->pcm.data(),3,channels,false);
        cancelled=true;
    },[&] {
        events.push_back({slot(*direct),3,Kind::Direct,true});
        return true;
    });
    require(!attempt && events.size()==8 && packets[8]==partial && !direct->queued && filling==&packets[8] && filled==120,
            "cancelled own staging does not send or change earlier owner");
    const bool new_request_stopped=false;
    U direct_audible=0;
    const auto accepted=ipa::audio_write_gate::submit([&]{return new_request_stopped;},[&] {
        direct_audible=U(ipa::audio_pcm16(d.data(),direct->pcm.data(),3,channels,false));
    },[&] {
        const std::array<I,6> want{8192,-8192,0,0,16384,4096};
        require(std::equal(want.begin(),want.end(),direct->pcm.begin()),"alternate short PCM payload");
        events.push_back({slot(*direct),3,Kind::Direct,true});
        return true;
    });
    require(accepted && direct_audible==2,"three direct frames, two audible");
    direct->queued=true; started=true;
    const auto preserved_direct=*direct;

    const auto start2=start+120;
    require(ipa::audio_cycle_timeline::classify(ipa::audio_cycle_timeline::following(start,120),start2)==
            ipa::audio_cycle_timeline::Boundary::Adjacent,"physical ring wrap does not change numeric input timeline");
    const auto rest=scratch.read(ring.data(),start2,360);
    const auto b=ipa::audio_packet_detail::submit<Packet>(packets,frames,channels,false,budget->silence,priming,started,filling,filled,
        rest.data(),360,[&](Packet& p,U n) {
            require(slot(p)==8 && n==frames,"reject only complete original partial");
            check_audio(p);
            events.push_back({slot(p),n,Kind::Batched,false});
            return false;
        },[&]{++sweep;});
    require(b.accepted==360 && b.audible==360 && !b.dropped && !b.refilled &&
            filled==frames && filling==&packets[8] && !filling->queued &&
            ipa::audio_direct_slot::first_free(std::span(packets),filling)==&packets[10] && packets[9]==preserved_direct,
            "full refused packet remains reserved, next direct will skip");
    const auto ready=scratch.read(ring.data(),start+frames,1);
    const auto c=ipa::audio_packet_detail::submit<Packet>(packets,frames,channels,false,budget->silence,priming,started,filling,filled,
        ready.data(),1,[&](Packet& p,U n) {
            require(slot(p)==8 && n==frames,"retry original full packet before newly accepted data");
            check_audio(p);
            events.push_back({slot(p),n,Kind::Batched,true});
            return true;
        },[&]{++sweep;});
    require(c.accepted==1 && c.audible==1 && !c.dropped && !c.refilled &&
            filling==&packets[10] && filled==1 && !filling->queued &&
            packets[10].pcm[0]==16384 && packets[10].pcm[1]==-16384 &&
            packets[10].pcm[2]==-1234 && !sweep,"new data in next independent reservation");
    std::vector<Event> ledger;
    for (U p=0;p<8;++p) ledger.push_back({p,480,Kind::Silent,true});
    ledger.push_back({9,3,Kind::Direct,true});
    ledger.push_back({8,480,Kind::Batched,false});
    ledger.push_back({8,480,Kind::Batched,true});
    require(events==ledger && packets[9]==preserved_direct,"fake writer ledger exact after both retry and cancel");
}
} // namespace

int main(int argc,char** argv) {
    try {
        if (argc==2 && std::strcmp(argv[1],"--verify-prime-recovery")==0) {
            owned_audio_prime_recovery::run();
            return 0;
        }
        if (argc==2 && std::strcmp(argv[1],"--verify-stop-tail")==0) {
            owned_audio_stop_tail::run();
            return 0;
        }
        if (argc!=1) return 2;
        run();
        std::puts("owned-audio-pipeline-cpu: slots=32 silent=8 async_accepted=481 async_audible=481 direct=3 direct_audible=2 attempts=11 refused=1 cancelled=1");
        std::puts("owned-audio-pipeline-cpu: ring_wrap=120+360 retry_pcm_words=960 final_owner=10 filled=1; no real event, guest, device or playback");
    } catch(const std::exception& e) {
        std::fprintf(stderr,"owned-audio-pipeline-cpu: %s\n",e.what()); return 1;
    }
}
