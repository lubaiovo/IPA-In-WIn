#include "audio_cycle_levels.h"
#include "audio_pcm16.h"
#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <vector>

#if defined(_M_X64) && !defined(_M_ARM64EC)
#include <immintrin.h>

namespace {
using namespace ipa::audio_cycle_levels;
using U=std::uint32_t;
constexpr U daz=1u<<6,ftz=1u<<15,modes_mask=daz|ftz;
constexpr U rounding_mask=3u<<13;
struct Mode{const char* name;U mode;};
constexpr Mode modes[]{{"gradual",0},{"daz",daz},{"ftz",ftz},{"both",daz|ftz}};
struct Restore { U previous; ~Restore(){_mm_setcsr(previous);} };
float from_bits(U u) {return std::bit_cast<float>(u);}
U bits(float x) {return std::bit_cast<U>(x);}
bool exact(Levels a,Levels b) {
    return a.non_silent==b.non_silent && a.rising==b.rising &&
           a.peak_millionths==b.peak_millionths && bits(a.last_left)==bits(b.last_left);
}
bool finite_word(U u){return (u&0x7fffffffu)<0x7f800000u;}
bool positive_magnitude(U u){return (u&0x7fffffffu)!=0;}
bool negative_word(U u){return u>0x80000000u && u<0xff800000u;}

Levels model(std::span<const float> samples,U previous) {
    Levels expected{};
    U last=finite_word(previous)?previous:0;
    U peak=0;
    for(std::size_t i=0;i<samples.size();i+=2) {
        const U l=bits(samples[i]),r=bits(samples[i+1]);
        expected.non_silent+=(finite_word(l) && positive_magnitude(l)) || (finite_word(r) && positive_magnitude(r));
        expected.rising+=finite_word(l) && !negative_word(l) && negative_word(last);
        last=finite_word(l)?l:0;
        for(U word:{l,r}) if(finite_word(word)) peak=(std::max)(peak,word&0x7fffffffu);
    }
    // The bounded authored palette has only 0.5 and 1.0 above the tiny range.
    expected.peak_millionths=peak==0x3f800000u?1'000'000:peak==0x3f000000u?500'000:0;
    expected.last_left=from_bits(last);
    return expected;
}
int exercise(const Mode& m) {
    alignas(16) std::array<unsigned char,512> state{};
    _fxsave64(state.data()); // Only the writable-bit mask of this owned test thread is used.
    U writable=0;
    std::memcpy(&writable,state.data()+28,sizeof(writable));
    if(m.mode&~writable) return 77;
    const Restore restore{_mm_getcsr()};
    _mm_setcsr((restore.previous&~(modes_mask|rounding_mask))|m.mode);
    volatile U control_bits=1;
    const auto control=_mm_set_ss(from_bits(control_bits));
    const bool raw_fp_sees_tiny=(_mm_movemask_ps(_mm_cmpneq_ss(control,_mm_setzero_ps()))&1)!=0;
    if(((_mm_getcsr()&modes_mask)!=m.mode) || raw_fp_sees_tiny==bool(m.mode&daz)) return 5;
    std::printf("audio-denorm-cpu: mode=%s fp_compare_sees_tiny=%u\n",m.name,unsigned(raw_fp_sees_tiny));
    const std::array<float,8> wave{from_bits(0x80000001u),0,from_bits(0x80000000u),from_bits(1),
                                  from_bits(1),from_bits(0x80000001u),from_bits(0x80000001u),0};
    const float prev=from_bits(0x80000001u);
    const Levels expect{4,1,0,prev};
    const auto scalar=measure_stereo_scalar(wave,prev), dispatch=measure_stereo(wave,prev);
    std::array<std::int16_t,8> pcm{};
    pcm.fill(1234);
    if(ipa::audio_pcm16(wave.data(),pcm.data(),4,2,false)!=0 ||
       pcm!=std::array<std::int16_t,8>{}) return 7;
    if(!exact(scalar,expect) || !exact(dispatch,expect)) {
        std::printf("audio-denorm-cpu: RAW COUNT MISMATCH scalar=%llu,%llu vector=%llu,%llu pcm_zero=1\n",
                    static_cast<unsigned long long>(scalar.non_silent),static_cast<unsigned long long>(scalar.rising),
                    static_cast<unsigned long long>(dispatch.non_silent),static_cast<unsigned long long>(dispatch.rising));
        return 4;
    }
    constexpr U palette[]{0x00000000u,0x80000000u,0x00000001u,0x80000001u,0x007fffffu,0x807fffffu,
                           0x00800000u,0x80800000u,0x3f000000u,0xbf800000u,0x7f800000u,0xff800000u,0x7fc00000u};
    unsigned count=0;
    for(unsigned frames=0;frames<=20;++frames) for(unsigned seed=0;seed<64;++seed) {
        std::vector<float> stereo(frames*2);
        for(unsigned i=0;i<stereo.size();++i) stereo[i]=from_bits(palette[(i*i+seed*7+i*11)%std::size(palette)]);
        const U prior=palette[seed%std::size(palette)];
        const auto gold=model(stereo,prior);
        if(!exact(measure_stereo_scalar(stereo,from_bits(prior)),gold) ||
           !exact(measure_stereo(stereo,from_bits(prior)),gold)) return 8;
        ++count;
    }
    if(count!=1344 || (_mm_getcsr()&modes_mask)!=m.mode) return 9;
    std::printf("audio-denorm-cpu: bit_oracle=%u scalar_and_dispatch=2 pcm_zero=1 gold_counts=4,1 mode_preserved=1\n",count);
    return 0;
}
}
int main(int argc,char** argv) {
    if(argc!=2) return 2;
    for(const auto& mode:modes) if(std::string_view(argv[1])==mode.name) return exercise(mode);
    return 2;
}
#else
int main() {return 77;}
#endif
