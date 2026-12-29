// BC7 (Direct3D 11 functional specification 19.5.14): mode 6 for all blocks (one line through RGBA, 16 steps), and for
// blocks that it does not fit: opaque ones in mode 1 (two lines through RGB, 8 steps, 64 ways to share out the texels), the
// others in mode 5 (one line through RGB and one through alpha, 4 steps each). Eight blocks at a time, one in each lane.
#include "bc7_encode.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <immintrin.h>
#include <intrin.h>
#include <ppl.h>

namespace ipa {
namespace {
using V = __m256;
using I = __m256i;
struct Texels { V c[4][16]; }; // R, G, B, A
struct Mask { V of[16]; };     // all bits of the texels of a subset
struct Line { V from[4], to[4]; };
struct Fit { V from[4], to[4], index[16], error; };

V all(float v) { return _mm256_set1_ps(v); }
V clamp(V v, float low, float high) { return _mm256_min_ps(_mm256_max_ps(v, all(low)), all(high)); }
V choose(V no, V yes, V where) { return _mm256_blendv_ps(no, yes, where); }
V less(V a, V b) { return _mm256_cmp_ps(a, b, _CMP_LT_OQ); }
V whole(V v) { return _mm256_floor_ps(_mm256_add_ps(v, all(0.5f))); }
V squared(V a, V b) { const V d = _mm256_sub_ps(a, b); return _mm256_mul_ps(d, d); }
void keep(Fit& best, const Fit& next, V where, int first, int channels) {
    for (int i = first; i < channels; ++i) best.from[i] = choose(best.from[i], next.from[i], where), best.to[i] = choose(best.to[i], next.to[i], where);
    for (int i = 0; i < 16; ++i) best.index[i] = choose(best.index[i], next.index[i], where);
    best.error = choose(best.error, next.error, where);
}

struct Sums { V count, mean[4]; };

// The line through the texels of `mask` (all of them when null) that is nearest to them.
Line principal(const Texels& t, const Mask* mask, int channels, Sums& sums) {
    const V zero = _mm256_setzero_ps(), one = all(1);
    sums.count = all(16);
    if (mask) {
        sums.count = zero;
        for (int k = 0; k < 16; ++k) sums.count = _mm256_add_ps(sums.count, _mm256_and_ps(mask->of[k], one));
    }
    const V inverse = _mm256_div_ps(one, sums.count);
    V d[4][16], cov[4][4], axis[4];
    for (int i = 0; i < channels; ++i) {
        V sum = zero;
        for (int k = 0; k < 16; ++k) sum = _mm256_add_ps(sum, mask ? _mm256_and_ps(t.c[i][k], mask->of[k]) : t.c[i][k]);
        const V mean = sums.mean[i] = _mm256_mul_ps(sum, inverse);
        for (int k = 0; k < 16; ++k) {
            d[i][k] = _mm256_sub_ps(t.c[i][k], mean);
            if (mask) d[i][k] = _mm256_and_ps(d[i][k], mask->of[k]);
        }
    }
    for (int i = 0; i < channels; ++i) for (int j = i; j < channels; ++j) {
        V sum = zero;
        for (int k = 0; k < 16; ++k) sum = _mm256_fmadd_ps(d[i][k], d[j][k], sum);
        cov[i][j] = cov[j][i] = sum;
    }
    V widest = cov[0][0];
    for (int i = 0; i < channels; ++i) axis[i] = cov[0][i];
    for (int j = 1; j < channels; ++j) {
        const V wider = less(widest, cov[j][j]);
        widest = choose(widest, cov[j][j], wider);
        for (int i = 0; i < channels; ++i) axis[i] = choose(axis[i], cov[j][i], wider);
    }
    const V magnitude = _mm256_castsi256_ps(_mm256_set1_epi32(0x7fffffff));
    for (int n = 0; n < 4; ++n) {
        V next[4], scale = all(1e-9f);
        for (int i = 0; i < channels; ++i) {
            next[i] = _mm256_mul_ps(cov[i][0], axis[0]);
            for (int j = 1; j < channels; ++j) next[i] = _mm256_fmadd_ps(cov[i][j], axis[j], next[i]);
            scale = _mm256_max_ps(scale, _mm256_and_ps(next[i], magnitude));
        }
        scale = _mm256_div_ps(one, scale);
        for (int i = 0; i < channels; ++i) axis[i] = _mm256_mul_ps(next[i], scale);
    }
    V length = zero, low = zero, high = zero; // a texel of the other subset is at 0, between them
    for (int i = 0; i < channels; ++i) length = _mm256_fmadd_ps(axis[i], axis[i], length);
    for (int k = 0; k < 16; ++k) {
        V p = _mm256_mul_ps(d[0][k], axis[0]);
        for (int i = 1; i < channels; ++i) p = _mm256_fmadd_ps(d[i][k], axis[i], p);
        low = _mm256_min_ps(low, p), high = _mm256_max_ps(high, p);
    }
    const V scale = _mm256_and_ps(_mm256_div_ps(one, _mm256_max_ps(length, all(1e-6f))), less(all(1e-6f), length)); // none for one colour
    low = _mm256_mul_ps(low, scale), high = _mm256_mul_ps(high, scale);
    Line line;
    for (int i = 0; i < channels; ++i) {
        line.from[i] = clamp(_mm256_fmadd_ps(axis[i], low, sums.mean[i]), 0, 255);
        line.to[i] = clamp(_mm256_fmadd_ps(axis[i], high, sums.mean[i]), 0, 255);
    }
    return line;
}

// Each texel to its nearest step on the line through the channels from `first` to before `channels`. The error counts the
// rounding of the decoder. `refined`: the line that fits the texels best with these steps.
template <int first, int channels, int bits>
void assign(const Texels& t, const Mask* mask, Fit& fit, const Sums* sums, Line* refined) {
    constexpr float steps = float((1 << bits) - 1);
    const V zero = _mm256_setzero_ps();
    V d[4], along[4], length = zero, error = zero, w1 = zero, w2 = zero, wx[4]{zero, zero, zero, zero};
    for (int i = first; i < channels; ++i) d[i] = _mm256_sub_ps(fit.to[i], fit.from[i]), length = _mm256_fmadd_ps(d[i], d[i], length);
    const V scale = _mm256_and_ps(_mm256_div_ps(all(steps), _mm256_max_ps(length, all(1))), less(zero, length));
    V start = zero;
    for (int i = first; i < channels; ++i) along[i] = _mm256_mul_ps(d[i], scale), start = _mm256_fnmadd_ps(fit.from[i], along[i], start);
    for (int k = 0; k < 16; ++k) {
        V p = start;
        for (int i = first; i < channels; ++i) p = _mm256_fmadd_ps(t.c[i][k], along[i], p);
        const V index = _mm256_round_ps(clamp(p, 0, steps), _MM_FROUND_TO_NEAREST_INT | _MM_FROUND_NO_EXC);
        fit.index[k] = index;
        // The weights of the specification: 64 i / steps, rounded. A quarter keeps the exact ones above their whole number.
        V w = _mm256_mul_ps(_mm256_floor_ps(_mm256_fmadd_ps(index, all(64 / steps), all(((steps - 1) / 2 + 0.25f) / steps))), all(1.0f / 64)), e = zero;
        for (int i = first; i < channels; ++i) {
            const V off = _mm256_sub_ps(whole(_mm256_fmadd_ps(w, d[i], fit.from[i])), t.c[i][k]);
            e = _mm256_fmadd_ps(off, off, e);
        }
        if (mask) e = _mm256_and_ps(e, mask->of[k]), w = _mm256_and_ps(w, mask->of[k]);
        error = _mm256_add_ps(error, e);
        if (!refined) continue;
        w1 = _mm256_add_ps(w1, w), w2 = _mm256_fmadd_ps(w, w, w2);
        for (int i = first; i < channels; ++i) wx[i] = _mm256_fmadd_ps(w, t.c[i][k], wx[i]);
    }
    fit.error = error;
    if (!refined) return;
    // Least squares, with a = 1 - w and b = w: the sums of aa, ab, bb, ax and bx.
    const V ab = _mm256_sub_ps(w1, w2), aa = _mm256_sub_ps(sums->count, _mm256_add_ps(w1, ab));
    const V determinant = _mm256_fmsub_ps(aa, w2, _mm256_mul_ps(ab, ab)), one_step = less(determinant, all(1e-3f));
    const V inverse = _mm256_div_ps(all(1), _mm256_max_ps(determinant, all(1e-3f)));
    for (int i = first; i < channels; ++i) {
        const V ax = _mm256_fmsub_ps(sums->mean[i], sums->count, wx[i]);
        refined->from[i] = choose(clamp(_mm256_mul_ps(_mm256_fmsub_ps(ax, w2, _mm256_mul_ps(wx[i], ab)), inverse), 0, 255), fit.from[i], one_step);
        refined->to[i] = choose(clamp(_mm256_mul_ps(_mm256_fmsub_ps(wx[i], aa, _mm256_mul_ps(ax, ab)), inverse), 0, 255), fit.to[i], one_step);
    }
}

// Mode 6: 7 bits of a channel and one more that the channels of an end share. The ends of the alpha range stay exact:
// an opaque texel must not become translucent.
void end6(const V given[4], V alpha, V out[4]) {
    const V solid = _mm256_and_ps(_mm256_cmp_ps(alpha, all(255), _CMP_EQ_OQ), less(all(250), given[3]));
    const V clear = _mm256_and_ps(_mm256_cmp_ps(alpha, all(0), _CMP_EQ_OQ), less(given[3], all(5)));
    const V v[4] = {given[0], given[1], given[2], choose(_mm256_andnot_ps(clear, given[3]), all(255), solid)};
    V q[2][4], error[2] = {_mm256_and_ps(solid, all(1e30f)), _mm256_and_ps(clear, all(1e30f))};
    for (int p = 0; p < 2; ++p) for (int i = 0; i < 4; ++i) {
        q[p][i] = _mm256_fmadd_ps(clamp(whole(_mm256_mul_ps(_mm256_sub_ps(v[i], all(float(p))), all(0.5f))), 0, 127), all(2), all(float(p)));
        error[p] = _mm256_add_ps(error[p], squared(q[p][i], v[i]));
    }
    const V odd = less(error[1], error[0]);
    for (int i = 0; i < 4; ++i) out[i] = choose(q[0][i], q[1][i], odd);
}
void quantize6(const Line& l, V low, V high, Fit& f) {
    const V falls = less(l.to[3], l.from[3]);
    end6(l.from, choose(low, high, falls), f.from);
    end6(l.to, choose(high, low, falls), f.to);
}

// Mode 1: 6 bits of a channel and one that both ends of a subset share; the decoder repeats the first bit after them.
void quantize1(const Line& l, Fit& f) {
    V from[2][3], to[2][3], error[2];
    for (int p = 0; p < 2; ++p) {
        error[p] = _mm256_setzero_ps();
        const auto near = [&](V v) {
            const V seven = _mm256_fmadd_ps(clamp(whole(_mm256_fmsub_ps(v, all(127.0f / 510), all(p * 0.5f))), 0, 63), all(2), all(float(p)));
            const V e = _mm256_fmadd_ps(seven, all(2), _mm256_floor_ps(_mm256_mul_ps(seven, all(1.0f / 64))));
            error[p] = _mm256_add_ps(error[p], squared(e, v));
            return e;
        };
        for (int i = 0; i < 3; ++i) from[p][i] = near(l.from[i]), to[p][i] = near(l.to[i]);
    }
    const V odd = less(error[1], error[0]);
    for (int i = 0; i < 3; ++i) f.from[i] = choose(from[0][i], from[1][i], odd), f.to[i] = choose(to[0][i], to[1][i], odd);
}

// Mode 5: 7 bits of a channel, of which the decoder repeats the first, and 8 bits of alpha.
void quantize5(const Line& l, Fit& f) {
    const auto near = [](V v) {
        const V q = whole(_mm256_mul_ps(v, all(127.0f / 255)));
        return _mm256_fmadd_ps(q, all(2), _mm256_floor_ps(_mm256_mul_ps(q, all(1.0f / 64))));
    };
    for (int i = 0; i < 3; ++i) f.from[i] = near(l.from[i]), f.to[i] = near(l.to[i]);
}

struct Bits {
    uint64_t word[2]{};
    unsigned at = 0;
    void put(uint64_t value, unsigned count) {
        word[at >> 6] |= value << (at & 63);
        if ((at & 63) + count > 64) word[1] |= value >> (64 - (at & 63));
        at += count;
    }
};

// 19.5.14: the texels of the second subset of each partition, and the texel of it whose index has one bit less.
constexpr uint16_t partitions[64] = {
    0xCCCC, 0x8888, 0xEEEE, 0xECC8, 0xC880, 0xFEEC, 0xFEC8, 0xEC80, 0xC800, 0xFFEC, 0xFE80, 0xE800, 0xFFE8, 0xFF00, 0xFFF0, 0xF000,
    0xF710, 0x008E, 0x7100, 0x08CE, 0x008C, 0x7310, 0x3100, 0x8CCE, 0x088C, 0x3110, 0x6666, 0x366C, 0x17E8, 0x0FF0, 0x718E, 0x399C,
    0xAAAA, 0xF0F0, 0x5A5A, 0x33CC, 0x3C3C, 0x55AA, 0x9696, 0xA55A, 0x73CE, 0x13C8, 0x324C, 0x3BDC, 0x6996, 0xC33C, 0x9966, 0x0660,
    0x0272, 0x04E4, 0x4E40, 0x2720, 0xC936, 0x936C, 0x39C6, 0x639C, 0x9336, 0x9CC6, 0x817E, 0xE718, 0xCCF0, 0x0FCC, 0x7744, 0xEE22};
constexpr uint8_t anchors[64] = {15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 2, 8, 2, 2, 8, 8, 15, 2, 8, 2, 2, 8, 8, 2, 2,
                                 15, 15, 6, 8, 2, 8, 15, 15, 2, 8, 2, 2, 2, 15, 15, 6, 6, 2, 6, 8, 15, 15, 2, 2, 15, 15, 15, 15, 15, 2, 2, 15};

I integer(V v) { return _mm256_cvtps_epi32(v); }
I shifted(V v, int left) { return _mm256_slli_epi32(integer(v), left); }
I joined(I a) { return a; }
template <class... More> I joined(I a, I b, More... more) { return joined(_mm256_or_si256(a, b), more...); }

void write6(Fit& f, uint8_t* const blocks[8], int count) {
    const V turn = less(all(7.5f), f.index[0]); // the first index has three bits
    for (int i = 0; i < 4; ++i) {
        const V from = f.from[i];
        f.from[i] = choose(from, f.to[i], turn), f.to[i] = choose(f.to[i], from, turn);
    }
    for (V& i : f.index) i = choose(i, _mm256_sub_ps(all(15), i), turn);
    V a[4], b[4]; // seven bits, and the last one
    for (int i = 0; i < 4; ++i) a[i] = _mm256_floor_ps(_mm256_mul_ps(f.from[i], all(0.5f))), b[i] = _mm256_floor_ps(_mm256_mul_ps(f.to[i], all(0.5f)));
    const V odd0 = _mm256_fnmadd_ps(a[0], all(2), f.from[0]), odd1 = _mm256_fnmadd_ps(b[0], all(2), f.to[0]);
    I third = joined(integer(odd1), shifted(f.index[0], 1)), fourth = integer(f.index[8]);
    for (int i = 1; i < 8; ++i) {
        const __m128i left = _mm_cvtsi32_si128(4 * i);
        third = _mm256_or_si256(third, _mm256_sll_epi32(integer(f.index[i]), left));
        fourth = _mm256_or_si256(fourth, _mm256_sll_epi32(integer(f.index[i + 8]), left));
    }
    alignas(32) uint32_t word[4][8];
    const I words[4] = {
        joined(_mm256_set1_epi32(64), shifted(a[0], 7), shifted(b[0], 14), shifted(a[1], 21), shifted(b[1], 28)),
        joined(_mm256_srli_epi32(integer(b[1]), 4), shifted(a[2], 3), shifted(b[2], 10), shifted(a[3], 17), shifted(b[3], 24), shifted(odd0, 31)), third, fourth};
    for (int i = 0; i < 4; ++i) _mm256_store_si256(reinterpret_cast<I*>(word[i]), words[i]);
    for (int n = 0; n < count; ++n) {
        const uint32_t block[4] = {word[0][n], word[1][n], word[2][n], word[3][n]};
        std::memcpy(blocks[n], block, 16);
    }
}

// One lane of a fit.
struct One {
    int from[4], to[4], index[16];
    One(const Fit& f, int lane, int first, int channels) {
        for (int i = first; i < channels; ++i) from[i] = int(f.from[i].m256_f32[lane]), to[i] = int(f.to[i].m256_f32[lane]);
        for (int i = 0; i < 16; ++i) index[i] = int(f.index[i].m256_f32[lane]);
    }
    void turn(int last) {
        std::swap(from, to);
        for (int& i : index) i = last - i;
    }
};

void write1(const Fit two[2], int lane, int partition, uint8_t block[16]) {
    const uint16_t second = partitions[partition];
    const int anchor = anchors[partition];
    One s[2] = {{two[0], lane, 0, 3}, {two[1], lane, 0, 3}};
    if (s[0].index[0] >= 4) s[0].turn(7);
    if (s[1].index[anchor] >= 4) s[1].turn(7);
    Bits b;
    b.put(2, 2), b.put(uint64_t(partition), 6);
    for (int i = 0; i < 3; ++i) for (const One& f : s) b.put(uint64_t(f.from[i] >> 2), 6), b.put(uint64_t(f.to[i] >> 2), 6);
    for (const One& f : s) b.put(uint64_t(f.from[0] >> 1 & 1), 1);
    for (int i = 0; i < 16; ++i) b.put(uint64_t(s[second >> i & 1].index[i]), i == 0 || i == anchor ? 2 : 3);
    std::memcpy(block, b.word, 16);
}

void write5(const Fit& rgb, const Fit& a, int lane, uint8_t block[16]) {
    One colour(rgb, lane, 0, 3), alpha(a, lane, 3, 4);
    if (colour.index[0] >= 2) colour.turn(3);
    if (alpha.index[0] >= 2) alpha.turn(3);
    Bits b;
    b.put(32, 6), b.put(0, 2);
    for (int i = 0; i < 3; ++i) b.put(uint64_t(colour.from[i] >> 1), 7), b.put(uint64_t(colour.to[i] >> 1), 7);
    b.put(uint64_t(alpha.from[3]), 8), b.put(uint64_t(alpha.to[3]), 8);
    for (const One* f : {&colour, &alpha}) for (int i = 0; i < 16; ++i) b.put(uint64_t(f->index[i]), i ? 2 : 1);
    std::memcpy(block, b.word, 16);
}

// The masks of eight words of 16 texels.
Mask subsets(I words) {
    Mask m;
    for (int k = 0; k < 16; ++k) {
        const I bit = _mm256_set1_epi32(1 << k);
        m.of[k] = _mm256_castsi256_ps(_mm256_cmpeq_epi32(_mm256_and_si256(words, bit), bit));
    }
    return m;
}

// The texels in two groups of similar colour: each to the nearer middle, twice. A word of texels in each lane.
I two_groups(const Texels& t, const V sum[3], I words) {
    const V zero = _mm256_setzero_ps();
    for (int n = 0; n < 2; ++n) {
        const Mask m = subsets(words);
        V count = zero, nearer[16];
        for (int k = 0; k < 16; ++k) count = _mm256_add_ps(count, _mm256_and_ps(m.of[k], all(1))), nearer[k] = zero;
        const V some = _mm256_and_ps(less(all(0.5f), count), less(count, all(15.5f)));
        const V in = _mm256_div_ps(all(1), _mm256_max_ps(count, all(1))), out = _mm256_div_ps(all(1), _mm256_max_ps(_mm256_sub_ps(all(16), count), all(1)));
        for (int i = 0; i < 3; ++i) {
            V part = zero;
            for (int k = 0; k < 16; ++k) part = _mm256_add_ps(part, _mm256_and_ps(m.of[k], t.c[i][k]));
            const V a = _mm256_mul_ps(part, in), b = _mm256_mul_ps(_mm256_sub_ps(sum[i], part), out);
            const V middle = _mm256_mul_ps(_mm256_add_ps(a, b), all(0.5f)), apart = _mm256_sub_ps(a, b);
            for (int k = 0; k < 16; ++k) nearer[k] = _mm256_fmadd_ps(_mm256_sub_ps(t.c[i][k], middle), apart, nearer[k]); // |x-b|^2 - |x-a|^2, halved
        }
        I next = _mm256_setzero_si256();
        for (int k = 0; k < 16; ++k) next = _mm256_or_si256(next, _mm256_and_si256(_mm256_castps_si256(less(zero, nearer[k])), _mm256_set1_epi32(1 << k)));
        words = _mm256_blendv_epi8(words, next, _mm256_castps_si256(some));
    }
    return words;
}

// The ways to share out the texels that are nearest to a word of them.
constexpr int tries = 2;
void nearest(uint16_t word, int ways[tries]) {
    const I nibble = _mm256_set1_epi8(15), ones = _mm256_setr_epi8(0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4, 0, 1, 1, 2, 1, 2, 2, 3, 1, 2, 2, 3, 2, 3, 3, 4);
    I key[4], way = _mm256_setr_epi16(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15);
    for (I& k : key) {
        const I off = _mm256_xor_si256(_mm256_loadu_si256(reinterpret_cast<const I*>(partitions + 16 * (&k - key))), _mm256_set1_epi16(short(word)));
        I bits = _mm256_add_epi8(_mm256_shuffle_epi8(ones, _mm256_and_si256(off, nibble)), _mm256_shuffle_epi8(ones, _mm256_and_si256(_mm256_srli_epi16(off, 4), nibble)));
        bits = _mm256_and_si256(_mm256_add_epi16(bits, _mm256_srli_epi16(bits, 8)), _mm256_set1_epi16(31));
        bits = _mm256_min_epi16(bits, _mm256_sub_epi16(_mm256_set1_epi16(16), bits));
        k = _mm256_or_si256(_mm256_slli_epi16(bits, 6), way);
        way = _mm256_add_epi16(way, _mm256_set1_epi16(16));
    }
    for (int n = 0; n < tries; ++n) {
        const I least = _mm256_min_epu16(_mm256_min_epu16(key[0], key[1]), _mm256_min_epu16(key[2], key[3]));
        const int found = _mm_cvtsi128_si32(_mm_minpos_epu16(_mm_min_epu16(_mm256_castsi256_si128(least), _mm256_extracti128_si256(least, 1)))) & 0xffff;
        ways[n] = found & 63;
        for (I& k : key) k = _mm256_or_si256(k, _mm256_cmpeq_epi16(k, _mm256_set1_epi16(short(found))));
    }
}

// Blocks that wait for the seven others of a mode.
struct Queue {
    alignas(32) uint8_t texels[8][64];
    uint8_t* block[8];
    float error[8];
    uint32_t halves[8]; // the texels in the second half of the steps of mode 6
    int count = 0;
};

Texels load(const uint8_t texels[8][64]) {
    Texels t;
    for (int h = 0; h < 2; ++h) {
        I r[8], s[8];
        for (int n = 0; n < 8; ++n) r[n] = _mm256_load_si256(reinterpret_cast<const I*>(texels[n] + h * 32));
        for (int n = 0; n < 8; n += 2) s[n] = _mm256_unpacklo_epi32(r[n], r[n + 1]), s[n + 1] = _mm256_unpackhi_epi32(r[n], r[n + 1]);
        for (int n = 0; n < 8; n += 4) {
            r[n] = _mm256_unpacklo_epi64(s[n], s[n + 2]), r[n + 1] = _mm256_unpackhi_epi64(s[n], s[n + 2]);
            r[n + 2] = _mm256_unpacklo_epi64(s[n + 1], s[n + 3]), r[n + 3] = _mm256_unpackhi_epi64(s[n + 1], s[n + 3]);
        }
        for (int k = 0; k < 8; ++k) { // texel k of the eight blocks
            const I one = r[k % 4], four = r[k % 4 + 4], byte = _mm256_set1_epi32(255); // four blocks each
            const I x = k < 4 ? _mm256_permute2x128_si256(one, four, 0x20) : _mm256_permute2x128_si256(one, four, 0x31);
            t.c[0][h * 8 + k] = _mm256_cvtepi32_ps(_mm256_and_si256(x, byte));
            t.c[1][h * 8 + k] = _mm256_cvtepi32_ps(_mm256_and_si256(_mm256_srli_epi32(x, 8), byte));
            t.c[2][h * 8 + k] = _mm256_cvtepi32_ps(_mm256_and_si256(_mm256_srli_epi32(x, 16), byte));
            t.c[3][h * 8 + k] = _mm256_cvtepi32_ps(_mm256_srli_epi32(x, 24));
        }
    }
    return t;
}

// Two lines through the colours, where it is better than the block in place.
void encode1(Queue& q) {
    const Texels t = load(q.texels);
    V sum[3];
    for (int i = 0; i < 3; ++i) {
        sum[i] = t.c[i][0];
        for (int k = 1; k < 16; ++k) sum[i] = _mm256_add_ps(sum[i], t.c[i][k]);
    }
    alignas(32) uint32_t groups[8];
    _mm256_store_si256(reinterpret_cast<I*>(groups), two_groups(t, sum, _mm256_loadu_si256(reinterpret_cast<const I*>(q.halves))));
    int ways[8][tries], best[8];
    for (int n = 0; n < 8; ++n) nearest(uint16_t(groups[n]), ways[n]), best[n] = -1;
    Fit kept[2];
    V error = _mm256_loadu_ps(q.error);
    for (int way = 0; way < tries; ++way) {
        alignas(32) uint32_t words[8];
        for (int n = 0; n < 8; ++n) words[n] = partitions[ways[n][way]];
        const I second = _mm256_load_si256(reinterpret_cast<const I*>(words));
        Fit two[2], next;
        V total = _mm256_setzero_ps();
        for (int s = 0; s < 2; ++s) {
            const Mask m = subsets(s ? second : _mm256_andnot_si256(second, _mm256_set1_epi32(0xffff)));
            Sums sums;
            Line line = principal(t, &m, 3, sums);
            quantize1(line, two[s]);
            assign<0, 3, 3>(t, &m, two[s], &sums, &line);
            quantize1(line, next);
            assign<0, 3, 3>(t, &m, next, nullptr, nullptr);
            keep(two[s], next, less(next.error, two[s].error), 0, 3);
            total = _mm256_add_ps(total, two[s].error);
        }
        const V better = less(total, error);
        const int lanes = _mm256_movemask_ps(better);
        if (!lanes) continue;
        error = choose(error, total, better);
        for (int s = 0; s < 2; ++s) way ? keep(kept[s], two[s], better, 0, 3) : void(kept[s] = two[s]);
        for (int n = 0; n < 8; ++n) if (lanes >> n & 1) best[n] = ways[n][way];
    }
    for (int n = 0; n < q.count; ++n) if (best[n] >= 0) write1(kept, n, best[n], q.block[n]);
    q.count = 0;
}

// Alpha that does not follow the colour: a mask, or the smoothness of a material.
void encode5(Queue& q) {
    const Texels t = load(q.texels);
    Fit colour, next, alpha;
    alpha.from[3] = alpha.to[3] = t.c[3][0];
    for (int k = 1; k < 16; ++k) alpha.from[3] = _mm256_min_ps(alpha.from[3], t.c[3][k]), alpha.to[3] = _mm256_max_ps(alpha.to[3], t.c[3][k]);
    assign<3, 4, 2>(t, nullptr, alpha, nullptr, nullptr);
    Sums sums;
    Line line = principal(t, nullptr, 3, sums);
    quantize5(line, colour);
    assign<0, 3, 2>(t, nullptr, colour, &sums, &line);
    quantize5(line, next);
    assign<0, 3, 2>(t, nullptr, next, nullptr, nullptr);
    keep(colour, next, less(next.error, colour.error), 0, 3);
    const int better = _mm256_movemask_ps(less(_mm256_add_ps(alpha.error, colour.error), _mm256_loadu_ps(q.error)));
    for (int n = 0; n < q.count; ++n) if (better >> n & 1) write5(colour, alpha, n, q.block[n]);
    q.count = 0;
}

void encode6(Queue& q, Queue& opaque, Queue& other) {
    const Texels t = load(q.texels);
    V low = t.c[3][0], high = low;
    for (int k = 1; k < 16; ++k) low = _mm256_min_ps(low, t.c[3][k]), high = _mm256_max_ps(high, t.c[3][k]);
    Fit best, next;
    Sums sums;
    Line line = principal(t, nullptr, 4, sums);
    quantize6(line, low, high, best);
    assign<0, 4, 4>(t, nullptr, best, &sums, &line);
    for (int n = 0; n < 2; ++n) {
        quantize6(line, low, high, next);
        assign<0, 4, 4>(t, nullptr, next, &sums, &line);
        const V better = less(next.error, best.error);
        if (!_mm256_movemask_ps(better)) break;
        keep(best, next, better, 0, 4);
    }
    // Two lines only where one is off by more than two steps of 255 in a channel, on average.
    const V solid = _mm256_cmp_ps(low, all(255), _CMP_EQ_OQ);
    const int two = _mm256_movemask_ps(_mm256_and_ps(solid, less(all(16 * 3 * 4), best.error)));
    const int apart = _mm256_movemask_ps(_mm256_and_ps(less(low, high), less(all(16 * 4 * 4), best.error)));
    I halves = _mm256_setzero_si256();
    for (int k = 0; k < 16 && two; ++k) halves = _mm256_or_si256(halves, _mm256_and_si256(_mm256_castps_si256(less(all(7.5f), best.index[k])), _mm256_set1_epi32(1 << k)));
    write6(best, q.block, q.count);
    for (int n = 0; n < q.count; ++n) {
        if (!((two | apart) >> n & 1)) continue;
        Queue& to = two >> n & 1 ? opaque : other;
        std::memcpy(to.texels[to.count], q.texels[n], 64);
        to.block[to.count] = q.block[n], to.error[to.count] = best.error.m256_f32[n], to.halves[to.count] = halves.m256i_u32[n];
        if (++to.count == 8) &to == &opaque ? encode1(to) : encode5(to);
    }
    q.count = 0;
}
}

const uint16_t* bc7_partitions() { return partitions; }

bool bc7_available() {
    static const bool available = [] {
        int basic[4], extended[4];
        __cpuidex(basic, 1, 0);
        __cpuidex(extended, 7, 0);
        const bool saved = (basic[2] >> 27 & 1) && (_xgetbv(0) & 6) == 6; // OSXSAVE, and the system keeps XMM and YMM
        return saved && (basic[2] >> 12 & 1) && (extended[1] >> 5 & 1);   // FMA, AVX2
    }();
    return available;
}

void encode_bc7(const uint8_t* texels, uint32_t width, uint32_t height, uint64_t pitch, uint8_t* blocks, uint64_t block_pitch) {
    const uint32_t columns = (width + 3) / 4, rows = (height + 3) / 4;
    const auto some = [&](uint32_t first, uint32_t last) {
        Queue all_blocks, opaque, other;
        for (Queue* q : {&all_blocks, &opaque, &other}) std::memset(q->texels, 0, sizeof q->texels), std::fill_n(q->error, 8, 0.0f), std::fill_n(q->halves, 8, 0u);
        for (uint32_t y = first; y < last; ++y) for (uint32_t x = 0; x < columns; ++x) {
            uint8_t* part = all_blocks.texels[all_blocks.count];
            for (uint32_t j = 0; j < 4; ++j) {
                const uint8_t* from = texels + std::min(y * 4 + j, height - 1) * pitch;
                if (x * 4 + 4 <= width) std::memcpy(part + j * 16, from + x * 16, 16);
                else for (uint32_t i = 0; i < 4; ++i) std::memcpy(part + j * 16 + i * 4, from + std::min(x * 4 + i, width - 1) * 4, 4);
            }
            all_blocks.block[all_blocks.count] = blocks + y * block_pitch + x * 16;
            if (++all_blocks.count == 8) encode6(all_blocks, opaque, other);
        }
        if (all_blocks.count) encode6(all_blocks, opaque, other);
        if (opaque.count) encode1(opaque);
        if (other.count) encode5(other);
    };
    if (uint64_t(columns) * rows < 1024) some(0, rows);
    else concurrency::parallel_for(0u, rows, 8u, [&](uint32_t first) { some(first, std::min(rows, first + 8)); });
}
}
