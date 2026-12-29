#include "audio_clock.h"
#include "audio_ring.h"
#include "audio_packets.h"

#include <array>
#include <cmath>
#include <cstdint>
#include <type_traits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

using namespace std::chrono;
constexpr unsigned ring_frames=16384, packet_frames=8;
constexpr uint64_t host_epoch=9'100'001;
constexpr std::array<uint64_t,2> sample_expected{1'382'383'616,1'382'400'000};
constexpr std::array<uint64_t,2> ticks_expected{691'191'808'000,691'200'000'000};

void require(bool ok,const char* text,int line) {
    if (!ok) {
        std::fprintf(stderr,"composition failure %d: %s\n",line,text);
        std::exit(1);
    }
}
#define CHECK(ok) require((ok),#ok,__LINE__)

struct Store {
    uint64_t value;
    std::vector<char>* events;
    char type;
    unsigned writes=0;
    void store(uint64_t v,std::memory_order order) {
        CHECK((type=='s' && order==std::memory_order_relaxed) ||
              (type=='h' && order==std::memory_order_release));
        value=v;
        ++writes;
        events->push_back(type);
    }
};
struct Status {
    std::vector<char> events;
    Store sample_time{0,&events,'s'},host_time{host_epoch,&events,'h'};
    const uint64_t seed=19,hal_read=133,hal_written=190;
};

constexpr int16_t quantized(unsigned flavor,size_t f,unsigned channel) noexcept {
    if ((f+flavor)%13==0) return 0;
    return static_cast<int16_t>(int((f*37u+channel*211u+flavor*73u)%403u)-201);
}
template<unsigned Channels>
void synthesize(std::vector<float>& ring,unsigned flavor) {
    for (size_t i=0;i<ring_frames;++i) for (unsigned c=0;c<Channels;++c)
        ring[i*Channels+c]=float(quantized(flavor,i,c))/32768.0f;
}
template<unsigned Channels>
std::vector<int16_t> independent_expected(unsigned flavor,unsigned offset) {
    std::vector<int16_t> pcm;
    for (unsigned i=0;i<packet_frames;++i) {
        const auto index=(offset+i)%ring_frames;
        for (unsigned c=0;c<Channels;++c) pcm.push_back(quantized(flavor,index,c));
    }
    return pcm;
}

template<unsigned Channels>
unsigned audible_frames(const std::vector<int16_t>& pcm) {
    unsigned n=0;
    for (size_t i=0;i<pcm.size();i+=Channels) {
        bool nonzero=false;
        for (unsigned c=0;c<Channels;++c) nonzero|=pcm[i+c]!=0;
        n+=nonzero;
    }
    return n;
}

template<unsigned Channels>
struct Queue {
    struct Packet {
        std::vector<int16_t> pcm;
        bool queued=true, done=false;
    };
    std::array<Packet,5> packets{};
    Packet* filling=nullptr;
    uint32_t filled=0;
    bool started=true;
    bool reject_next=true, complete_one_on_retry=false;
    unsigned scans=0, reclaimed=0;
    std::vector<unsigned> attempt_slots;
    std::vector<std::vector<int16_t>> successes;
    Queue() {
        for (auto& p:packets) p.pcm.resize(packet_frames*Channels);
        packets[0].done=true; // known oldest archive-free synthetic packet
    }
    ipa::audio_packet_detail::Submission next(std::span<const float> input) {
        return ipa::audio_packet_detail::submit(std::span<Packet>(packets),packet_frames,Channels,
            false,2,started,filling,filled,input.data(),input.size()/Channels,[&](Packet& p,uint32_t count) {
                CHECK(!p.queued && count==packet_frames);
                const unsigned slot=static_cast<unsigned>(&p-packets.data());
                attempt_slots.push_back(slot);
                if (reject_next) {
                    reject_next=false;
                    return false;
                }
                successes.push_back(p.pcm);
                p.done=false;
                if (complete_one_on_retry) {
                    CHECK(packets[1].queued && !packets[1].done);
                    packets[1].done=true;
                    complete_one_on_retry=false;
                }
                return true;
            },[&]{
                ++scans;
                for (auto& p:packets) if (p.queued && p.done) {
                    ++reclaimed;
                    p.queued=false;
                    p.done=false;
                }
            });
    }
};

template<unsigned Channels>
void exercise(bool delayed_slot) {
    using namespace ipa::audio_clock_detail;
    constexpr unsigned a_offset=ring_frames-3, b_offset=ring_frames-6, c_offset=ring_frames-2;
    constexpr unsigned a_number=2, b_number=5, c_number=8;
    const auto pcm_a=independent_expected<Channels>(a_number,a_offset);
    const auto pcm_b=independent_expected<Channels>(b_number,b_offset);
    const auto pcm_c=independent_expected<Channels>(c_number,c_offset);
    CHECK(pcm_a!=pcm_b && pcm_b!=pcm_c && pcm_a!=pcm_c);
    ipa::AudioRingScratch<ring_frames,Channels> scratch;
    std::vector<float> ring(ring_frames*Channels);
    const auto* backing=reinterpret_cast<const uint8_t*>(ring.data());
    std::uintptr_t scratch_address=0;
    Queue<Channels> q;
    Status status;
    const auto epoch=Steady::time_point{}+seconds(17);
    const auto split=epoch+hours{8};
    auto fake=epoch;
    unsigned waits=0,reads=0,now_calls=0;
    const auto read=[&]() -> Status& { ++reads; return status; };
    run_wraps_locked<ring_frames,48000>(true,Epoch{host_epoch,epoch},read,[&](auto deadline) {
        ++waits;
        if (waits==1) {
            CHECK(deadline==epoch+nanoseconds{341333334});
            CHECK(status.events.empty());
            fake=split-nanoseconds{1};
            return false;
        }
        CHECK(waits<=3);
        const size_t step=waits-2;
        CHECK(status.sample_time.writes==step+1 && status.host_time.writes==step+1);
        CHECK(status.events.size()==2*(step+1) &&
              status.events[2*step]=='s' && status.events[2*step+1]=='h');
        CHECK(status.sample_time.value==sample_expected[step] &&
              status.host_time.value==host_epoch+ticks_expected[step]);
        const unsigned flavor=step==0 ? a_number : b_number;
        const auto& expected=step==0 ? pcm_a : pcm_b;
        synthesize<Channels>(ring,flavor);
        const auto input=scratch.read(backing,status.sample_time.value+(step==0 ? a_offset : b_offset),packet_frames);
        CHECK(input.size()==packet_frames*Channels && scratch.capacity()==packet_frames);
        for (size_t i=0;i<input.size();++i) CHECK(input[i]==float(expected[i])/32768.0f);
        if (waits==2) {
            CHECK(deadline==split);
            scratch_address=reinterpret_cast<std::uintptr_t>(input.data());
            const auto r=q.next(input);
            CHECK(r.accepted==packet_frames && r.audible==audible_frames<Channels>(pcm_a) && !r.dropped && !r.refilled);
            CHECK(q.scans==1 && q.reclaimed==1 && q.filling==&q.packets[0] && q.filled==packet_frames);
            CHECK(!q.packets[0].queued && q.packets[0].pcm==pcm_a && q.successes.empty());
            fake=split;
            return false;
        }
        CHECK(deadline==split+nanoseconds{341333334});
        CHECK(reinterpret_cast<std::uintptr_t>(input.data())==scratch_address && q.filling==&q.packets[0] && q.filling->pcm==pcm_a);
        q.complete_one_on_retry=!delayed_slot;
        const auto r=q.next(input);
        CHECK(!r.refilled && q.scans==2 && !q.filling && !q.successes.empty() && q.successes[0]==pcm_a);
        scratch.reset();
        CHECK(scratch.capacity()==0 && q.packets[0].pcm==pcm_a && q.packets[0].queued);
        if (!delayed_slot) {
            CHECK(r.accepted==packet_frames && r.audible==audible_frames<Channels>(pcm_b) && !r.dropped && q.reclaimed==2);
            CHECK(q.successes.size()==2 && q.successes[1]==pcm_b && q.packets[1].pcm==pcm_b);
            CHECK((q.attempt_slots==std::vector<unsigned>{0,0,1}));
        } else {
            CHECK(!r.accepted && !r.audible && r.dropped==packet_frames && q.reclaimed==1 && q.successes.size()==1);
            CHECK((q.attempt_slots==std::vector<unsigned>{0,0}));
            q.packets[1].done=true;
            synthesize<Channels>(ring,c_number);
            const auto c=scratch.read(backing,status.sample_time.value+c_offset,packet_frames);
            const auto recovered=q.next(c);
            CHECK(recovered.accepted==packet_frames && recovered.audible==audible_frames<Channels>(pcm_c) &&
                  !recovered.dropped && !recovered.refilled && q.scans==3);
            CHECK(q.successes.size()==2 && q.successes[1]==pcm_c && q.successes[1]!=pcm_b);
            CHECK((q.attempt_slots==std::vector<unsigned>{0,0,1}));
        }
        return true; // At the next deadline, stop without asking now or publishing.
    },[&]{ ++now_calls; return fake; });
    CHECK(waits==3 && reads==1 && now_calls==2);
    CHECK(status.sample_time.writes==2 && status.host_time.writes==2 && status.seed==19);
    CHECK(status.hal_read==133 && status.hal_written==190);
    std::printf("channels=%u policy=%s phase=84374,84375 stores=2 reclaimed=%u scans=%u owned_pcm=exact\n",
                Channels,delayed_slot ? "completion-late" : "completion-during-retry",q.reclaimed,q.scans);
}

int main(int argc,char** argv) {
    if constexpr (!std::is_same_v<ipa::audio_clock_detail::Steady::duration,std::chrono::nanoseconds>) {
        std::fputs("The synthetic composition fixture requires a nanosecond steady clock.\n",stderr);
        return 3;
    }
    const bool scalar=argc==2 && std::strcmp(argv[1],"--expect-scalar")==0;
    if (argc!=1 && !scalar) return 2;
    const bool vector=ipa::audio_pcm_detail::uses_vector(packet_frames,1);
    CHECK(vector==ipa::audio_pcm_detail::uses_vector(packet_frames,2) && vector!=scalar);
    for (const bool delayed:{false,true}) {
        exercise<1>(delayed);
        exercise<2>(delayed);
    }
    std::printf("Audio composition: four synthetic phase-ring-PCM cases verified; %s conversion\n",vector?"SSE2":"scalar");
    return 0;
}
