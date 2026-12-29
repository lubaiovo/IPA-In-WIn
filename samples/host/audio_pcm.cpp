#include "audio_pcm16.h"
#include "audio_pcm_partitions.h"
#include "audio_packets.h"
#include "audio_ring.h"
#include "audio_clock.h"
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#ifdef IPA_AUDIO_PCM_TEST_FENV
#include <cfenv>
#include <float.h>
#endif
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <vector>

namespace {
constexpr float lsb=1.f/32768.f;
constexpr int16_t marker=0x5a5a;
constexpr std::array<float,20> golden{
    0.f,-0.f,lsb,-lsb,lsb/2,-lsb/2,0.5f,-0.5f,1.f,-1.f,1.25f,-1.25f,
    32767.f/32768.f,-32767.f/32768.f,std::numeric_limits<float>::infinity(),
    -std::numeric_limits<float>::infinity(),std::numeric_limits<float>::quiet_NaN(),
    std::numeric_limits<float>::denorm_min(),std::numeric_limits<float>::max(),std::numeric_limits<float>::lowest()
};
constexpr std::array<int16_t,golden.size()> expect{
    0,0,1,-1,0,0,16384,-16384,32767,-32768,32767,-32768,32767,-32767,0,0,0,0,32767,-32768
};
int16_t oracle(float sample) {
    if (!std::isfinite(sample)) return 0;
    const double value=double(sample)*32768.0;
    if (value<=-32768.0) return -32768;
    if (value>=32767.0) return 32767;
    return int16_t(std::trunc(value));
}
std::vector<float> signals(std::size_t count, bool raw) {
    std::vector<float> samples(count);
    uint32_t seed=0xa3802167;
    for (std::size_t i=0;i<count;++i) {
        seed=1664525u*seed+1013904223u;
        if (raw && i%5==0) samples[i]=std::bit_cast<float>(seed);
        else if (i%103==0) samples[i]=golden[(i/103)%golden.size()];
        else if (i%13==0 || (i>=249 && i%250<=4)) samples[i]=0;
        else samples[i] = float(int(seed>>16)-32768)*lsb;
    }
    return samples;
}

bool near_pcm16_cutoffs() {
    constexpr float high=32767.f/32768.f;
    const std::array src{
        std::nextafter(high,0.f),high,std::nextafter(high,1.f),
        std::nextafter(-1.f,0.f),-1.f,std::nextafter(-1.f,-2.f),
        std::nextafter(lsb,0.f),lsb,std::nextafter(lsb,1.f),
        std::nextafter(-lsb,0.f),-lsb,std::nextafter(-lsb,-1.f)
    };
    constexpr std::array<int16_t,12> exact{32766,32767,32767,-32767,-32768,-32768,0,1,1,0,-1,-1};
    static_assert(src.size()==exact.size());
    unsigned cases=0;
    for (const unsigned channels:{1u,2u}) {
        const unsigned block=8/channels;
        const unsigned frames=block+1; // Complete vector-sized block and one scalar tail.
        for (const bool mute:{false,true}) {
            for (const bool tail:{false,true}) {
                for (unsigned k=0;k<src.size();++k) {
                    std::array<float,12> input{};
                    std::array<int16_t,12> output;
                    output.fill(marker);
                    constexpr unsigned offset=1;
                    const unsigned frame=tail ? block : k%block;
                    const unsigned at=offset+frame*channels+k%channels;
                    input[at]=src[k];
                    const auto audible=ipa::audio_pcm16(input.data()+offset,output.data()+offset,frames,channels,mute);
                    if (audible!=(exact[k]!=0)) return false;
                    for (unsigned i=0;i<output.size();++i) {
                        const bool guard=i<offset || i>=offset+frames*channels;
                        const auto expected=guard ? marker : !mute && i==at ? exact[k] : int16_t(0);
                        if (output[i]!=expected) return false;
                    }
                    ++cases;
                }
            }
        }
    }
    return cases==96;
}

int verify() {
    if (!near_pcm16_cutoffs()) return 52;
    std::array<int16_t,golden.size()> neutral{};
    if (ipa::audio_pcm16(golden.data(),neutral.data(),golden.size(),1,false)!=12 || neutral!=expect) return 1;
    std::array<float,8> stereo{0,0,0,lsb,-lsb,0,lsb/2,-lsb/2};
    std::array<int16_t,8> muted{};
    muted.fill(marker);
    if (ipa::audio_pcm16(stereo.data(),muted.data(),4,2,true)!=2 ||
        muted!=std::array<int16_t,8>{}) return 2;
    constexpr std::array<std::size_t,19> lengths{0,1,2,3,4,5,7,8,9,15,16,17,31,36,127,257,480,4096,4097};
    unsigned layouts=0;
    for (const bool raw:{false,true})
        for (const bool mute:{false,true})
            for (const unsigned channels:{1u,2u})
                for (const std::size_t frames:lengths)
                    for (const std::size_t offset:{0u,1u,2u,3u}) {
                        const auto count=frames*channels;
                        const auto input=signals(count+offset+8,raw);
                        std::vector<int16_t> output(count+offset+8,marker);
                        const auto observed=ipa::audio_pcm16(input.data()+offset,output.data()+offset,frames,channels,mute);
                        uint64_t want=0;
                        for (std::size_t f=0;f<frames;++f) {
                            bool heard=false;
                            for (unsigned c=0;c<channels;++c) {
                                const auto at=offset+f*channels+c;
                                const auto sample=oracle(input[at]);
                                if (output[at]!=(mute ? 0 : sample)) return 3;
                                heard|=sample!=0;
                            }
                            want+=heard;
                        }
                        if (observed!=want) return 4;
                        for (std::size_t i=0;i<output.size();++i)
                            if ((i<offset || i>=offset+count) && output[i]!=marker) return 5;
                        ++layouts;
                    }
    std::puts("[offline-pcm-boundaries] 96 exact cases; saturating neighbors, mute, silence and guards");
    std::printf("Offline PCM16 path: %s\n",ipa::audio_pcm_detail::uses_vector(48,2) ? "SSE2" : "scalar");
    std::printf("Offline PCM16: golden boundaries, muted stereo and %u layouts verified\n",layouts);
    return layouts==2*2*2*19*4 ? 0 : 6;
}

#ifdef IPA_AUDIO_PCM_TEST_FENV
int observe_pcm_range_flags() {
    std::fenv_t saved{};
    if (std::fegetenv(&saved)!=0) return 60;
    const auto observe=[](const float* input,int16_t* output,unsigned frames,unsigned channels,
                          bool muted,bool use_default,uint64_t& heard) {
        if (std::feclearexcept(FE_ALL_EXCEPT)!=0) return -1;
        heard=use_default ? ipa::audio_pcm16(input,output,frames,channels,muted)
                          : ipa::audio_pcm_detail::scalar(input,output,frames,channels,muted);
        return std::fetestexcept(FE_OVERFLOW);
    };
    // Volatile source reads keep this an executed conversion in the child,
    // not a constant-folded arithmetic expression in the test.
    volatile float extreme=(std::numeric_limits<float>::max)();
    const std::array<float,2> normal{.75f,-.75f}, maximum{extreme,-extreme};
    std::array<float,8> wide{};
    for (size_t i=0;i<wide.size();++i) wide[i]=maximum[i&1];
    std::array<int16_t,2> out_normal{},out_max{},out_muted{};
    std::array<int16_t,8> out_wide{};
    uint64_t n=0,m=0,muted=0,w=0;
    const int normal_flags=observe(normal.data(),out_normal.data(),2,1,false,false,n);
    const int scalar_flags=observe(maximum.data(),out_max.data(),2,1,false,false,m);
    const int muted_flags=observe(maximum.data(),out_muted.data(),1,2,true,false,muted);
    const bool vector=ipa::audio_pcm_detail::uses_vector(wide.size(),1);
    const int wide_flags=observe(wide.data(),out_wide.data(),8,1,false,true,w);
    if (std::fesetenv(&saved)!=0 || normal_flags!=0 || scalar_flags<0 || muted_flags<0 || wide_flags<0)
        return 61;
    if (n!=2 || m!=2 || muted!=1 || w!=8 || out_normal!=std::array<int16_t,2>{24576,-24576} ||
        out_max!=std::array<int16_t,2>{32767,-32768} || out_muted!=std::array<int16_t,2>{0,0})
        return 62;
    for (size_t i=0;i<out_wide.size();++i)
        if (out_wide[i]!=out_max[i&1]) return 63;
    std::printf("[offline-pcm-fenv] finite_extremes scalar_overflow=%u muted_overflow=%u wide_overflow=%u backend=%s numeric=equal controls=ok\n",
                unsigned(scalar_flags!=0),unsigned(muted_flags!=0),unsigned(wide_flags!=0),vector?"SSE2":"scalar");
    std::puts("Offline PCM16 range flags: process-local CPU observation");
    return 0;
}
#endif


#ifdef IPA_AUDIO_PCM_TEST_FENV
int observe_pcm_nonfinite_flags() {
#if !defined(_MSC_VER)
    return 64; // This status-control fixture is specific to the Windows CRT.
#else
    unsigned mask=0;
    if (_controlfp_s(&mask,0,0)!=0 || !(mask&_EM_INVALID) || !(mask&_EM_OVERFLOW)) return 64;
    struct Preserve {
        std::fenv_t saved{};
        bool active=false;
        ~Preserve() { if (active) (void)std::fesetenv(&saved); }
        bool finish() noexcept {
            if (std::fesetenv(&saved)!=0) return false;
            active=false;
            return true;
        }
    } env;
    if (std::fegetenv(&env.saved)!=0) return 65;
    env.active=true;
    if (std::feclearexcept(FE_ALL_EXCEPT)!=0 ||
        std::feraiseexcept(FE_INVALID)!=0 || !std::fetestexcept(FE_INVALID))
        return 66; // Status bit must be observable with the default masked control state.

    constexpr uint32_t encodings[]{0x7f800000,0xff800000,0x7fc00001,0xffc00001,0x7f800001,0xff800001};
    std::array<float,8> wide{};
    for (size_t i=0;i<6;++i) {
        volatile uint32_t original=encodings[i];
        wide[i]=std::bit_cast<float>(uint32_t(original));
        if (std::bit_cast<uint32_t>(wide[i])!=encodings[i]) return 67;
    }
    wide[6]=lsb; wide[7]=-lsb;
    std::array<int,3> flags{};
    for (size_t i=0;i<flags.size();++i) {
        std::array<int16_t,2> out{marker,marker};
        if (std::feclearexcept(FE_ALL_EXCEPT)!=0) return 68;
        const auto count=ipa::audio_pcm_detail::scalar(wide.data()+2*i,out.data(),2,1,false);
        flags[i]=std::fetestexcept(FE_INVALID);
        if (count!=0 || out!=std::array<int16_t,2>{} ||
            std::bit_cast<uint32_t>(wide[2*i])!=encodings[2*i] ||
            std::bit_cast<uint32_t>(wide[2*i+1])!=encodings[2*i+1]) return 69;
    }
    const bool vector=ipa::audio_pcm_detail::uses_vector(8,1);
    std::array<int16_t,8> output{};
    if (std::feclearexcept(FE_ALL_EXCEPT)!=0) return 70;
    const auto count=ipa::audio_pcm16(wide.data(),output.data(),8,1,false);
    const auto hard=std::fetestexcept(FE_INVALID);
    if (!env.finish() || count!=2 || output!=std::array<int16_t,8>{0,0,0,0,0,0,1,-1})
        return 71;
    std::printf("[offline-pcm-nonfinite] inf_invalid=%u quiet_nan_invalid=%u signaling_nan_invalid=%u wide_invalid=%u backend=%s bytes=exact\n",
                unsigned(flags[0]!=0),unsigned(flags[1]!=0),unsigned(flags[2]!=0),unsigned(hard!=0),
                vector?"SSE2":"scalar");
    std::puts("Offline PCM16 nonfinite status: isolated masked CPU observation");
    return 0;
#endif
}
#endif

struct QueueModel {
    struct Slot { bool queued=false,done=false; std::vector<int16_t> pcm; };
    static constexpr unsigned frames=4;
    const unsigned channels;
    const bool mute;
    unsigned attempts=0, fail_at=0, complete_at=0, done_mask_on_write=0;
    unsigned rescans=0, reclaimed=0;
    bool started=false;
    Slot* filling=nullptr;
    uint32_t filled=0;
    std::array<Slot,5> slots;
    std::vector<std::vector<int16_t>> copies;
    explicit QueueModel(unsigned count=2,bool muted=false):channels(count),mute(muted) {
        for (auto& packet:slots) packet.pcm.assign(frames*channels,marker);
    }
    ipa::audio_packet_detail::Submission put(unsigned count,float sample) {
        const std::vector<float> source(count*channels,sample);
        return put(source);
    }
    ipa::audio_packet_detail::Submission put(std::span<const float> source) {
        return ipa::audio_packet_detail::submit(std::span<Slot>(slots),frames,channels,mute,2,started,
            filling,filled,source.data(),source.size()/channels,[&](Slot& packet,uint32_t bytes_frames) {
                if (++attempts==fail_at) return false;
                if (packet.queued || bytes_frames!=frames) return false;
                packet.done=false;
                copies.push_back(packet.pcm);
                if (attempts==complete_at) {
                    for (size_t i=0;i<slots.size();++i)
                        if (done_mask_on_write & (1u<<i)) slots[i].done=true;
                }
                return true;
            },[&] {
                ++rescans;
                for (auto& packet:slots)
                    if (packet.queued && packet.done) { ++reclaimed; packet.queued=false; }
            });
    }
    bool uniform(std::size_t n,int16_t sample) const {
        return n<copies.size() && std::all_of(copies[n].begin(),copies[n].end(),[=](int16_t v){return v==sample;});
    }
    void drain() { for (auto& x:slots) x.queued=false; }
};
int verify_queue() {
    using S=ipa::audio_packet_detail::Submission;
    const auto equal=[](S x,S y) { return x.accepted==y.accepted && x.audible==y.audible &&
                                         x.dropped==y.dropped && x.refilled==y.refilled; };
    {
        QueueModel q;
        if (!equal(q.put(0,0),{}) || q.attempts) return 8;
        if (!equal(q.put(3,0.5f),{3,3,0,false}) || q.filled!=3 || q.copies.size()!=2 ||
            !q.uniform(0,0) || !q.uniform(1,0)) return 9;
        if (!equal(q.put(1,-0.5f),{1,1,0,false}) || q.filling || q.copies.size()!=3 ||
            q.copies[2]!=std::vector<int16_t>{16384,16384,16384,16384,16384,16384,-16384,-16384}) return 10;
        if (!equal(q.put(2,-0.25f),{2,2,0,false}) || q.filled!=2 ||
            !equal(q.put(2,-0.25f),{2,2,0,false}) || !q.uniform(3,-8192)) return 11;
        q.drain();
        if (!equal(q.put(4,0.25f),{4,4,0,true}) || !q.uniform(4,0) || !q.uniform(5,0) || !q.uniform(6,8192)) return 12;
    }
    {
        QueueModel q(1,true);
        if (!equal(q.put(17,1),{12,12,5,false}) || q.copies.size()!=5 || q.filling) return 13;
        for (unsigned n=0;n<5;++n) if (!q.uniform(n,0)) return 14;
    }
    for (const unsigned failing:{1u,2u}) {
        QueueModel q;
        q.fail_at=failing; // The Windows writer is not called: reject simulated preroll.
        if (!equal(q.put(7,0.25f),{0,0,7,false}) || q.copies.size()!=failing-1 || q.filling || q.started) return 15;
        if (!equal(q.put(4,0.25f),{4,4,0,false}) || !q.started || !q.uniform(q.copies.size()-1,8192)) return 16;
    }
    {
        QueueModel q;
        q.fail_at=3;
        if (!equal(q.put(7,0.5f),{4,4,3,false}) || !q.filling || q.filled!=4 || q.copies.size()!=2 || q.started) return 17;
        if (!equal(q.put(4,-0.5f),{4,4,0,false}) || q.copies.size()!=4 || q.filling ||
            !q.uniform(2,16384) || !q.uniform(3,-16384)) return 18;
    }
    std::puts("Offline audio packets: 5 scenarios including preroll failure, drops, retry and ordering verified");
    return 0;
}

int verify_queue_resumes() {
    using S=ipa::audio_packet_detail::Submission;
    const auto equal=[](S x,S y) { return x.accepted==y.accepted && x.audible==y.audible &&
                                         x.dropped==y.dropped && x.refilled==y.refilled; };
    {
        QueueModel q;
        if (!equal(q.put(6,0.5f),{6,6,0,false}) || q.filled!=2 || q.copies.size()!=3) return 19;
        q.drain();
        // The driver queue is empty but the caller still has a partial buffer.
        // It resumes only on success, without inserting any extra silence.
        if (!equal(q.put(1,0.25f),{1,1,0,false}) || q.copies.size()!=3) return 20;
        if (!equal(q.put(1,-0.25f),{1,1,0,true}) || q.copies.size()!=4 ||
            q.copies.back()!=std::vector<int16_t>{16384,16384,16384,16384,8192,8192,-8192,-8192}) return 21;
    }
    {
        QueueModel q;
        if (!equal(q.put(4,-0.5f),{4,4,0,false})) return 22;
        q.drain();
        q.fail_at=q.attempts+1;
        if (!equal(q.put(2,0.25f),{0,0,2,false}) || q.copies.size()!=3) return 23;
        if (!equal(q.put(4,0.25f),{4,4,0,true}) || q.copies.size()!=6 || !q.uniform(5,8192)) return 24;
    }
    {
        QueueModel q;
        if (!equal(q.put(6,0.5f),{6,6,0,false}) || q.copies.size()!=3) return 25;
        q.drain();
        q.fail_at=q.attempts+1;
        if (!equal(q.put(2,-0.5f),{2,2,0,false}) || !q.filling || q.filled!=4 || q.copies.size()!=3) return 26;
        if (!equal(q.put(1,0.25f),{1,1,0,true}) || q.copies.size()!=4 || q.filled!=1 ||
            q.copies.back()!=std::vector<int16_t>{16384,16384,16384,16384,-16384,-16384,-16384,-16384}) return 27;
    }
    std::puts("Offline audio resumes: 3 scenarios with successful restart and unchanged packet order verified");
    return 0;
}


int verify_queue_recollect() {
    using S=ipa::audio_packet_detail::Submission;
    const auto equal=[](S x,S y) { return x.accepted==y.accepted && x.audible==y.audible &&
                                         x.dropped==y.dropped && x.refilled==y.refilled; };
    constexpr std::array<float,8> source{.5f,.5f,.5f,.5f,-.25f,-.25f,-.25f,-.25f};
    const auto nearly_full=[](QueueModel& q) {
        q.started=true;
        for (size_t i=0;i+1<q.slots.size();++i) q.slots[i].queued=true;
    };
    {
        QueueModel q(1);
        nearly_full(q);
        q.complete_at=1; q.done_mask_on_write=1u<<1;
        if (!equal(q.put(source),{8,8,0,false}) || q.rescans!=1 || q.reclaimed!=1 ||
            q.attempts!=2 || q.copies.size()!=2 || q.filling ||
            !q.uniform(0,16384) || !q.uniform(1,-8192) || !q.slots[1].queued || q.slots[1].done) return 40;
        std::puts("[offline-recollect] late completion accepted=8 dropped=0 extra_scans=1 refill=0");
    }
    {
        QueueModel q(1);
        nearly_full(q);
        if (!equal(q.put(source),{4,4,4,false}) || q.rescans!=1 || q.reclaimed ||
            q.attempts!=1 || q.copies.size()!=1 || q.filling || !q.uniform(0,16384)) return 41;
        // Starting a new submit with every slot genuinely occupied must
        // still stop after one sweep, adding no fake successes.
        if (!equal(q.put(2,.25f),{0,0,2,false}) || q.rescans!=2 || q.reclaimed || q.attempts!=1) return 42;
        std::puts("[offline-recollect] no completion accepted=4 dropped=4 extra_scans=1 refill=0");
    }
    {
        QueueModel q(1);
        nearly_full(q);
        q.complete_at=1; q.done_mask_on_write=(1u<<q.slots.size())-1;
        if (!equal(q.put(source),{8,8,0,true}) || q.rescans!=1 || q.reclaimed!=q.slots.size() ||
            q.attempts!=4 || q.copies.size()!=4 || !q.uniform(0,16384) ||
            !q.uniform(1,0) || !q.uniform(2,0) || !q.uniform(3,-8192)) return 43;
        std::puts("[offline-recollect] rebuilt empty queue accepted=8 dropped=0 extra_scans=1 refill=1");
    }
    {
        QueueModel q(1);
        nearly_full(q);
        q.fail_at=1;
        if (!equal(q.put(source),{4,4,4,false}) || q.rescans || q.reclaimed ||
            q.attempts!=1 || !q.copies.empty() || q.filling!=&q.slots.back() || q.filled!=4 || q.filling->queued) return 44;
        q.fail_at=2;
        if (!equal(q.put(4,-.25f),{0,0,4,false}) || q.rescans || q.reclaimed ||
            q.attempts!=2 || !q.copies.empty() || q.filling!=&q.slots.back() || q.filled!=4 || q.filling->queued) return 45;
        q.complete_at=3; q.done_mask_on_write=1u<<2;
        if (!equal(q.put(4,-.25f),{4,4,0,false}) || q.rescans!=1 || q.reclaimed!=1 ||
            q.attempts!=4 || q.copies.size()!=2 || q.filling ||
            !q.uniform(0,16384) || !q.uniform(1,-8192)) return 46;
        std::puts("[offline-recollect] rejected packet retained; repeated rejection no scan; accepted before new");
    }
    {
        QueueModel q(1);
        nearly_full(q);
        q.complete_at=1; q.done_mask_on_write=(1u<<q.slots.size())-1;
        q.fail_at=2; // First preroll attempt, after the bounded sweep freed all slots.
        if (!equal(q.put(source),{4,4,4,false}) || q.attempts!=2 || q.rescans!=1 ||
            q.reclaimed!=q.slots.size() || q.copies.size()!=1 || q.filling ||
            !q.uniform(0,16384) ||
            std::any_of(q.slots.begin(),q.slots.end(),[](const auto& slot){return slot.queued;}))
            return 56;
        if (!equal(q.put(4,.375f),{4,4,0,true}) || q.attempts!=5 || q.rescans!=1 ||
            q.reclaimed!=q.slots.size() || q.copies.size()!=4 || q.filling ||
            !q.uniform(0,16384) || !q.uniform(1,0) || !q.uniform(2,0) || !q.uniform(3,12288))
            return 57;
        std::puts("[offline-recollect] first refill rejected; accepted=4 dropped=4 refill=0; next accepted=4 refill=1");
    }
    {
        QueueModel q;
        // Fill with real model writes, then retire earlier preroll so O in slot
        // 2 is the oldest queued packet, not an artificial out-of-order DONE.
        if (!equal(q.put(4,.5f),{4,4,0,false}) || q.attempts!=3 || !q.uniform(2,16384)) return 47;
        q.complete_at=4; q.done_mask_on_write=0b00011;
        if (!equal(q.put(16,.25f),{16,16,0,false}) || q.attempts!=7 || q.rescans!=1 ||
            q.reclaimed!=2 || q.copies.size()!=7 || q.filling ||
            !std::all_of(q.slots.begin(),q.slots.end(),[](const auto& slot){return slot.queued && !slot.done;}))
            return 48;

        ipa::AudioRingScratch<8,2> scratch;
        std::array<float,16> ring{};
        for (unsigned f=0;f<8;++f) {
            ring[2*f]=float(f+1)*lsb;
            ring[2*f+1]=float(f+101)*lsb;
        }
        const auto* ring_bytes=reinterpret_cast<const uint8_t*>(ring.data());
        const auto a=scratch.read(ring_bytes,6,4);
        const std::vector<int16_t> want_a{7,107,8,108,1,101,2,102}, want_b{3,103,4,104,5,105,6,106};
        q.slots[2].done=true;
        q.fail_at=8;
        if (a.size()!=8 || !equal(q.put(a),{4,4,0,false}) ||
            q.attempts!=8 || q.rescans!=2 || q.reclaimed!=3 || q.copies.size()!=7 ||
            q.filling!=&q.slots[2] || q.filled!=4 || q.filling->queued ||
            !q.filling->done || q.filling->pcm!=want_a) return 49;

        const auto b=scratch.read(ring_bytes,10,4); // Overwrites the very same scratch storage.
        if (b.size()!=8 || b.data()!=a.data() || scratch.capacity()!=4 ||
            q.filling->pcm!=want_a) return 50;
        q.complete_at=9; q.done_mask_on_write=1u<<3;
        if (!equal(q.put(b),{4,4,0,false}) || q.attempts!=10 || q.rescans!=3 ||
            q.reclaimed!=4 || q.copies.size()!=9 || q.filling || !q.uniform(2,16384) ||
            q.copies[7]!=want_a || q.copies[8]!=want_b ||
            !q.slots[2].queued || q.slots[2].done || q.slots[2].pcm!=want_a ||
            !q.slots[3].queued || q.slots[3].done || q.slots[3].pcm!=want_b) return 51;
        std::puts("[offline-recollect] wrapped scratch reused; O/A/B ordered, accepted=4/4 dropped=0/0 extra_scans=1/1");
    }
    std::puts("Offline audio recollect: 6 scenarios; one bounded sweep and unchanged retry order verified");
    return 0;
}

constexpr unsigned burst_ring_frames=16384, burst_channels=2;
using BurstRing=ipa::AudioRingScratch<burst_ring_frames,burst_channels>;
std::vector<float> ring_fixture() {
    std::vector<float> data(burst_ring_frames*burst_channels);
    for (std::size_t i=0;i<data.size();++i)
        data[i]=float(int(i)-10000)*lsb;
    return data;
}

bool ring_rejections_preserve_scratch() {
    using Small=ipa::AudioRingScratch<8,2>;
    Small scratch;
    // On purpose the owned array is physically larger than the declared
    // eight-frame ring. Even a regression won't require an invalid pointer
    // or length outside the owned fixture to exercise the rejection.
    std::array<float,24> backing{};
    for (size_t i=0;i<backing.size();++i) backing[i]=float(i+1)*lsb;
    const auto* ring=reinterpret_cast<const uint8_t*>(backing.data());
    const auto same_cycle=[&](std::span<const float> copy,size_t start,size_t frames) {
        if (copy.size()!=frames*2) return false;
        for (size_t f=0;f<frames;++f)
            for (size_t ch=0;ch<2;++ch)
                if (copy[f*2+ch]!=backing[((start+f)%8)*2+ch]) return false;
        return true;
    };
    const auto initial=scratch.read(ring,6,4);
    if (scratch.capacity()!=4 || !same_cycle(initial,6,4)) return false;
    const auto address=reinterpret_cast<uintptr_t>(initial.data());
    if (!scratch.read(nullptr,0,0).empty() || scratch.capacity()!=4) return false;
    constexpr float guard=.625f;
    std::array<float,22> output{};
    output.fill(guard);
    const auto original=output;
    Small::read_into(nullptr,0,0,output.data()+1);
    if (output!=original) return false;
    bool rejected=false;
    try { (void)scratch.read(ring,6,9); }
    catch (const std::invalid_argument&) { rejected=true; }
    if (!rejected || scratch.capacity()!=4) return false;
    // Don't access the earlier span after the invalid attempt. Obtain a
    // current one and compare the address value and sample contents.
    const auto again=scratch.read(ring,6,4);
    if (reinterpret_cast<uintptr_t>(again.data())!=address || !same_cycle(again,6,4)) return false;

    rejected=false;
    try { Small::read_into(ring,6,9,output.data()+1); }
    catch (const std::invalid_argument&) { rejected=true; }
    if (!rejected || output!=original) return false;
    Small::read_into(ring,UINT64_MAX,2,output.data()+1);
    if (!same_cycle(std::span<const float>(output.data()+1,4),7,2) || output.front()!=guard ||
        !std::all_of(output.begin()+5,output.end(),[=](float f){ return f==guard; })) return false;
    const auto grown=scratch.read(ring,3,6);
    if (scratch.capacity()!=8 || !same_cycle(grown,3,6)) return false;
    scratch.reset();
    if (scratch.capacity()!=0) return false;
    std::puts("[offline-ring-rejection] zero=2 oversized=2 retained=1 wrapped=1 grown=1 guards=ok");
    return true;
}

int verify_ring_cycle() {
    const auto input=ring_fixture();
    const auto* bytes=reinterpret_cast<const uint8_t*>(input.data());
    BurstRing scratch;
    if (!scratch.read(bytes,0,0).empty() || scratch.capacity()) return 28;
    struct Cycle { uint64_t start; unsigned frames; std::size_t owner_capacity; };
    constexpr Cycle seq[]{
        {100,480,512},{burst_ring_frames-17,4096,4096},{12,21,4096},
        {UINT64_MAX-8,4096,4096},{burst_ring_frames-1,1,4096},
        {1,burst_ring_frames,burst_ring_frames},{0,17,burst_ring_frames}
    };
    const float* last=nullptr;
    std::size_t old_capacity=0,checked=0;
    for (const auto& step:seq) {
        const auto samples=scratch.read(bytes,step.start,step.frames);
        if (samples.size()!=step.frames*burst_channels || scratch.capacity()!=step.owner_capacity) return 29;
        if (last && old_capacity==scratch.capacity() && last!=samples.data()) return 30;
        const std::size_t at=std::size_t(step.start%burst_ring_frames);
        for (std::size_t f=0;f<step.frames;++f)
            for (unsigned ch=0;ch<burst_channels;++ch,++checked)
                if (samples[f*burst_channels+ch]!=input[((at+f)%burst_ring_frames)*burst_channels+ch]) return 31;
        old_capacity=scratch.capacity();
        last=samples.data();
    }
    scratch.reset();
    if (scratch.capacity()!=0 || scratch.read(bytes,0,1).size()!=2 || scratch.capacity()!=1 ||
        input!=ring_fixture()) return 32;
    if (!ring_rejections_preserve_scratch()) return 72;
    std::printf("Offline audio ring: 7 cycles, %zu PCM source samples, reuse and reset verified\n",checked);
    return checked==50190 ? 0 : 33;
}
int benchmark_ring() {
    using clock=std::chrono::steady_clock;
    const auto input=ring_fixture();
    const auto* source=reinterpret_cast<const uint8_t*>(input.data());
    std::puts("frames,wrap,trial,mode,repetitions,us_per_cycle,digest");
    for (const unsigned frames:{128u,480u,4096u,burst_ring_frames}) {
        const unsigned repetitions=800000u/frames;
        BurstRing scratch;
        for (const bool wrap:{false,true}) {
            const uint64_t at=wrap ? burst_ring_frames-frames/4 : 0;
            (void)scratch.read(source,at,frames);
            for (unsigned trial=0;trial<6;++trial) {
                for (unsigned order=0;order<2;++order) {
                    const bool fresh=((trial+order)&1)==0;
                    double digest=0;
                    const auto start=clock::now();
                    for (unsigned i=0;i<repetitions;++i) {
                        const auto offset=(i+trial)%(frames*burst_channels);
                        const auto stamp=at+uint64_t(i)*burst_ring_frames;
                        if (fresh) {
                            std::vector<float> copy(frames*burst_channels);
                            BurstRing::read_into(source,stamp,frames,copy.data());
                            digest+=copy[offset];
                        } else {
                            const auto copy=scratch.read(source,stamp,frames);
                            digest+=copy[offset];
                        }
                    }
                    const double us=std::chrono::duration<double,std::micro>(clock::now()-start).count();
                    std::printf("%u,%u,%u,%s,%u,%.4f,%.6f\n",frames,unsigned(wrap),trial,
                        fresh ? "fresh" : "reuse",repetitions,us/repetitions,digest);
                }
            }
        }
    }
    return 0;
}




constexpr auto fake_audio_wrap_deadline(uint64_t wrap) {
    using namespace std::chrono;
    if constexpr (std::is_same_v<ipa::audio_clock_detail::Steady::duration,nanoseconds>) {
        // Independent reference values for 16,384 frames at 48 kHz.
        constexpr std::array<uint64_t,3> remainder{0,341333334,682666667};
        return nanoseconds{(wrap/3)*1'024'000'000+remainder[wrap%3]};
    }
    return nanoseconds{wrap*341333333};
}

int verify_audio_clock_catchup(bool standalone=false) {
    using namespace ipa::audio_clock_detail;
    using namespace std::chrono;
    constexpr unsigned ring=16384,rate=48000;
    constexpr uint64_t ticks_per_ring=8192000,latest=84375;
    const Epoch epoch{920000,Steady::time_point{}+seconds{11}};
    const auto late=epoch.steady+hours{8}+milliseconds{1};
    struct Word {
        uint64_t value;
        unsigned writes=0;
        std::memory_order last=std::memory_order_seq_cst;
        void store(uint64_t v,std::memory_order order) noexcept { value=v; ++writes; last=order; }
    };
    struct Recorder { Word sample_time,host_time; uint64_t seed,hal_read,hal_written; };
    Recorder status{{0},{epoch.host_ticks},7,11,12};
    unsigned reads=0,waits=0,now_reads=0,expired_waits=0;
    auto steady=epoch.steady;
    bool correct=true;
    const auto read=[&]() -> Recorder& { ++reads; return status; };
    const auto now=[&] { ++now_reads; return steady; };
    run_wraps_locked<ring,rate>(true,epoch,read,[&](auto deadline) {
        ++waits;
        if (waits==1) {
            correct &= deadline==epoch.steady+fake_audio_wrap_deadline(1) && !status.host_time.writes && !status.sample_time.writes;
            steady=late;
        }
        if (deadline<=steady && waits<=2) { ++expired_waits; return false; }
        correct &= deadline>steady && deadline==epoch.steady+fake_audio_wrap_deadline(latest+1);
        return true;
    },now);
    if (!correct || reads!=1 || waits!=2 || expired_waits!=1 || now_reads!=1 || status.sample_time.writes!=1 ||
        status.host_time.writes!=1 || status.sample_time.value!=latest*ring ||
        status.host_time.value!=epoch.host_ticks+latest*ticks_per_ring ||
        status.sample_time.last!=std::memory_order_relaxed || status.host_time.last!=std::memory_order_release)
        return 53;
    unsigned stopped_waits=0;
    run_wraps_locked<ring,rate>(true,epoch,read,[&](auto) { ++stopped_waits; return true; },now);
    if (reads!=2 || stopped_waits!=1 || now_reads!=1 || status.sample_time.writes!=1 ||
        status.host_time.writes!=1 || status.sample_time.value!=latest*ring ||
        status.host_time.value!=epoch.host_ticks+latest*ticks_per_ring ||
        status.seed!=7 || status.hal_read!=11 || status.hal_written!=12)
        return 54;

    constexpr auto second_after_first=fake_audio_wrap_deadline(2)-fake_audio_wrap_deadline(1);
    constexpr auto third_after_first=fake_audio_wrap_deadline(3)-fake_audio_wrap_deadline(1);
    constexpr std::array shifts{-nanoseconds{1},nanoseconds{0},second_after_first-nanoseconds{1},
                                second_after_first,third_after_first+nanoseconds{1}};
    constexpr std::array<uint64_t,5> due{1,1,1,2,3};
    for (size_t k=0;k<shifts.size();++k) {
        Recorder edge{{0},{epoch.host_ticks},7,11,12};
        unsigned visits=0,polls=0;
        const auto first=epoch.steady+fake_audio_wrap_deadline(1);
        auto fake=epoch.steady;
        run_wraps_locked<ring,rate>(true,epoch,[&]() -> Recorder& { return edge; },[&](auto deadline) {
            ++visits;
            if (visits==1 || (k==0 && visits==2)) {
                correct &= deadline==first && !edge.host_time.writes && !edge.sample_time.writes;
                fake=visits==1 ? first+shifts[k] : first;
                return false;
            }
            correct &= deadline==epoch.steady+fake_audio_wrap_deadline(due[k]+1) && deadline>fake;
            return true;
        },[&] { ++polls; return fake; });
        if (!correct || visits!=(k==0 ? 3u : 2u) || polls!=(k==0 ? 2u : 1u) ||
            edge.sample_time.writes!=1 || edge.host_time.writes!=1 ||
            edge.sample_time.value!=due[k]*ring ||
            edge.host_time.value!=epoch.host_ticks+due[k]*ticks_per_ring ||
            edge.seed!=7 || edge.hal_read!=11 || edge.hal_written!=12)
            return 55;
    }
    if constexpr (std::is_same_v<Steady::duration,nanoseconds>) {
        Recorder boundary{{0},{epoch.host_ticks},7,11,12};
        unsigned visits=0, polls=0, accesses=0;
        const auto split=epoch.steady+hours{8};
        auto fake=epoch.steady;
        run_wraps_locked<ring,rate>(true,epoch,[&]() -> Recorder& {
            ++accesses;
            return boundary;
        },[&](auto deadline) {
            ++visits;
            if (visits==1) {
                correct &= deadline==epoch.steady+fake_audio_wrap_deadline(1);
                fake=split-nanoseconds{1};
                return false;
            }
            if (visits==2) {
                correct &= deadline==split && boundary.sample_time.writes==1 &&
                    boundary.host_time.writes==1 && boundary.sample_time.value==(latest-1)*ring &&
                    boundary.host_time.value==epoch.host_ticks+(latest-1)*ticks_per_ring;
                fake=split;
                return false;
            }
            correct &= deadline==epoch.steady+fake_audio_wrap_deadline(latest+1);
            return true;
        },[&] { ++polls; return fake; });
        if (!correct || accesses!=1 || visits!=3 || polls!=2 || boundary.sample_time.writes!=2 ||
            boundary.host_time.writes!=2 || boundary.sample_time.value!=latest*ring ||
            boundary.host_time.value!=epoch.host_ticks+latest*ticks_per_ring ||
            boundary.sample_time.last!=std::memory_order_relaxed ||
            boundary.host_time.last!=std::memory_order_release || boundary.seed!=7 ||
            boundary.hal_read!=11 || boundary.hal_written!=12) return 56;
        std::puts("[offline-clock-phase] 8h-before=84374 8h-edge=84375 stop_no_write=1");
    }
    std::puts("[offline-clock-catchup] waits=2 due_publications=1 latest_wrap=84375 stop_no_write=1 boundaries=5");
    if (standalone) std::puts("Offline audio clock catch-up: schedule, timestamps and stop verified");
    return 0;
}

int verify_audio_clock() {
    using namespace ipa::audio_clock_detail;
    using namespace std::chrono;
    constexpr unsigned ring=16384, rate=48000;
    constexpr uint64_t ticks_per_ring=8192000;
    EngineStatus status{};
    status.sample_time=12; status.host_time=345; status.seed=6;
    status.hal_read=0x1234000056780000ull; status.hal_written=0x8765000043210000ull;
    const auto stamp=[&](uint64_t sample,uint64_t host,uint64_t seed) {
        return status.sample_time==sample && status.host_time==host && status.seed==seed &&
            status.hal_read==0x1234000056780000ull && status.hal_written==0x8765000043210000ull;
    };
    const Epoch stale{10,Steady::time_point{}}, first{920000,Steady::time_point{}+seconds{10}},
        restart{16000000,Steady::time_point{}+seconds{41}};
    Epoch active=stale;
    bool running=false;
    unsigned resets=0;
    const auto reset=[&]() noexcept { ++resets; };
    std::mutex mutex;
    std::lock_guard guard{mutex};

    // On either kind of launcher failure, not even the epoch changes.
    if (try_start_locked(status,active,running,first,[]{
            throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again));
        },reset)!=LaunchResult::NoResources ||
        try_start_locked(status,active,running,first,[]{ throw std::bad_alloc{}; },reset)!=LaunchResult::NoMemory ||
        resets || running || active.host_ticks!=stale.host_ticks || active.steady!=stale.steady ||
        !stamp(12,345,6)) return 20;

    // No worker has executed: the first caller still sees a coherent startup
    // if it reads between start and the worker acquiring the lock.
    const auto defer_worker=[] {};
    if (try_start_locked(status,active,running,first,defer_worker,reset)!=LaunchResult::Started ||
        !running || resets!=1 || !stamp(0,first.host_ticks,7) || active.steady!=first.steady ||
        elapsed_ticks(active,first.host_ticks+48000)!=48000 || elapsed_ticks(active,first.host_ticks-1)) return 21;

    unsigned status_reads=0, waits=0;
    const auto read_status=[&]() -> EngineStatus& { ++status_reads; return status; };
    running=false;
    Steady::time_point on_time=active.steady;
    unsigned clock_reads=0;
    const auto sample_now=[&] { ++clock_reads; return on_time; };
    run_wraps_locked<ring,rate>(running,active,read_status,[&](auto){ ++waits; return true; },sample_now);
    if (status_reads || waits || clock_reads || !stamp(0,first.host_ticks,7)) return 22;

    if (try_start_locked(status,active,running,restart,defer_worker,reset)!=LaunchResult::Started ||
        !running || resets!=2 || active.steady!=restart.steady || !stamp(0,restart.host_ticks,8)) return 23;
    bool correct=true;
    run_wraps_locked<ring,rate>(running,active,read_status,[&](auto deadline) {
        ++waits;
        const unsigned prior=waits-1;
        correct &= deadline==restart.steady+fake_audio_wrap_deadline(waits) &&
                   stamp(uint64_t(prior)*ring,restart.host_ticks+uint64_t(prior)*ticks_per_ring,8);
        // Normal cadence: stop at the third deadline without publishing it.
        if (waits==3) { running=false; return true; }
        on_time=deadline;
        return false;
    },sample_now);
    if (!correct || running || status_reads!=1 || waits!=3 || clock_reads!=2 ||
        !stamp(2*ring,restart.host_ticks+2*ticks_per_ring,8)) return 24;
    if (const auto failure=verify_audio_clock_catchup()) return failure;
    std::puts("Offline audio clock: startup, rollback, immediate stop and wrap schedule verified");
    return 0;
}

int bench() {
    using clock=std::chrono::steady_clock;
    std::puts("frames,channels,muted,trial,repetitions,ns_per_frame,digest");
    for (const auto frames:{48u,480u,4096u})
        for (const auto channels:{1u,2u})
            for (const bool mute:{false,true}) {
                const auto samples=frames*channels;
                const auto repetitions=600000u/frames;
                auto source=signals(size_t(samples)*4+8,false);
                std::vector<int16_t> dest(samples+8);
                for (unsigned warm=0;warm<32;++warm)
                    ipa::audio_pcm16(source.data()+samples*(warm%4),dest.data(),frames,channels,mute);
                for (unsigned trial=0;trial<7;++trial) {
                    uint64_t digest=0;
                    const auto start=clock::now();
                    for (unsigned n=0;n<repetitions;++n) {
                        const auto wrote=ipa::audio_pcm16(source.data()+samples*((n+trial)%4),dest.data(),frames,channels,mute);
                        digest+=wrote+uint16_t(dest[(n+trial)%samples]);
                    }
                    const double ns=std::chrono::duration<double,std::nano>(clock::now()-start).count();
                    std::printf("%u,%u,%u,%u,%u,%.4f,%llu\n",frames,channels,unsigned(mute),trial,repetitions,
                                ns/(repetitions*frames),static_cast<unsigned long long>(digest));
                }
            }
    return 0;
}
} // namespace
int main(int argc,char** argv) {
    if (argc==1) return verify();
    if (argc==2 && !std::strcmp(argv[1],"--verify-pcm-partitions")) return owned_pcm_partitions::run();
#ifdef IPA_AUDIO_PCM_TEST_FENV
    if (argc==2 && !std::strcmp(argv[1],"--observe-audio-pcm-range-flags")) return observe_pcm_range_flags();
    if (argc==2 && !std::strcmp(argv[1],"--observe-audio-pcm-nonfinite-flags")) return observe_pcm_nonfinite_flags();
#endif
    if (argc==2 && !std::strcmp(argv[1],"--verify-audio-resume")) return verify_queue_resumes();
    if (argc==2 && !std::strcmp(argv[1],"--verify-audio-queue")) return verify_queue();
    if (argc==2 && !std::strcmp(argv[1],"--verify-audio-ring")) return verify_ring_cycle();
    if (argc==2 && !std::strcmp(argv[1],"--verify-audio-clock")) return verify_audio_clock();
    if (argc==2 && !std::strcmp(argv[1],"--verify-audio-clock-catchup")) return verify_audio_clock_catchup(true);
    if (argc==2 && !std::strcmp(argv[1],"--verify-audio-recollect")) return verify_queue_recollect();
    if (argc==2 && !std::strcmp(argv[1],"--benchmark-audio-ring")) return benchmark_ring();
    if (argc==2 && !std::strcmp(argv[1],"--benchmark-pcm")) return bench();
    return 7;
}
