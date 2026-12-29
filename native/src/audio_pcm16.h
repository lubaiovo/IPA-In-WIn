#pragma once
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>

#if !defined(_M_ARM64EC) && (defined(_M_X64) || defined(__SSE2__))
#include <emmintrin.h>
#define IPA_AUDIO_PCM_SSE2 1
#endif

namespace ipa {
namespace audio_pcm_detail {
// Mono/stereo frames already owned by the caller. Return the number of frames
// whose quantized samples were nonzero before optional host-side muting.
inline uint64_t scalar(const float* source, int16_t* dest, std::size_t frames,
                             unsigned channels, bool muted) noexcept {
    uint64_t audible=0;
    for (std::size_t frame=0;frame<frames;++frame) {
        bool nonzero=false;
        for (unsigned ch=0;ch<channels;++ch) {
            const auto i=frame*channels+ch;
            const float value=source[i];
            // Match the vector path: clamp first so finite extremes do not
            // overflow the multiplication before saturating to PCM16.
            const int16_t sample=std::isfinite(value)
                ? int16_t(std::clamp(value,-1.0f,32767.0f/32768.0f)*32768.0f) : int16_t(0);
            nonzero|=sample!=0;
            dest[i]=muted ? int16_t(0) : sample;
        }
        audible+=nonzero;
    }
    return audible;
}
inline bool uses_vector(std::size_t frames,unsigned channels) noexcept {
#if defined(IPA_AUDIO_PCM_SSE2)
    static const bool force_scalar=std::getenv("IPA_AUDIO_PCM_FORCE_SCALAR")!=nullptr;
    return !force_scalar && ((channels==1 && frames>=8) || (channels==2 && frames>=4));
#else
    (void)frames;
    (void)channels;
    return false;
#endif
}

#if defined(IPA_AUDIO_PCM_SSE2)
inline unsigned mask_bits(unsigned bits) noexcept {
    // Popcount of the 16 movemask bits without requiring an ISA beyond SSE2.
    bits-=(bits>>1)&0x5555u;
    bits=(bits&0x3333u)+((bits>>2)&0x3333u);
    bits=(bits+(bits>>4))&0x0f0fu;
    return (bits+(bits>>8))&31u;
}
inline __m128i quantize4(const float* source) noexcept {
    const auto exponent=_mm_set1_epi32(0x7f800000);
    const auto bits=_mm_castps_si128(_mm_loadu_ps(source));
    const auto nonfinite=_mm_cmpeq_epi32(_mm_and_si128(bits,exponent),exponent);
    // Match scalar clipping and truncation. Preclip so enormous finite
    // samples saturate without first overflowing in a floating multiply.
    const auto finite=_mm_castsi128_ps(_mm_andnot_si128(nonfinite,bits));
    const auto clipped=_mm_max_ps(_mm_set1_ps(-1.f),_mm_min_ps(finite,_mm_set1_ps(32767.f/32768.f)));
    return _mm_cvttps_epi32(_mm_mul_ps(clipped,_mm_set1_ps(32768.f)));
}
template<unsigned Channels,bool Muted>
inline uint64_t batch(const float* source,int16_t* dest,std::size_t frames) noexcept {
    constexpr unsigned block_frames=8/Channels;
    const auto zero=_mm_setzero_si128();
    uint64_t audible=0;
    std::size_t i=0;
    for (;frames-i>=block_frames;i+=block_frames) {
        const auto p=i*Channels;
        const auto pcm=_mm_packs_epi32(quantize4(source+p),quantize4(source+p+4));
        // A 16-bit lane is one mono frame. A pair of lanes is one
        // stereo frame: count silence only if both channels quantize to zero.
        const auto silent=Channels==1 ? _mm_cmpeq_epi16(pcm,zero) : _mm_cmpeq_epi32(pcm,zero);
        audible+=block_frames-mask_bits(unsigned(_mm_movemask_epi8(silent)))/(2*Channels);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(dest+p),Muted ? zero : pcm);
    }
    return audible+scalar(source+i*Channels,dest+i*Channels,frames-i,Channels,Muted);
}
#endif
} // namespace audio_pcm_detail

inline uint64_t audio_pcm16(const float* source,int16_t* dest,std::size_t frames,
                             unsigned channels,bool muted) noexcept {
#if defined(IPA_AUDIO_PCM_SSE2)
    using namespace audio_pcm_detail;
    if (uses_vector(frames,channels)) {
        if (channels==1) return muted ? batch<1,true>(source,dest,frames) : batch<1,false>(source,dest,frames);
        return muted ? batch<2,true>(source,dest,frames) : batch<2,false>(source,dest,frames);
    }
#endif
    return audio_pcm_detail::scalar(source,dest,frames,channels,muted);
}
} // namespace ipa
#if defined(IPA_AUDIO_PCM_SSE2)
#undef IPA_AUDIO_PCM_SSE2
#endif
