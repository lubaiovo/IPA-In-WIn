// Owned sample times, ring positions, and diagnostic values only.
#include "audio_cycle_timeline.h"
#include "audio_ring.h"
#include "audio_pcm16.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <vector>

namespace {
using namespace ipa::audio_cycle_timeline;
using ipa::audio_cycle_levels::Levels;
using ipa::audio_cycle_levels::measure_stereo;
void need(bool okay,const char* reason) {
    if (!okay) { std::fprintf(stderr,"audio cycle boundaries: %s\n",reason); std::exit(1); }
}
bool exact(Levels a,Levels b) {
    return a.non_silent==b.non_silent && a.rising==b.rising && a.peak_millionths==b.peak_millionths &&
           std::bit_cast<std::uint32_t>(a.last_left)==std::bit_cast<std::uint32_t>(b.last_left);
}

void same_ring_bytes() {
    // Last sample before the ring wraps is negative. The next logical block
    // can use the very same bytes after a contiguous wrap or a skipped cycle.
    const std::array<float,16> raw{0.f,0.f,-.5f,0.f,.5f,0.f, .25f,0.f,
                                   .5f,0.f,.25f,0.f,-.25f,0.f,-.75f,0.f};
    ipa::AudioRingScratch<8,2> scratch;
    const auto input=reinterpret_cast<const std::uint8_t*>(raw.data());
    const auto before=measure(Boundary::First,scratch.read(input,6,2),-.5f);
    need(before.last_left==-.75f && before.rising==0,"predecessor setup");
    constexpr auto next=following(6,2);
    need(next==8,"wrong expected next time");
    const auto current=scratch.read(input,8,4);
    const std::vector<float> stored(current.begin(),current.end());
    std::array<std::int16_t,8> pcm_a{},pcm_b{},pcm_c{};
    const auto norm=measure(classify(next,8),stored,before.last_left);
    const auto forward=scratch.read(input,16,4);
    const auto skip=measure(classify(next,16),forward,before.last_left);
    const auto float_count=ipa::audio_pcm16(stored.data(),pcm_a.data(),4,2,false);
    const auto skip_count=ipa::audio_pcm16(forward.data(),pcm_b.data(),4,2,false);
    const auto backward=scratch.read(input,0,4);
    const auto rewind=measure(classify(next,0),backward,before.last_left);
    const auto rewind_count=ipa::audio_pcm16(backward.data(),pcm_c.data(),4,2,false);
    need(exact(norm,{3,2,500'000,.25f}) && exact(skip,{3,1,500'000,.25f}) && exact(rewind,skip),
         "ring offset masqueraded as timeline continuity, or interior rise lost");
    need(classify(next,16)==Boundary::Gap && classify(next,0)==Boundary::Gap &&
         classify(next,8)==Boundary::Adjacent && classify(std::nullopt,8)==Boundary::First,"link kinds");
    need(float_count==3 && skip_count==3 && rewind_count==3 &&
         pcm_a==pcm_b && pcm_b==pcm_c &&
         (pcm_a==std::array<std::int16_t,8>{0,0,-16384,0,16384,0,8192,0}),"diagnostics changed PCM bytes");
    std::puts("audio-boundary-cpu: ring_adjacent=1 bytes_identical=1 raw_nonzero=3 contiguous_rises=2 forward_rises=1 backward_rises=1 pcm_bytes=16");
}

void times() {
    constexpr auto max=(std::numeric_limits<std::uint64_t>::max)();
    const std::array<float,2> silence{-0.f,0.f};
    constexpr auto zero=following(max-1,2);
    static_assert(zero==0 && classify(zero,0)==Boundary::Adjacent &&
                  classify(std::nullopt,0)==Boundary::First && classify(zero,1)==Boundary::Gap);
    need(exact(measure(classify(zero,0),silence,-.25f),{0,1,0,-0.f}) &&
         exact(measure(classify(std::nullopt,0),silence,-.25f),{0,0,0,-0.f}) &&
         exact(measure(classify(zero,1),silence,-.25f),{0,0,0,-0.f}),
         "wrapped expected zero was treated as no previous cycle");
    const auto start=measure(classify(std::nullopt,11),silence,-1.f);
    need(!start.rising,"restart carried old history");
    const std::array<float,4> invalid{std::numeric_limits<float>::quiet_NaN(),0,0,0};
    need(!measure(classify(100,100),invalid,-1.f).rising,"contiguous invalid value formed a rise");
    std::array<float,16> own{};
    own[14]=-.25f;
    ipa::AudioRingScratch<8,2> ring;
    const auto* bytes=reinterpret_cast<const std::uint8_t*>(own.data());
    const auto last=measure(Boundary::First,ring.read(bytes,max-2,3),0.f).last_left;
    const auto wrapped_time=following(max-2,3);
    need(wrapped_time==0&&last==-.25f, "last physical ring slot not observed");
    const auto continuous=measure(classify(wrapped_time,0),ring.read(bytes,0,2),last);
    const auto whole_lap=measure(classify(wrapped_time,8),ring.read(bytes,8,2),last);
    need(continuous.rising==1 && whole_lap.rising==0 && continuous.non_silent==whole_lap.non_silent,
         "modular timestamp wrap must not confuse a full physical ring lap");
    std::puts("audio-boundary-cpu: modular_zero_is_adjacent=1 restart_is_first=1 first_and_gap_clear_history=1 invalid_left_breaks_contiguous=1");
}
void diagnostic_ledger() {
    const std::array<std::uint64_t,5> begins{200,204,210,211,213};
    const std::array<std::uint64_t,5> ends{204,206,215,213,217};
    const std::array<std::uint64_t,5> wanted_raw{3,1,4,2,2},wanted_rise{0,1,1,0,2};
    const std::array<std::vector<float>,5> owned_left{{
        {0,-.5f,-.25f,-.125f},{-0.f,-.25f},{0,-.5f,.25f,-.125f,-.75f},{.5f,-.125f},{-0.f,-.25f,.25f,0},
    }};
    constexpr std::array<std::uint64_t,5> arrivals{1037,1055,1081,1090,1111};
    constexpr std::uint64_t epoch=1000;
    std::optional<std::uint64_t> next;
    std::uint64_t first=0,delay=0,delivered=0,nonzero=0,rises=0,old_rises=0,peak=0;
    unsigned gaps=0,first_count=0;
    float previous=0.f,old_prev=0.f;
    for (std::size_t i=0;i<begins.size();++i) {
        const auto boundary=classify(next,begins[i]);
        std::vector<float> owned;
        for (const auto v:owned_left[i]) {owned.push_back(v);owned.push_back(0.f);}
        const auto a=measure(boundary,owned,previous),old=measure_stereo(owned,old_prev);
        need(a.non_silent==wanted_raw[i]&&a.rising==wanted_rise[i],"ledger differs at boundary/interior");
        if (boundary==Boundary::First) {first=begins[i];delay=arrivals[i]-epoch;++first_count;}
        if (boundary==Boundary::Gap) ++gaps;
        delivered+=owned_left[i].size();nonzero+=a.non_silent;rises+=a.rising;old_rises+=old.rising;
        peak=(std::max)(peak,a.peak_millionths);
        previous=a.last_left;
        old_prev=old.last_left;
        next=following(begins[i],owned_left[i].size());
        need(*next==ends[i] && first==200 && delay==37,"first diagnostic overwritten or wrong re-anchor");
    }
    need(first_count==1&&gaps==2&&delivered==17&&nonzero==12&&rises==4&&old_rises==6&&peak==750000,
         "aggregate diagnostic counters");
    std::puts("audio-boundary-cpu: delivered=17 raw=12 rises=4 old_rises=6 gaps=2 peak=750000 fake_first_sample=200 fake_delay=37 first_count=1");
}

void sweep() {
    constexpr std::array<float,10> values{-0.f,0.f,-.125f,.25f,-.5f,.5f,1.f,
                     std::numeric_limits<float>::infinity(),-std::numeric_limits<float>::infinity(),std::numeric_limits<float>::quiet_NaN()};
    unsigned checked=0;
    for (std::uint64_t i=0;i<1024;++i) {
        std::vector<float> v(std::size_t(2)*(i%34));
        for (std::size_t j=0;j<v.size();++j) v[j]=values[(j*13+i*7+j*j)%values.size()];
        const float prior=values[i%values.size()];
        const auto a=measure(classify(i,i),v,prior),b=measure_stereo(v,prior);
        const auto c=measure(classify(i,i+3),v,prior),d=measure_stereo(v,0.f);
        const auto first=measure(classify(std::nullopt,i),v,prior);
        need(exact(a,b)&&exact(c,d)&&exact(first,d),"boundary altered frames or wrong prior");
        ++checked;
    }
    std::printf("audio-boundary-cpu: exact_triplets=%u lane_dispatch=%s device=0\n",checked,
                ipa::audio_cycle_levels::vector_for(8)?"sse2":"scalar");
}
}
int main(){
    same_ring_bytes();
    times();
    diagnostic_ledger();
    sweep();
    return 0;
}
