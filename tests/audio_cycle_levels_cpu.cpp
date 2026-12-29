// Own float ring/PCM bytes and source telemetry only; no audio runtime.
#include "audio_cycle_levels.h"
#include "audio_clock.h"
#include "audio_pcm16.h"
#include "audio_ring.h"

#include <array>
#include <limits>
#include <cstdio>
#include <string_view>
#include <vector>

namespace {
using ipa::audio_cycle_levels::Levels;
using ipa::audio_cycle_levels::measure_stereo;
void need(bool okay,const char* what) {if (!okay) throw std::runtime_error(what);}
bool same(Levels a,Levels b) {
    return a.non_silent==b.non_silent && a.rising==b.rising && a.peak_millionths==b.peak_millionths &&
        std::bit_cast<std::uint32_t>(a.last_left)==std::bit_cast<std::uint32_t>(b.last_left);
}
Levels legacy_model(std::span<const float> x,float prior) {
    Levels result;
    result.last_left=prior;
    float peak=0.f;
    for (std::size_t i=0;i<x.size();i+=2) {
        const auto left=x[i],right=x[i+1];
        result.non_silent+=left!=0||right!=0;
        result.rising+=result.last_left<0&&left>=0;
        result.last_left=left;
        if (std::isfinite(left)) peak=(std::max)(peak,std::fabs(left));
        if (std::isfinite(right)) peak=(std::max)(peak,std::fabs(right));
    }
    result.peak_millionths=std::uint64_t((std::min)(peak,1000.f)*1000000.f);
    return result;
}

void finite_controls() {
    constexpr std::array<float,12> values{-0.f,0.f,-10000.f,10000.f,-1.f,1.f,-.5f,.5f,
                                          -0.001f,0.001f,-1.f/65536,1.f/65536};
    std::uint32_t rng=0x3190867du;
    for (unsigned i=0;i<1024;++i) {
        std::vector<float> x(2*(i%31));
        for (auto& v:x) {rng=rng*1664525u+1013904223u;v=values[(rng>>16)%values.size()];}
        const auto prior=values[i%values.size()];
        need(same(legacy_model(x,prior),measure_stereo(x,prior)),"finite-cycle diagnostics changed");
    }
    constexpr std::array<float,4> clip{-1001.f,0.f,0.f,999.f};
    need(measure_stereo(clip,0.f).peak_millionths==1'000'000'000ull,"source peak clamp");
    const std::array<float,1> odd{0.f};
    bool bad=false;
    try {(void)measure_stereo(odd,0.f);}
    catch (const std::invalid_argument& e) {bad=std::string_view(e.what())=="partial stereo cycle frame";}
    need(bad,"non-stereo payload accepted");
}

void ring_controls() {
    constexpr float inf=std::numeric_limits<float>::infinity(),nan=std::numeric_limits<float>::quiet_NaN();
    constexpr std::size_t at=6,frames=8;
    const std::array<float,2*frames> expected{
        -.5f,0.f, inf,0.f, .25f,nan, -.25f,0.f, -0.f,1.f/65536, -inf,-inf, 0.f,.5f, -1.f,0.f,
    };
    std::array<float,2*frames> packed{};
    for (std::size_t i=0;i<frames;++i) for (unsigned c=0;c<2;++c)
        packed[2*((at+i)%frames)+c]=expected[2*i+c];
    const auto packed_copy=packed;
    ipa::AudioRingScratch<frames,2> scratch;
    const auto span=scratch.read(reinterpret_cast<const std::uint8_t*>(packed.data()),at,frames);
    for (std::size_t i=0;i<span.size();++i)
        need(std::bit_cast<std::uint32_t>(span[i])==std::bit_cast<std::uint32_t>(expected[i]),"ring layout changed");
    const auto before=legacy_model(span,0.f),fixed=measure_stereo(span,0.f);
    need(before.non_silent==8 && before.rising==3,"negative control no longer demonstrates phantom metrics");
    need(fixed.non_silent==6 && fixed.rising==1 && fixed.peak_millionths==1'000'000 && fixed.last_left==-1.f,
         "finite activity or gap crossing incorrect");
    const std::array<float,2> next{0.f,0.f};
    need(measure_stereo(next,fixed.last_left).rising==1 &&
         measure_stereo(next,0.f).rising==0,"phase restart/next-cycle metric separation");

    for (std::size_t point=0;point<=frames;++point) {
        const auto a=measure_stereo(span.first(point*2),0.f);
        const auto b=measure_stereo(span.subspan(point*2),a.last_left);
        need(same({a.non_silent+b.non_silent,a.rising+b.rising,(std::max)(a.peak_millionths,b.peak_millionths),b.last_left},fixed),
             "telemetry depends on caller cycle partition");
    }
    Levels accumulated{};
    for (std::size_t frame=0;frame<frames;++frame) {
        const auto q=measure_stereo(span.subspan(frame*2,2),accumulated.last_left);
        accumulated={accumulated.non_silent+q.non_silent,accumulated.rising+q.rising,
                     (std::max)(accumulated.peak_millionths,q.peak_millionths),q.last_left};
        need(same(measure_stereo({},q.last_left),{0,0,0,q.last_left}),"empty chunk destroyed left history");
    }
    need(same(accumulated,fixed),"one-frame cycle partition changed telemetry");
    const std::array<float,2> invalid_right{-0.f,inf};
    const auto signed_zero=measure_stereo(invalid_right,-.25f);
    need(!signed_zero.non_silent && signed_zero.rising==1 && std::signbit(signed_zero.last_left),
         "invalid right must not silence a finite left crossing");
    const std::array<float,4> invalid{nan,inf,-inf,nan};
    need(same(measure_stereo(invalid,-1.f),{}),"invalid stereo produces activity or crosses predecessor");
    constexpr std::array<std::int16_t,16> pcm_gold{-16384,0,0,0,8192,0,-8192,0,0,0,0,0,0,16384,-32768,0};
    std::array<std::int16_t,16> pcm{};
    need(ipa::audio_pcm16(span.data(),pcm.data(),frames,2,false)==5 && pcm==pcm_gold,"established PCM output changed");
    need(ipa::audio_pcm16(span.data(),pcm.data(),frames,2,true)==5 && pcm==std::array<std::int16_t,16>{},
         "muted PCM telemetry semantics changed");
    for (std::size_t i=0;i<packed.size();++i)
        need(std::bit_cast<std::uint32_t>(packed[i])==std::bit_cast<std::uint32_t>(packed_copy[i]),"source ring modified");
    std::puts("audio-levels-cpu: legacy_raw=8 finite_raw=6 pcm_nonzero=5 legacy_rises=3 finite_rises=1 wrap=1 splits=9 pcm_bytes=32 device=0");
}

void reset_controls() {
    using namespace ipa::audio_clock_detail;
    EngineStatus status{};
    Epoch epoch{11,Steady::time_point{}};
    const Epoch later{19,Steady::time_point{}};
    bool running=false;
    float prior=-.5f;
    const auto reset=[&]() noexcept {prior=0.f;};
    const std::array<float,2> zero{0.f,0.f};
    const auto check_failed=[&](LaunchResult what){
        need(what!=LaunchResult::Started && !running && prior==-.5f && epoch.host_ticks==11
             && measure_stereo(zero,prior).rising==1,"failed fake start must not erase previous sign");
    };
    check_failed(try_start_locked(status,epoch,running,later,[]{throw std::bad_alloc();},reset));
    check_failed(try_start_locked(status,epoch,running,later,[]{
        throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again));
    },reset));
    need(try_start_locked(status,epoch,running,later,[]{},reset)==LaunchResult::Started &&
         running&&epoch.host_ticks==19&&status.seed.load()==1&&measure_stereo(zero,prior).rising==0,
         "successful fake start should start a fresh crossing");
    std::puts("audio-levels-cpu: per_frame_and_empty=1 invalid_right_does_not_bridge_left=1 fake_start_failed=2 fake_reset=1");
}

}
int main() {
    try {
        finite_controls();
        std::puts("audio-levels-cpu: finite_cases=1024 peak_cap=1 odd_payload_rejected=1");
        ring_controls();
        reset_controls();
        return 0;
    } catch(const std::exception& e) {
        std::fprintf(stderr,"audio-levels-cpu failed: %s\n",e.what());
        return 1;
    }
}
