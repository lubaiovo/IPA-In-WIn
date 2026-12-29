// Hot CPU-only telemetry arithmetic, with exact scalar comparisons first.
#include "owned_audio_levels_sse2.h"

#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <vector>

namespace {
using ipa::audio_cycle_levels::Levels;
using View=std::span<const float>;
using Fn=Levels(*)(View,float);
constexpr unsigned samples=48;
std::uint64_t volatile result_sink=0;

__declspec(noinline) Levels baseline(View v,float prev) {return ipa::audio_cycle_levels::measure_stereo_scalar(v,prev);}
__declspec(noinline) Levels candidate(View v,float prev) {return owned_audio_levels::experiment(v,prev);}
void need(bool test,const char* why) {if (!test) throw std::runtime_error(why);}
std::uint32_t bits(float x) noexcept {return std::bit_cast<std::uint32_t>(x);}
float value(std::uint32_t x) noexcept {return std::bit_cast<float>(x);}
bool same(Levels a,Levels b) noexcept {
    return a.non_silent==b.non_silent && a.rising==b.rising && a.peak_millionths==b.peak_millionths && bits(a.last_left)==bits(b.last_left);
}
std::uint32_t next(std::uint32_t& state) {
    state^=state<<13;state^=state>>17;state^=state<<5;return state;
}
constexpr std::array<std::uint32_t,20> samples32{
    0x00000000,0x80000000,0x00000001,0x80000001,0x3f800000,0xbf800000,0x7f800000,0xff800000,
    0x7fc00000,0xffc00000,0x7f800001,0xff800001,0x7f7fffff,0xff7fffff,
    0x3f000000,0xbf000000,0x37800000,0xb7800000,0x447a0000,0xc47a0000,
};
void verify(View x,float prev,unsigned cut) {
    const auto whole=baseline(x,prev);
    need(same(whole,candidate(x,prev)),"whole block differs");
    const auto a=candidate(x.first(cut*2),prev);
    const auto b=candidate(x.subspan(cut*2),a.last_left);
    need(same(whole,{a.non_silent+b.non_silent,a.rising+b.rising,(std::max)(a.peak_millionths,b.peak_millionths),b.last_left}),"split or tail differs");
}
void exactness() {
    std::uint32_t rng=0x3BFA13C5;
    unsigned cases=0,edges=0;
    for (unsigned i=0;i<4096;++i) {
        const unsigned frames=i%129,skew=(i/3)%8;
        std::vector<float> backing(std::size_t(2)*frames+16,value(0x7fc00001));
        std::span<float> x(backing.data()+skew,std::size_t(2)*frames);
        for (std::size_t j=0;j<x.size();++j) {
            const auto r=next(rng);
            x[j]=value(j%2 ? r : samples32[r%samples32.size()]);
        }
        const auto before=backing;
        verify(x,value(samples32[i%samples32.size()]),next(rng)%(frames+1));
        need(!std::memcmp(before.data(),backing.data(),backing.size()*sizeof(float)),"probe touched source bits");
        ++cases;
    }
    for (unsigned frames:{3,4,5,7,8,9,479,480,481,4095,4096,4097}) for (unsigned off:{0,1,3,7}) {
        std::vector<float> x(std::size_t(2)*frames+off);
        for (unsigned i=0;i<2*frames;++i) x[off+i]=value(samples32[(i+off)%samples32.size()]);
        for (unsigned cut:{0u,(std::min)(4u,frames),frames/2,frames}) {
            verify(View(x).subspan(off),value(samples32[off]),cut);
            ++edges;
        }
    }
    const std::array<float,10> transition{
        -.5f,0.f, -.25f,0.f, -.125f,0.f, value(0xff800000),1.f, -0.f,0.f,
    };
    need(candidate(transition,0.f).rising==0,"invalid crossing across vector-to-tail");
    auto good=transition;good[6]=-.5f;
    const auto q=candidate(good,0.f);
    need(q.rising==1 && bits(q.last_left)==0x80000000u,"finite crossing to negative-zero tail");
    alignas(16) const std::array<float,12> resume{
        -.5f,0.f, value(0x7fc00000),value(0x7f800000), .25f,value(0xff800000),
        0.f,0.f, -.25f,.125f, -0.f,value(0x7f800000),
    };
    const View view(resume);
    const auto prior=baseline(view.first(2),0.f);
    const auto v=candidate(view.subspan(2),prior.last_left);
    need(same(v,{2,1,250000,-0.f}) && same(candidate(view,0.f),{3,1,500000,-0.f}),
         "unaligned resume lost last vector negative through finite signed-zero tail");
    const std::array<float,8> peaks{.7f,0.f,-.5f,0.f,0.f,0.f,0.f,0.f};
    need(candidate(peaks,0.f).peak_millionths==700000 && same(candidate(peaks,0.f),baseline(peaks,0.f)),
         "FP32 peak multiplication mismatch");
    const auto next_down=std::nextafter(1000.f,0.f);
    const std::array<float,8> peaks2{-next_down,0.f,-.7f,0.f,.5f,0.f,0.f,-0.f};
    need(candidate(peaks2,0.f).peak_millionths==999999936 &&
         same(candidate(peaks2,0.f),baseline(peaks2,0.f)),"peak just below cap mismatch");
    const std::array<float,1> odd{0.f};
    for (const auto fn:{baseline,candidate}) {
        bool rejected=false;
        try {(void)fn(odd,0.f);}
        catch(const std::invalid_argument&) {rejected=true;}
        need(rejected,"odd source span not rejected");
    }
    std::printf("audio-levels-ab-exact,%u,%u,tail_signed_zero=1,peak_goldens=2,device=0\n",cases,edges);
}

enum class Payload { Dense,Mixed,Quiet,Tiny };
struct Work { const char* name; unsigned frames,repeats; Payload type; };
constexpr Work work[]{
    {"stereo480",480,32,Payload::Dense},{"stereo4096",4096,8,Payload::Dense},
    {"tail479",479,32,Payload::Mixed},{"quiet480",480,32,Payload::Quiet},
    {"short3",3,256,Payload::Tiny},{"split5",5,256,Payload::Mixed},
    {"short1",1,256,Payload::Tiny},
};

__declspec(noinline) double timed(Fn fn,View v,Work desc,unsigned round) {
    using Clock=std::chrono::steady_clock;
    std::uint64_t hash=7;
    const auto from=Clock::now();
    for (unsigned i=0;i<desc.repeats;++i) {
        const auto out=fn(v,(i+round)%2?-.25f:0.f);
        hash=std::rotl(hash,5)^out.non_silent^(out.rising<<17)^out.peak_millionths^bits(out.last_left);
    }
    const auto to=Clock::now();
    result_sink=hash;
    return std::chrono::duration<double,std::nano>(to-from).count()/desc.repeats;
}
void timing(unsigned round) {
    std::uint32_t rng=0xABCDDEEF;
    for (auto c:work) {
        const unsigned skew=c.frames%7;
        std::vector<float> backing(2*c.frames+skew);
        std::span<float> x(backing.data()+skew,2*c.frames);
        for (std::size_t i=0;i<x.size();++i) {
            if (c.type==Payload::Quiet) x[i]=i%2?-0.f:0.f;
            else if (c.type==Payload::Dense) x[i]=float(int(next(rng)%2001)-1000)/1005.f;
            else x[i]=value(samples32[(next(rng)+i)%samples32.size()]);
        }
        verify(x,0.f,c.frames/2);
        for (unsigned w=0;w<8;++w) {
            (void)timed(baseline,x,c,w);
            (void)timed(candidate,x,c,w);
        }
        if ((c.frames==480 && c.type==Payload::Dense) || c.frames==4096) {
            for (unsigned i=0;i<24;++i) {
                const auto a=timed(baseline,x,c,i),b=timed(baseline,x,c,i);
                need(a>0. && b>0.,"nonpositive same-path sample");
                std::printf("same,%u,%s,%u,%.4f,%.4f\n",round,c.name,i,a,b);
            }
        }
        for (unsigned i=0;i<samples;++i) {
            const bool a_first=(i+round)%2==1;
            double a=0,b=0;
            if (a_first) {a=timed(baseline,x,c,i);b=timed(candidate,x,c,i);}
            else {b=timed(candidate,x,c,i);a=timed(baseline,x,c,i);}
            need(a>0. && b>0.,"nonpositive sample");
            std::printf("pair,%u,%s,%u,%s,%.4f,%.4f\n",round,c.name,i,a_first?"AB":"BA",a,b);
        }
    }
    std::puts("audio-levels-ab-finished,workloads=7,paired=48,production=0,device=0");
}
}
int main(int argc,char** argv) {
    try {
#ifndef OWNED_AUDIO_LEVEL_SSE2
        throw std::runtime_error("this comparison requires native SSE2, no scalar fallback data counted");
#endif
        need(argc==2 && (std::string_view(argv[1])=="1"||std::string_view(argv[1])=="2"),"fixed round 1 or 2 required");
        exactness();
        timing(unsigned(argv[1][0]-'0'));
        return 0;
    } catch(const std::exception& e) {
        std::fprintf(stderr,"audio-levels A/B rejected: %s\n",e.what());
        return 1;
    }
}
