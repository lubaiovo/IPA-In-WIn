// Experimental SSE2 variant for CPU fixtures only, not on the audio path.
#pragma once
#include "audio_cycle_levels.h"
#if !defined(_M_ARM64EC) && (defined(_M_X64) || defined(__SSE2__))
#include <emmintrin.h>
#define OWNED_AUDIO_LEVEL_SSE2 1
#endif

namespace owned_audio_levels {
using ipa::audio_cycle_levels::Levels;
using ipa::audio_cycle_levels::measure_stereo_scalar;
using ipa::audio_cycle_levels::finite_lane;
inline unsigned stereo_mask_count(unsigned lanes) noexcept {
    const auto any=(lanes|(lanes>>1))&5;
    return (any&1)+(any>>2);
}
inline unsigned four_mask_count(unsigned m) noexcept {return (m&1)+((m>>1)&1)+((m>>2)&1)+((m>>3)&1);}
inline Levels experiment(std::span<const float> x,float previous) {
#ifdef OWNED_AUDIO_LEVEL_SSE2
    if (x.size()<8 || x.size()%2) return measure_stereo_scalar(x,previous);
    const auto zero=_mm_setzero_ps();
    const auto exponent=_mm_set1_epi32(0x7f800000);
    const auto sign=_mm_set1_ps(-0.f);
    auto peak=zero;
    Levels out;
    float last=finite_lane(previous)?previous:0.f;
    std::size_t i=0;
    for (;x.size()-i>=8;i+=8) {
        const auto a=_mm_castps_si128(_mm_loadu_ps(x.data()+i));
        const auto b=_mm_castps_si128(_mm_loadu_ps(x.data()+i+4));
        const auto ia=_mm_cmpeq_epi32(_mm_and_si128(a,exponent),exponent);
        const auto ib=_mm_cmpeq_epi32(_mm_and_si128(b,exponent),exponent);
        const auto f=_mm_castsi128_ps(_mm_andnot_si128(ia,a));
        const auto g=_mm_castsi128_ps(_mm_andnot_si128(ib,b));
        out.non_silent+=stereo_mask_count(unsigned(_mm_movemask_ps(_mm_cmpneq_ps(f,zero))))+
                       stereo_mask_count(unsigned(_mm_movemask_ps(_mm_cmpneq_ps(g,zero))));
        peak=_mm_max_ps(peak,_mm_max_ps(_mm_andnot_ps(sign,f),_mm_andnot_ps(sign,g)));
        const auto left=_mm_shuffle_ps(f,g,_MM_SHUFFLE(2,0,2,0));
        const auto invalid_left=_mm_shuffle_ps(_mm_castsi128_ps(ia),_mm_castsi128_ps(ib),_MM_SHUFFLE(2,0,2,0));
        const auto shift=_mm_castsi128_ps(_mm_slli_si128(_mm_castps_si128(left),4));
        const auto prior=_mm_move_ss(shift,_mm_set_ss(last));
        const auto crossed=_mm_and_ps(_mm_cmplt_ps(prior,zero),_mm_cmpge_ps(left,zero));
        out.rising+=four_mask_count(unsigned(_mm_movemask_ps(_mm_andnot_ps(invalid_left,crossed))));
        last=_mm_cvtss_f32(_mm_shuffle_ps(left,left,_MM_SHUFFLE(3,3,3,3)));
    }
    alignas(16) float levels[4]{};
    _mm_store_ps(levels,peak);
    const auto p=(std::max)({levels[0],levels[1],levels[2],levels[3]});
    const auto tail=measure_stereo_scalar(x.subspan(i),last);
    out.non_silent+=tail.non_silent;
    out.rising+=tail.rising;
    out.peak_millionths=(std::max)(tail.peak_millionths,std::uint64_t((std::min)(p,1000.f)*1000000.f));
    out.last_left=tail.last_left;
    return out;
#else
    return measure_stereo_scalar(x,previous);
#endif
}
} // namespace owned_audio_levels
