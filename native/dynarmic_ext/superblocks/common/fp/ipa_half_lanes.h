#pragma once
// ipa-runner: eight half-precision a + b * c at once, for the helper that translated code calls when a lane is
// outside its inline path (emit_x64_floating_point.cpp TryEmitIpaHalfArithmetic). That path gives the whole vector
// to the helper as soon as one lane is at or below 2^-14, which quiet sound through an FP16 network does nearly
// always: libBNNS 0x1f437d4dc under AUVoiceIO spent three quarters of an audio cycle in FPMulAdd<u16>.
//
// Only a helper: no translated code depends on this file (translator_identity.cmake leaves it out).

#include <immintrin.h>

#include <array>

#include <mcl/stdint.hpp>

#include "dynarmic/common/fp/fpcr.h"
#include "dynarmic/common/fp/fpsr.h"
#include "dynarmic/common/fp/op/FPMulAdd.h"
#include "dynarmic/common/fp/rounding_mode.h"

#ifdef _MSC_VER
#    define IPA_HALF_LANES_TARGET
#else
#    define IPA_HALF_LANES_TARGET __attribute__((target("avx2,f16c")))
#endif

namespace Dynarmic::FP {

// Round to nearest even, IEEE halves, no flush to zero, no trapped exceptions: the modes HalfMulAddLanes knows.
inline bool HalfLanesSupport(FPCR fpcr) {
    constexpr u32 trap_enables = 0x9F00;
    return !fpcr.AHP() && !fpcr.FZ16() && fpcr.RMode() == RoundingMode::ToNearest_TieEven && !(fpcr.Value() & trap_enables);
}

// Same results and cumulative flags as FPMulAdd<u16> for each lane. Needs AVX2 and F16C.
//
// A product of two halves has 22 significant bits and an exponent from -48 to 31: exact in single precision, as is
// the error of adding the third (Knuth's TwoSum). With the sum rounded to odd instead, 24 bits are enough for the
// rounding to the 11 bits of a half, or to the fewer of a subnormal one, to be the only one.
IPA_HALF_LANES_TARGET
inline void HalfMulAddLanes(std::array<u16, 8>& result, const std::array<u16, 8>& addend, const std::array<u16, 8>& op1,
                            const std::array<u16, 8>& op2, FPCR fpcr, FPSR& fpsr) {
    const u32 guest_mxcsr = _mm_getcsr(); // its sticky flags are part of the guest's FPSR; these sums must not add to them
    const auto load = [](const std::array<u16, 8>& lanes) IPA_HALF_LANES_TARGET {
        return _mm256_cvtph_ps(_mm_loadu_si128(reinterpret_cast<const __m128i*>(lanes.data())));
    };
    const __m256 a = load(addend);
    const __m256 p = _mm256_mul_ps(load(op1), load(op2));
    const __m256 sum = _mm256_add_ps(p, a);
    const __m256 part = _mm256_sub_ps(sum, p);
    const __m256 error = _mm256_add_ps(_mm256_sub_ps(p, _mm256_sub_ps(sum, part)), _mm256_sub_ps(a, part));

    const __m256i s = _mm256_castps_si256(sum), one = _mm256_set1_epi32(1);
    const __m256i magnitude_mask = _mm256_set1_epi32(0x7fffffff), infinity = _mm256_set1_epi32(0x7f800000);
    const __m256i rounded = _mm256_castps_si256(_mm256_cmp_ps(error, _mm256_setzero_ps(), _CMP_NEQ_OQ));
    const __m256i even = _mm256_cmpeq_epi32(_mm256_and_si256(s, one), _mm256_setzero_si256());
    // The odd neighbour lies on the side of the error: away from zero when the signs agree.
    const __m256i step = _mm256_or_si256(_mm256_srai_epi32(_mm256_xor_si256(s, _mm256_castps_si256(error)), 31), one);
    const __m256i odd = _mm256_add_epi32(s, _mm256_and_si256(step, _mm256_and_si256(rounded, even)));

    const __m128i halves = _mm256_cvtps_ph(_mm256_castsi256_ps(odd), _MM_FROUND_TO_NEAREST_INT);
    const __m256 back = _mm256_cvtph_ps(halves);
    const __m256i magnitude = _mm256_and_si256(odd, magnitude_mask);
    // Infinities and NaNs, given or made: operand order and payloads are FPMulAdd's business.
    const __m256i special = _mm256_cmpgt_epi32(_mm256_and_si256(s, magnitude_mask), _mm256_sub_epi32(infinity, one));
    const __m256i inexact = _mm256_andnot_si256(special, _mm256_castps_si256(_mm256_cmp_ps(back, _mm256_castsi256_ps(odd), _CMP_NEQ_UQ)));
    // FPRound: tiny is decided before rounding, and an underflow is a tiny result that is also inexact.
    const __m256i tiny = _mm256_and_si256(inexact, _mm256_cmpgt_epi32(_mm256_set1_epi32(0x38800000), magnitude));
    const __m256i overflow = _mm256_and_si256(inexact, _mm256_cmpeq_epi32(_mm256_and_si256(_mm256_castps_si256(back), magnitude_mask), infinity));
    const int inexact_lanes = _mm256_movemask_epi8(inexact), tiny_lanes = _mm256_movemask_epi8(tiny);
    const int overflow_lanes = _mm256_movemask_epi8(overflow);
    const int special_lanes = _mm256_movemask_ps(_mm256_castsi256_ps(special));
    alignas(16) std::array<u16, 8> out;
    _mm_store_si128(reinterpret_cast<__m128i*>(out.data()), halves);
    _mm256_zeroupper();
    _mm_setcsr(guest_mxcsr);

    if (inexact_lanes) fpsr.IXC(true);
    if (tiny_lanes) fpsr.UFC(true);
    if (overflow_lanes) fpsr.OFC(true);
    for (size_t i = 0; special_lanes >> i; ++i)
        if ((special_lanes >> i) & 1) out[i] = FPMulAdd<u16>(addend[i], op1[i], op2[i], fpcr, fpsr);
    result = out;
}

}  // namespace Dynarmic::FP
