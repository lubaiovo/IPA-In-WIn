#pragma once
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <limits>
#include <span>
#include <stdexcept>

#if !defined(IPA_AUDIO_LEVELS_FORCE_SCALAR) && !defined(_M_ARM64EC) && !defined(__arm64ec__) && (defined(_M_X64) || (defined(__x86_64__) && defined(__SSE2__)))
#include <emmintrin.h>
#define IPA_INTERNAL_AUDIO_LEVELS_SSE2 1
#endif

namespace ipa::audio_cycle_levels {
struct Levels {
    std::uint64_t non_silent=0,rising=0,peak_millionths=0;
    float last_left=0;
};
inline bool finite_lane(float value) noexcept {
    static_assert(sizeof(float)==sizeof(std::uint32_t) && std::numeric_limits<float>::is_iec559);
    return (std::bit_cast<std::uint32_t>(value)&0x7f800000u)!=0x7f800000u;
}

// Source telemetry, not PCM activity. A finite fractional sample still
// describes the source even when it would truncate to zero in PCM16 or
// when the CPU's arithmetic compares subnormals as zero.
inline constexpr std::uint32_t magnitude_bits(std::uint32_t bits) noexcept {
    return bits&0x7fffffffu;
}
inline constexpr bool negative_finite_nonzero(std::uint32_t bits) noexcept {
    return bits>0x80000000u && bits<0xff800000u;
}
#ifdef IPA_AUDIO_LEVELS_ROUTE_TEST_COUNTS
namespace test_route {
struct Counts { std::size_t vector_blocks=0,scalar_calls=0,scalar_frames=0; };
inline thread_local Counts seen;
}
#endif

inline Levels measure_stereo_scalar(std::span<const float> source,float previous_left) {
    if (source.size()%2) throw std::invalid_argument("partial stereo cycle frame");
#ifdef IPA_AUDIO_LEVELS_ROUTE_TEST_COUNTS
    ++test_route::seen.scalar_calls;
    test_route::seen.scalar_frames+=source.size()/2;
#endif
    Levels result;
    result.last_left=finite_lane(previous_left) ? previous_left : 0.f;
    float peak=0.f;
    for (std::size_t i=0;i<source.size();i+=2) {
        const float left=source[i],right=source[i+1];
        const bool valid_left=finite_lane(left),valid_right=finite_lane(right);
        const auto lb=std::bit_cast<std::uint32_t>(left),rb=std::bit_cast<std::uint32_t>(right);
        result.non_silent+=(valid_left && magnitude_bits(lb)) || (valid_right && magnitude_bits(rb));
        if (valid_left) {
            result.rising+=negative_finite_nonzero(std::bit_cast<std::uint32_t>(result.last_left)) &&
                           !negative_finite_nonzero(lb);
            result.last_left=left;
            peak=(std::max)(peak,std::fabs(left));
        } else {
            // An invalid left sample breaks adjacency, not a transition to zero.
            result.last_left=0.f;
        }
        if (valid_right) peak=(std::max)(peak,std::fabs(right));
    }
    result.peak_millionths=std::uint64_t((std::min)(peak,1000.f)*1000000.f);
    return result;
}
// This selector also exposes the narrow dispatch decision to owned probes.
// x64 has SSE2. Scalar remains available for short/odd and unsupported builds.
inline constexpr bool vector_for(std::size_t values) noexcept {
#ifdef IPA_INTERNAL_AUDIO_LEVELS_SSE2
    return values>=8 && !(values%2);
#else
    (void)values;
    return false;
#endif
}

#ifdef IPA_INTERNAL_AUDIO_LEVELS_SSE2
namespace detail {
inline unsigned stereo_mask_count(unsigned lanes) noexcept {
    const auto any=(lanes|(lanes>>1))&5;
    return (any&1)+(any>>2);
}
inline unsigned four_mask_count(unsigned m) noexcept {return (m&1)+((m>>1)&1)+((m>>2)&1)+((m>>3)&1);}
inline Levels measure_stereo_sse2(std::span<const float> x,float previous) {
    if (!vector_for(x.size())) return measure_stereo_scalar(x,previous);
    const auto zero=_mm_setzero_ps();
    const auto zero_bits=_mm_setzero_si128();
    const auto exponent=_mm_set1_epi32(0x7f800000);
    const auto magmask=_mm_set1_epi32(0x7fffffff);
    const auto minus_zero=_mm_set1_epi32((std::numeric_limits<std::int32_t>::min)());
    // Exponent-invalid lanes have already been cleared to zero.
    const auto negative=[&](__m128i v) noexcept {
        return _mm_andnot_si128(_mm_cmpeq_epi32(v,minus_zero),_mm_cmpgt_epi32(zero_bits,v));
    };
    auto peak=zero;
    Levels out;
    float last=finite_lane(previous)?previous:0.f;
    std::size_t i=0;
    for (;x.size()-i>=8;i+=8) {
#ifdef IPA_AUDIO_LEVELS_ROUTE_TEST_COUNTS
        ++test_route::seen.vector_blocks;
#endif
        const auto a=_mm_castps_si128(_mm_loadu_ps(x.data()+i));
        const auto b=_mm_castps_si128(_mm_loadu_ps(x.data()+i+4));
        const auto ia=_mm_cmpeq_epi32(_mm_and_si128(a,exponent),exponent);
        const auto ib=_mm_cmpeq_epi32(_mm_and_si128(b,exponent),exponent);
        const auto fa=_mm_andnot_si128(ia,a),fb=_mm_andnot_si128(ib,b);
        const auto f=_mm_castsi128_ps(fa), g=_mm_castsi128_ps(fb);
        const auto ma=_mm_and_si128(magmask,fa),mb=_mm_and_si128(magmask,fb);
        out.non_silent+=stereo_mask_count(unsigned(_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpgt_epi32(ma,zero_bits)))))+
                       stereo_mask_count(unsigned(_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpgt_epi32(mb,zero_bits)))));
        peak=_mm_max_ps(peak,_mm_max_ps(_mm_castsi128_ps(ma),_mm_castsi128_ps(mb)));
        const auto left=_mm_shuffle_ps(f,g,_MM_SHUFFLE(2,0,2,0));
        const auto invalid_left=_mm_shuffle_ps(_mm_castsi128_ps(ia),_mm_castsi128_ps(ib),_MM_SHUFFLE(2,0,2,0));
        const auto shift=_mm_castsi128_ps(_mm_slli_si128(_mm_castps_si128(left),4));
        const auto prior=_mm_move_ss(shift,_mm_set_ss(last));
        const auto suppress=_mm_or_si128(_mm_castps_si128(invalid_left),negative(_mm_castps_si128(left)));
        const auto crossed=_mm_andnot_si128(suppress,negative(_mm_castps_si128(prior)));
        out.rising+=four_mask_count(unsigned(_mm_movemask_ps(_mm_castsi128_ps(crossed))));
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
}
} // namespace detail
#endif

inline Levels measure_stereo(std::span<const float> source,float previous_left) {
#ifdef IPA_INTERNAL_AUDIO_LEVELS_SSE2
    return detail::measure_stereo_sse2(source,previous_left);
#else
    return measure_stereo_scalar(source,previous_left);
#endif
}

} // namespace ipa::audio_cycle_levels

#ifdef IPA_INTERNAL_AUDIO_LEVELS_SSE2
#undef IPA_INTERNAL_AUDIO_LEVELS_SSE2
#endif
