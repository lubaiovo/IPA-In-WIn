// Directly exercise compiled audio telemetry dispatch with owned floats only.
#include "audio_cycle_levels.h"

#include <array>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {
using namespace ipa::audio_cycle_levels;
constexpr bool vector_build=
#if !defined(IPA_AUDIO_LEVELS_FORCE_SCALAR) && !defined(_M_ARM64EC) && !defined(__arm64ec__) && (defined(_M_X64) || (defined(__x86_64__) && defined(__SSE2__)))
    true;
#else
    false;
#endif
static_assert(vector_for(8)==vector_build && vector_for(16)==vector_build);
static_assert(!vector_for(0)&&!vector_for(2)&&!vector_for(6)&&!vector_for(9));

void need(bool all,const char* why) {if (!all) throw std::runtime_error(why);}
bool exact(Levels a,Levels b) {
    return a.non_silent==b.non_silent && a.rising==b.rising && a.peak_millionths==b.peak_millionths &&
        std::bit_cast<std::uint32_t>(a.last_left)==std::bit_cast<std::uint32_t>(b.last_left);
}
float as_float(std::uint32_t bits){return std::bit_cast<float>(bits);}
std::size_t all_vec=0,all_tail=0;
Levels check_route(std::span<const float> data,float prior) {
    test_route::seen={};
    const auto out=measure_stereo(data,prior);
    const auto seen=test_route::seen;
    const auto n=data.size()/2;
    const auto blocks=vector_build?n/4:0;
    need(seen.vector_blocks==blocks&&seen.scalar_frames==n-4*blocks&&seen.scalar_calls==1,
         "public dispatcher did not execute expected blocks or scalar tail");
    all_vec+=seen.vector_blocks;
    all_tail+=seen.scalar_frames;
    return out;
}

void test() {
    constexpr std::array<std::uint32_t,12> lanes{0,0x80000000,0x3f800000,0xbf800000,
        0x7f800000,0xff800000,0x7fc00000,0x7f800001,0x3f333333,0xff800001,0x00000001,0x80000001};
    std::uint32_t seed=0x7605c6b1;
    unsigned calls_vector=0, splits=0;
    for (unsigned i=0;i<4096;++i) {
        const auto frames=i%137, offset=(i/4)%8;
        std::vector<float> backing(2*std::size_t(frames)+13,as_float(0x7f800001));
        std::span<float> v(backing.data()+offset,2*std::size_t(frames));
        for (std::size_t k=0;k<v.size();++k) {
            seed=seed*1664525u+1013904223u;
            v[k]=as_float(k%3?lanes[(seed>>18)%lanes.size()]:seed);
        }
        const auto frozen=backing;
        const auto prior=as_float(lanes[i%lanes.size()]);
        const auto a=check_route(v,prior),b=measure_stereo_scalar(v,prior);
        need(exact(a,b),"default/forced route not scalar-exact");
        if (vector_for(v.size())) ++calls_vector;
        const auto cut=std::size_t(seed%(frames+1))*2;
        const auto c=check_route(v.first(cut),prior),d=check_route(v.subspan(cut),c.last_left);
        need(exact(b,{c.non_silent+d.non_silent,c.rising+d.rising,(std::max)(c.peak_millionths,d.peak_millionths),d.last_left}),
             "dispatch failed across caller block split");
        need(!std::memcmp(backing.data(),frozen.data(),backing.size()*sizeof(float)),"fixture changed source sample bits");
        ++splits;
    }
    need((calls_vector>0)==vector_build,"selector not exercised");
    alignas(16) const std::array<float,12> edge{-.5f,0,as_float(0x7fc00000),as_float(0x7f800000),.25f,as_float(0xff800000),
                                             0,0,-.25f,.125f,-0.f,as_float(0x7f800000)};
    const auto prior=check_route(std::span(edge).first(2),0.f);
    const auto next=check_route(std::span(edge).subspan(2),prior.last_left);
    need(exact(next,{2,1,250000,-0.f}),"invalid first lane and real crossing in scalar tail");
    unsigned edges=0;
    for (unsigned frames:{3,4,5,6,7,8,9,479,480,481,4095,4096,4097}) {
        std::vector<float> backing(2*frames+1,.03125f);
        std::span<float> row(backing.data()+1,2*frames);
        row.back()=.7f; // peak at scalar tail when partial final block.
        const auto value=check_route(row,-.25f);
        need(exact(value,measure_stereo_scalar(row,-.25f)) && value.peak_millionths==700000, "tail-only peak lost");
        ++edges;
    }
    bool rejected=false;
    try {(void)measure_stereo(std::span(edge).first(1),0.f);}
    catch(const std::invalid_argument&) {rejected=true;}
    need(rejected,"odd frame payload accepted");
    std::printf("audio-levels-dispatch-cpu: mode=%s exact=4096 splits=%u eligible_calls=%u vector_blocks=%zu scalar_frames=%zu boundary_cases=%u resume_tail=1 odd_rejected=1 device=0\n",
                vector_build?"default-sse2":"scalar",splits,calls_vector,all_vec,all_tail,edges);
}
}
int main(){
    try {test();return 0;}
    catch(const std::exception& e){std::fprintf(stderr,"audio telemetry dispatch: %s\n",e.what());return 1;}
}
