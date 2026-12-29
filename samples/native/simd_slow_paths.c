// Instructions that used to call the host for each element or operation, against plain integer code after the pseudocode
// of the Arm ARM (C7.2 and shared/functions/float): UADDLV, SADDLV, FCVTL, FCVTN (half), LD2/ST2/LD4/ST4, UQXTN, UQSHRN,
// UQRSHRN, FRINTA, FRINTX, FCVTAS, FCVTAU, USHL, SSHL, DC ZVA. Results, the bits above them, FPSR and page ends.
// With an argument it measures instead: nanoseconds for each instruction.
#include <mach/mach_time.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

typedef unsigned long long u64;
typedef __uint128_t u128;
static u64 seed = 88172645463325252ull;
static u64 next(void) { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; return seed; }

enum { IOC = 1, OFC = 4, UFC = 8, IXC = 16, FLAGS = 0x1f, EITHER = 0x100, QC = 1 << 27 };
enum { EVEN, UP, DOWN, ZERO, AWAY }; // the first four as in FPCR.RMode

static void set_fpcr(u64 v) { __asm__ volatile("msr fpcr, %0\n isb" :: "r"(v)); }
static void clear_fpsr(void) { __asm__ volatile("msr fpsr, xzr"); }
static u64 get_fpsr(void) { u64 v; __asm__ volatile("mrs %0, fpsr" : "=r"(v)); return v; }

#define FAIL(...) do { set_fpcr(0); printf("FAIL " __VA_ARGS__); printf("\n"); return 1; } while (0)

// ---- integer lanes ----
static u64 lane(const void* p, int bits, int i) {
    u64 v = 0;
    memcpy(&v, (const char*)p + i * bits / 8, (size_t)bits / 8);
    return v;
}
static void set_lane(void* p, int bits, int i, u64 v) { memcpy((char*)p + i * bits / 8, &v, (size_t)bits / 8); }
static int64_t extend(u64 v, int bits) { return (int64_t)(v << (64 - bits)) >> (64 - bits); }

static void fill(void* p, int bytes, int round) { // random, or lanes at the edges
    static const uint8_t edges[] = {0, 0, 1, 0x7f, 0x80, 0xff, 0xff, 0xfe};
    uint8_t* b = p;
    for (int i = 0; i < bytes; ++i) b[i] = round % 3 == 1 ? edges[next() % sizeof edges] : (uint8_t)(next() >> 24);
    if (round % 3 == 2) for (int i = 0; i < bytes; i += 2) if (next() & 1) b[i + 1] = 0; // small halves
}

#define ONE(op, d, s, in, out) \
    __asm__ volatile("ldr q1, [%0]\n ldr q0, [%1]\n " op " v0." d ", v1." s "\n str q0, [%1]" :: "r"(in), "r"(out) : "v0", "v1", "memory")

#define SUM(op, reg, lanes, from, to, count, sign) do { \
    u64 want[2] = {0, 0}, got[2]; \
    for (int i = 0; i < count; ++i) want[0] += sign ? (u64)extend(lane(in, from, i), from) : lane(in, from, i); \
    if (to < 64) want[0] &= (1ull << to) - 1; \
    __asm__ volatile("ldr q1, [%0]\n movi v0.16b, #255\n " op " " reg "0, v1." lanes "\n str q0, [%1]" :: "r"(in), "r"(got) : "v0", "v1", "memory"); \
    if (memcmp(want, got, 16)) FAIL(op " " lanes " of %016llx %016llx: %llx, not %llx", in[1], in[0], got[0], want[0]); \
} while (0)

static int sums(int round) {
    u64 in[2];
    fill(in, 16, round);
    SUM("uaddlv", "h", "8b", 8, 16, 8, 0); SUM("uaddlv", "h", "16b", 8, 16, 16, 0);
    SUM("uaddlv", "s", "4h", 16, 32, 4, 0); SUM("uaddlv", "s", "8h", 16, 32, 8, 0); SUM("uaddlv", "d", "4s", 32, 64, 4, 0);
    SUM("saddlv", "h", "8b", 8, 16, 8, 1); SUM("saddlv", "h", "16b", 8, 16, 16, 1);
    SUM("saddlv", "s", "4h", 16, 32, 4, 1); SUM("saddlv", "s", "8h", 16, 32, 8, 1); SUM("saddlv", "d", "4s", 32, 64, 4, 1);
    // The population count of a word, as libc++ has it.
    uint32_t bits;
    __asm__ volatile("fmov d0, %1\n cnt v0.8b, v0.8b\n uaddlv h0, v0.8b\n fmov %w0, s0" : "=r"(bits) : "r"(in[0]) : "v0");
    if (bits != (uint32_t)__builtin_popcountll(in[0])) FAIL("popcount of %llx: %u", in[0], bits);
    return 0;
}

// ---- saturating narrow ----
static int narrow_check(const char* name, int to, int shift, int rounded, const u64* in, const u64* before, const u64* lower, u64 fl,
                        const u64* upper, u64 fu) {
    u64 want[2] = {0, 0}, both[2];
    int saturated = 0;
    for (int i = 0; i < 64 / to; ++i) {
        const u128 v = ((u128)lane(in, 2 * to, i) + (rounded ? (u128)1 << (shift - 1) : 0)) >> shift;
        const u64 most = (1ull << to) - 1;
        saturated |= v > most;
        set_lane(want, to, i, v > most ? most : (u64)v);
    }
    both[0] = before[0]; both[1] = want[0];
    const u64 flag = saturated ? QC : 0;
    if (memcmp(lower, want, 16) || memcmp(upper, both, 16)) FAIL("%s to %d by %d of %016llx %016llx: %llx %llx, not %llx", name, to, shift, in[1], in[0], lower[0], upper[1], want[0]);
    if (fl != flag || fu != flag) FAIL("%s to %d by %d of %016llx %016llx: FPSR %llx %llx, not %llx", name, to, shift, in[1], in[0], fl, fu, flag);
    return 0;
}
#define NARROW(op, tail, d, d2, s, to, shift, rounded) do { \
    u64 lower[2] = {~0ull, ~0ull}, upper[2] = {before[0], before[1]}; \
    clear_fpsr(); ONE(op, d, s tail, in, lower); const u64 fl = get_fpsr(); \
    clear_fpsr(); ONE(op "2", d2, s tail, in, upper); const u64 fu = get_fpsr(); \
    if (narrow_check(op, to, shift, rounded, in, before, lower, fl, upper, fu)) return 1; \
} while (0)

static int narrows(int round) {
    u64 in[2], before[2] = {next(), next()};
    fill(in, 16, round);
    if (round % 5 == 0) for (int i = 0; i < 2; ++i) in[i] &= round % 10 ? 0x00ff00ff00ff00ffull : 0x0000ffff0000ffffull; // nothing saturates
    if (round % 5 == 1) in[next() & 1] &= 0xffffffffull;
    NARROW("uqxtn", "", "8b", "16b", "8h", 8, 0, 0); NARROW("uqxtn", "", "4h", "8h", "4s", 16, 0, 0); NARROW("uqxtn", "", "2s", "4s", "2d", 32, 0, 0);
    NARROW("uqshrn", ", #1", "8b", "16b", "8h", 8, 1, 0); NARROW("uqshrn", ", #8", "8b", "16b", "8h", 8, 8, 0);
    NARROW("uqshrn", ", #1", "4h", "8h", "4s", 16, 1, 0); NARROW("uqshrn", ", #16", "4h", "8h", "4s", 16, 16, 0);
    NARROW("uqshrn", ", #1", "2s", "4s", "2d", 32, 1, 0); NARROW("uqshrn", ", #32", "2s", "4s", "2d", 32, 32, 0);
    NARROW("uqrshrn", ", #1", "8b", "16b", "8h", 8, 1, 1); NARROW("uqrshrn", ", #8", "8b", "16b", "8h", 8, 8, 1);
    NARROW("uqrshrn", ", #1", "4h", "8h", "4s", 16, 1, 1); NARROW("uqrshrn", ", #16", "4h", "8h", "4s", 16, 16, 1);
    NARROW("uqrshrn", ", #1", "2s", "4s", "2d", 32, 1, 1); NARROW("uqrshrn", ", #32", "2s", "4s", "2d", 32, 32, 1);
    // QC stays until it is cleared.
    static const u64 large[2] = {~0ull, ~0ull}, small[2] = {0, 0};
    u64 out[2];
    clear_fpsr(); ONE("uqxtn", "8b", "8h", large, out); ONE("uqxtn", "8b", "8h", small, out);
    if (get_fpsr() != QC) FAIL("QC was lost");
    return 0;
}

// ---- shifts by a register ----
#define SHIFT(op, lanes, bits, count, sign) do { \
    u64 want[2] = {0, 0}, got[2]; \
    for (int i = 0; i < count; ++i) { \
        const int by = (int8_t)lane(b, bits, i); \
        const u64 v = lane(a, bits, i); \
        u64 r; \
        if (by >= 0) r = by >= bits ? 0 : v << by; \
        else if (sign) r = (u64)(extend(v, bits) >> (-by >= bits ? bits - 1 : -by)); \
        else r = -by >= bits ? 0 : v >> -by; \
        set_lane(want, bits, i, r); \
    } \
    __asm__ volatile("ldr q1, [%0]\n ldr q2, [%1]\n movi v0.16b, #255\n " op " v0." lanes ", v1." lanes ", v2." lanes "\n str q0, [%2]" \
                     :: "r"(a), "r"(b), "r"(got) : "v0", "v1", "v2", "memory"); \
    if (memcmp(want, got, 16)) FAIL(op " " lanes " of %016llx %016llx by %016llx %016llx: %016llx %016llx, not %016llx %016llx", a[1], a[0], b[1], b[0], got[1], got[0], want[1], want[0]); \
} while (0)

static int shifts(int round) {
    u64 a[2], b[2] = {next(), next()};
    fill(a, 16, round);
    if (round & 1) for (int i = 0; i < 16; ++i) ((int8_t*)b)[i] = (int8_t)((int)(next() % 41) - 20); // else mostly out of range
    if (round % 64 < 32) for (int i = 0; i < 8; ++i) ((int16_t*)b)[i] = (int16_t)((round / 64 * 8 + i) & 0xff); // every count
    SHIFT("ushl", "4h", 16, 4, 0); SHIFT("ushl", "8h", 16, 8, 0); SHIFT("sshl", "4h", 16, 4, 1); SHIFT("sshl", "8h", 16, 8, 1);
    SHIFT("ushl", "8b", 8, 8, 0); SHIFT("sshl", "16b", 8, 16, 1); SHIFT("ushl", "4s", 32, 4, 0); SHIFT("sshl", "4s", 32, 4, 1);
    return 0;
}

// ---- floating point: a value is (-1)^sign * m * 2^e ----
typedef struct { int sign, e, nan, quiet, inf; u64 m; } number;
static int flush; // FPCR.FZ: single and double inputs too small to be normal are zeros
static number unpack(u64 v, int bits, int fraction) {
    const int exponent_bits = bits - 1 - fraction, most = (1 << exponent_bits) - 1, bias = most >> 1;
    const int e = (int)(v >> fraction) & most;
    const u64 f = v & ((1ull << fraction) - 1);
    number n = {(int)(v >> (bits - 1)) & 1, (e ? e : 1) - bias - fraction, e == most && f, (int)(f >> (fraction - 1)) & 1, e == most && !f, e ? f | 1ull << fraction : f};
    if (flush && bits > 16 && !e) n.m = 0;
    return n;
}
// m * 2^e as an integer in the direction of mode; m < 2^64 and the result has to fit in 128 bits.
static u128 to_integer(u64 m, int e, int sign, int mode, int* inexact) {
    *inexact = 0;
    if (e >= 0) return (u128)m << (e > 64 ? 64 : e);
    if (e < -66) e = -66; // below a quarter all the same
    const u128 wide = (u128)m << 2;               // keeps a half apart from less when e == -66
    const int s = -e + 2;
    const u128 q = wide >> s, rest = wide - (q << s), half = (u128)1 << (s - 1);
    *inexact = rest != 0;
    int up = 0;
    if (mode == EVEN) up = rest > half || (rest == half && (q & 1));
    else if (mode == AWAY) up = rest >= half;
    else if (mode == UP) up = rest && !sign;
    else if (mode == DOWN) up = rest && sign;
    return q + (u128)up;
}

static u64 half_to_single(u64 v, int dn, u64* flags) {
    const number n = unpack(v, 16, 10);
    const u64 sign = (u64)n.sign << 31;
    if (n.nan) {
        if (!n.quiet) *flags |= IOC;
        return dn ? 0x7fc00000 : sign | 0x7fc00000 | (v & 0x3ff) << 13;
    }
    if (n.inf) return sign | 0x7f800000;
    if (!n.m) return sign;
    int e = n.e; u64 m = n.m;
    while (m < 1ull << 23) m <<= 1, --e;
    return sign | (u64)(e + 23 + 127) << 23 | (m & 0x7fffff);
}
static u64 single_to_half(u64 v, int dn, int mode, u64* flags) {
    const number n = unpack(v, 32, 23);
    const u64 sign = (u64)n.sign << 15;
    if (n.nan) {
        if (!n.quiet) *flags |= IOC;
        return dn ? 0x7e00 : sign | 0x7e00 | ((v >> 13) & 0x1ff);
    }
    if (n.inf) return sign | 0x7c00;
    if (!n.m) return sign;
    int e = n.e, inexact; u64 m = n.m;
    while (m < 1ull << 23) m <<= 1, --e;
    int result_e = e + 13;                 // of the last fraction bit of a half
    const int tiny = result_e < -24;       // before rounding, as Arm has it
    if (tiny) result_e = -24;
    u64 q = (u64)to_integer(m, e - result_e, n.sign, mode, &inexact);
    if (inexact) *flags |= IXC;
    // q counts units of the last place; the carry into the exponent comes by itself.
    u64 r = tiny ? q : ((u64)(result_e + 24) << 10) + q;
    // Rounded up to the least normal number: an underflow for Arm, which looks before rounding, and none for the host's
    // conversion, which looks after. Known and not asked for here.
    if (tiny && inexact) *flags |= r == 0x400 ? EITHER : UFC;
    if (r >= 0x7c00) {
        *flags |= OFC | IXC;
        r = mode == EVEN || (mode == UP && !n.sign) || (mode == DOWN && n.sign) ? 0x7c00 : 0x7bff;
    }
    return sign | r;
}

static u64 single_input(int round) {
    static const uint32_t edges[] = {0, 1, 0x7fffff, 0x800000, 0x33000000, 0x33000001, 0x33800000, 0x33c00000, 0x387fc000, 0x387fe000, 0x387fffff,
        0x38800000, 0x477fe000, 0x477fefff, 0x477ff000, 0x477fffff, 0x47800000, 0x7f7fffff, 0x7f800000, 0x7f800001, 0x7fbfffff, 0x7fc00000, 0x7fc12345,
        0x3f000000, 0x3effffff, 0x3f000001, 0x3f800000, 0x3fc00000, 0x40200000, 0x4affffff, 0x4b000000, 0x4b000001, 0x4effffff, 0x4f000000, 0x4f7fffff,
        0x4f800000, 0x5effffff, 0x5f000000, 0x5f7fffff, 0x5f800000, 0xcf000001, 0xdf000001};
    const u64 r = next();
    if (r % 4 == 0) return edges[(r >> 8) % (sizeof edges / 4)] ^ (r >> 60 & 1) << 31;
    if (r % 4 == 1) return (uint32_t)(r >> 32);
    const u64 low = r % 4 == 2 ? 100 : 120, count = r % 4 == 2 ? 48 : 46; // around a half, or around the integers
    return (r >> 63) << 31 | (low + (r >> 8) % count) << 23 | ((r >> 20) & 0x7fffff & (round & 1 ? ~0ull << (r >> 4 & 15) : ~0ull));
}
static u64 double_input(int round) {
    static const u64 edges[] = {0, 1, 0xfffffffffffffull, 0x3fe0000000000000ull, 0x3fdfffffffffffffull, 0x3fe0000000000001ull, 0x3ff0000000000000ull,
        0x3ff8000000000000ull, 0x4004000000000000ull, 0x432fffffffffffffull, 0x4330000000000000ull, 0x4330000000000001ull, 0x41dfffffffc00000ull,
        0x41dfffffffdfffffull, 0x41dfffffffe00000ull, 0x41e0000000000000ull, 0x41e0000000100000ull, 0x41e00000000fffffull, 0x41efffffffdfffffull, 0x41efffffffe00000ull,
        0x41efffffffefffffull, 0x41effffffff00000ull, 0x41f0000000000000ull, 0x43dfffffffffffffull, 0x43e0000000000000ull, 0x43e0000000000001ull, 0x43efffffffffffffull, 0x43f0000000000000ull,
        0x7fefffffffffffffull, 0x7ff0000000000000ull, 0x7ff0000000000001ull, 0x7ff8000000000000ull, 0x7ff8000012345678ull};
    const u64 r = next();
    if (r % 4 == 0) return edges[(r >> 8) % (sizeof edges / 8)] ^ (r >> 60 & 1) << 63;
    if (r % 4 == 1) return next();
    return (r >> 63) << 63 | (1016 + (r >> 8) % 74) << 52 | (next() >> 12 & (round & 1 ? ~0ull << (r >> 20 & 63) : ~0ull));
}

static u64 round_int(u64 v, int bits, int fraction, int mode, int exact, int dn, u64* flags) {
    const number n = unpack(v, bits, fraction);
    const u64 sign = (u64)n.sign << (bits - 1);
    const u64 infinity = ((1ull << (bits - 1 - fraction)) - 1) << fraction;
    if (n.nan) {
        if (!n.quiet) *flags |= IOC;
        return dn ? infinity | 1ull << (fraction - 1) : v | 1ull << (fraction - 1);
    }
    if (!n.m) return sign;
    if (n.inf || n.e >= 0) return v;
    int inexact;
    u64 q = (u64)to_integer(n.m, n.e, n.sign, mode, &inexact);
    if (exact && inexact) *flags |= IXC;
    if (!q) return sign;
    int e = 0;
    while (q < 1ull << fraction) q <<= 1, --e;
    return sign | ((u64)(e + fraction + (1 << (bits - 2 - fraction)) - 1) << fraction | (q & ((1ull << fraction) - 1)));
}
static u64 to_fixed(u64 v, int bits, int fraction, int to, int is_unsigned, int mode, u64* flags) {
    const number n = unpack(v, bits, fraction);
    if (n.nan) { *flags |= IOC; return 0; }
    const u128 most = is_unsigned ? ((u128)1 << to) - 1 : ((u128)1 << (to - 1)) - 1, least = is_unsigned ? 0 : (u128)1 << (to - 1);
    int inexact = 0;
    const u128 q = n.inf ? (u128)1 << 100 : to_integer(n.m, n.e, n.sign, mode, &inexact);
    u128 r = q;
    if (q > (n.sign ? least : most)) { *flags |= IOC; r = n.sign ? least : most; }
    else if (inexact) *flags |= IXC;
    if (n.sign) r = -r;
    return (u64)r & (to == 64 ? ~0ull : 0xffffffffull);
}

#define SCALAR(op, d, s, v) ({ u64 out_[2]; \
    __asm__ volatile("fmov d1, %0\n movi v0.16b, #255\n " op " " d "0, " s "1\n str q0, [%1]" :: "r"(v), "r"(out_) : "v0", "v1", "memory"); \
    if (out_[1]) FAIL(op " left the upper half"); out_[0]; })
#define TO_GPR(op, w, s, v) ({ u64 out_; __asm__ volatile("fmov d1, %1\n mov %0, #-1\n " op " %" w "0, " s "1" : "=&r"(out_) : "r"(v) : "v1"); out_; })
#define SAME(name, v, got, want, flags) do { \
    const u64 g_ = (got), w_ = (want), f_ = get_fpsr() & FLAGS; \
    if (g_ != w_ || f_ != (flags)) FAIL(name " of %llx, FPCR %llx: %llx (FPSR %llx), not %llx (%llx)", (u64)(v), fpcr, g_, f_, w_, (u64)(flags)); \
} while (0)
#define ROUND(op, d, bits, fraction, mode, exact) do { \
    u64 flags = 0; const u64 want = round_int(v, bits, fraction, mode, exact, dn, &flags); \
    clear_fpsr(); const u64 got = SCALAR(op, d, d, v); \
    if (strict || exact) SAME(op " " d, v, got, want, flags); \
    else if (got != want) FAIL(op " " d " of %llx, FPCR %llx: %llx, not %llx", v, fpcr, got, want); \
} while (0)
#define FIXED(op, w, d, bits, fraction, to, is_unsigned) do { \
    u64 flags = 0; const u64 want = to_fixed(v, bits, fraction, to, is_unsigned, AWAY, &flags); \
    clear_fpsr(); const u64 got = TO_GPR(op, w, d, v); \
    if (!strict && !is_unsigned && (want << (64 - to)) - (1ull << 63) <= 1ull << (64 - to)) (void)got; \
    else if (strict || !is_unsigned) SAME(op " " w " " d, v, got, want, flags); \
    else if (got != want) FAIL(op " " w " " d " of %llx, FPCR %llx: %llx, not %llx", v, fpcr, got, want); \
} while (0)

static int floats(int round, int strict) {
    const int mode = round & 3, dn = round >> 2 & 1;
    flush = round >> 3 & 1;
    const u64 fpcr = (u64)mode << 22 | (u64)dn << 25 | (u64)flush << 24;
    set_fpcr(fpcr);
    u64 v = single_input(round);
    ROUND("frinta", "s", 32, 23, AWAY, 0); ROUND("frintx", "s", 32, 23, mode, 1); ROUND("frinti", "s", 32, 23, mode, 0); ROUND("frintn", "s", 32, 23, EVEN, 0);
    FIXED("fcvtas", "w", "s", 32, 23, 32, 0); FIXED("fcvtas", "x", "s", 32, 23, 64, 0); FIXED("fcvtau", "w", "s", 32, 23, 32, 1); FIXED("fcvtau", "x", "s", 32, 23, 64, 1);
    v = double_input(round);
    ROUND("frinta", "d", 64, 52, AWAY, 0); ROUND("frintx", "d", 64, 52, mode, 1); ROUND("frinti", "d", 64, 52, mode, 0); ROUND("frintn", "d", 64, 52, EVEN, 0);
    FIXED("fcvtas", "w", "d", 64, 52, 32, 0); FIXED("fcvtas", "x", "d", 64, 52, 64, 0); FIXED("fcvtau", "w", "d", 64, 52, 32, 1); FIXED("fcvtau", "x", "d", 64, 52, 64, 1);

    u64 in[2], got[2], want[2] = {0, 0}, flags = 0;
    for (int i = 0; i < 4; ++i) set_lane(in, 32, i, single_input(round));
    for (int i = 0; i < 4; ++i) set_lane(want, 16, i, single_to_half(lane(in, 32, i), dn, mode, &flags));
    got[0] = got[1] = ~0ull;
    clear_fpsr(); ONE("fcvtn", "4h", "4s", in, got); u64 seen = get_fpsr() & FLAGS;
    const u64 open = flags & EITHER && !(flags & UFC) ? UFC : 0; // not compared
    seen &= ~open; flags &= FLAGS;
    if (memcmp(got, want, 16) || seen != flags) FAIL("fcvtn of %016llx %016llx, FPCR %llx: %016llx (FPSR %llx), not %016llx (%llx)", in[1], in[0], fpcr, got[0], seen, want[0], flags);
    want[1] = want[0]; want[0] = got[0] = next();
    clear_fpsr(); ONE("fcvtn2", "8h", "4s", in, got); seen = get_fpsr() & FLAGS & ~open;
    if (memcmp(got, want, 16) || seen != flags) FAIL("fcvtn2 of %016llx %016llx, FPCR %llx: %016llx %016llx (FPSR %llx), not %016llx (%llx)", in[1], in[0], fpcr, got[1], got[0], seen, want[1], flags);

    // Every half in its turn, beside random ones.
    for (int i = 0; i < 8; ++i) ((uint16_t*)in)[i] = i % 4 ? (uint16_t)(next() >> 20) : (uint16_t)(round * 2 + i / 4);
    for (int upper = 0; upper < 2; ++upper) {
        flags = 0;
        for (int i = 0; i < 4; ++i) set_lane(want, 32, i, half_to_single(lane(in, 16, 4 * upper + i), dn, &flags));
        clear_fpsr();
        if (upper) ONE("fcvtl2", "4s", "8h", in, got); else ONE("fcvtl", "4s", "4h", in, got);
        seen = get_fpsr() & FLAGS;
        if (memcmp(got, want, 16) || seen != flags) FAIL("fcvtl %d of %016llx %016llx, FPCR %llx: %016llx %016llx (FPSR %llx), not %016llx %016llx (%llx)", upper, in[1], in[0], fpcr, got[1], got[0], seen, want[1], want[0], flags);
    }
    // Single to double and back, which share the code.
    float f[4] = {(float)(int)next(), 0.1f * (float)(round + 1), -3.5f, 1e-30f}, back[4]; double d[2];
    set_fpcr(0);
    ONE("fcvtl2", "2d", "4s", f, d);
    if (d[0] != (double)f[2] || d[1] != (double)f[3]) FAIL("fcvtl2 2d");
    memset(back, 255, 16); ONE("fcvtn", "2s", "2d", d, back);
    if (back[0] != f[2] || back[1] != f[3] || lane(back, 64, 1)) FAIL("fcvtn 2s");
    return 0;
}

// ---- interleaved structures ----
static uint8_t* page; // one page between two that cannot be touched
static size_t page_size;

#define LOAD_REGS "ldp q30, q31, [%1]\n ldp q0, q1, [%1, #32]\n"
#define STORE_REGS "stp q30, q31, [%1]\n stp q0, q1, [%1, #32]\n"
#define CLOBBER "v0", "v1", "v30", "v31", "memory"
#define LIST2(l) "{v30." l ", v31." l "}"
#define LIST4(l) "{v30." l ", v31." l ", v0." l ", v1." l "}"
#define STRUCTURE(op, list, lanes, bits, count, selem) do { \
    const long total = (long)(bits / 8 * count * selem); \
    for (int where = 0; where < 3; ++where) { \
        uint8_t* p = where == 0 ? page : where == 1 ? page + page_size - total : page + 64 + next() % 64; \
        uint8_t regs[64], want[64], around[256]; \
        fill(regs, 64, round); \
        /* load, with each way to move the address */ \
        for (long i = 0; i < total; ++i) p[i] = (uint8_t)(next() >> 13); \
        memcpy(want, regs, 64); memset(want, 0, 16 * selem); \
        for (int e = 0; e < count; ++e) for (int s = 0; s < selem; ++s) memcpy(want + 16 * s + e * bits / 8, p + (e * selem + s) * bits / 8, bits / 8); \
        uint8_t got[64]; memcpy(got, regs, 64); \
        uint8_t* a = p; long step = (long)(next() % 4096) - 2048; \
        if (where == 0) __asm__ volatile(LOAD_REGS "ld" op " " list(lanes) ", [%0]\n" STORE_REGS : "+r"(a) : "r"(got) : CLOBBER); \
        else if (where == 1) __asm__ volatile(LOAD_REGS "ld" op " " list(lanes) ", [%0], %2\n" STORE_REGS : "+r"(a) : "r"(got), "r"(step) : CLOBBER); \
        else __asm__ volatile(LOAD_REGS "ld" op " " list(lanes) ", [%0], #%c2\n" STORE_REGS : "+r"(a) : "r"(got), "i"(bits / 8 * count * selem) : CLOBBER); \
        if (memcmp(got, want, 64)) FAIL("ld" op " " lanes " at %d", where); \
        if (a != p + (where == 0 ? 0 : where == 1 ? step : total)) FAIL("ld" op " " lanes " moved the address by %ld", (long)(a - p)); \
        /* store; nothing beside it changes */ \
        uint8_t* low = p - (where == 0 ? 0 : 64); const size_t span = where == 2 ? 64 + (size_t)total + 64 : where == 1 ? 64 + (size_t)total : (size_t)total + 64; \
        memcpy(around, low, span); \
        for (int e = 0; e < count; ++e) for (int s = 0; s < selem; ++s) memcpy(around + (p - low) + (e * selem + s) * bits / 8, regs + 16 * s + e * bits / 8, bits / 8); \
        a = p; \
        if (where == 0) __asm__ volatile(LOAD_REGS "st" op " " list(lanes) ", [%0]\n" : "+r"(a) : "r"(regs) : CLOBBER); \
        else if (where == 1) __asm__ volatile(LOAD_REGS "st" op " " list(lanes) ", [%0], %2\n" : "+r"(a) : "r"(regs), "r"(step) : CLOBBER); \
        else __asm__ volatile(LOAD_REGS "st" op " " list(lanes) ", [%0], #%c2\n" : "+r"(a) : "r"(regs), "i"(bits / 8 * count * selem) : CLOBBER); \
        if (memcmp(around, low, span)) FAIL("st" op " " lanes " at %d", where); \
        if (a != p + (where == 0 ? 0 : where == 1 ? step : total)) FAIL("st" op " " lanes " moved the address by %ld", (long)(a - p)); \
    } \
} while (0)

static int structures(int round) {
    STRUCTURE("2", LIST2, "8b", 8, 8, 2); STRUCTURE("2", LIST2, "16b", 8, 16, 2); STRUCTURE("2", LIST2, "4h", 16, 4, 2); STRUCTURE("2", LIST2, "8h", 16, 8, 2);
    STRUCTURE("2", LIST2, "2s", 32, 2, 2); STRUCTURE("2", LIST2, "4s", 32, 4, 2); STRUCTURE("2", LIST2, "2d", 64, 2, 2);
    STRUCTURE("4", LIST4, "8b", 8, 8, 4); STRUCTURE("4", LIST4, "16b", 8, 16, 4); STRUCTURE("4", LIST4, "4h", 16, 4, 4); STRUCTURE("4", LIST4, "8h", 16, 8, 4);
    STRUCTURE("4", LIST4, "2s", 32, 2, 4); STRUCTURE("4", LIST4, "4s", 32, 4, 4); STRUCTURE("4", LIST4, "2d", 64, 2, 4);
    return 0;
}

// ---- DC ZVA: the aligned block that contains the address ----
static int zero_block(int round, int unaligned) {
    u64 id;
    __asm__ volatile("mrs %0, dczid_el0" : "=r"(id));
    if (id & 16) return 0;
    const size_t block = (size_t)4 << (id & 15), at = 256 + (unaligned ? next() % block : 0);
    memset(page, 0x5a, 1024);
    __asm__ volatile("dc zva, %0" :: "r"(page + at) : "memory");
    for (size_t i = 0; i < 1024; ++i)
        if (page[i] != (i / block == at / block ? 0 : 0x5a)) FAIL("dc zva at %zu, round %d: byte %zu", at, round, i);
    return 0;
}

// ---- time ----
// Each instruction uses the result of the one before, or all of it, so that none is left out as unused.
#define TIME(name, text) do { \
    double best = 1e9; \
    for (int t = 0; t < 5; ++t) { \
        const u64 begin = mach_absolute_time(); \
        for (int i = 0; i < 100000; ++i) __asm__ volatile("ldp q1, q2, [%0]\n mov x9, %1\n" text text text text text text text text \
            :: "r"(values), "r"(page) : "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7", "x9", "x10", "x11", "memory"); \
        const double ns = (double)(mach_absolute_time() - begin) * base.numer / base.denom / 800000; \
        if (ns < best) best = ns; \
    } \
    printf("%-10s %6.2f ns\n", name, best); \
} while (0)

static int measure(void) {
    _Alignas(16) double values[4] = {2.5, 1.25, 3.5, 0.5};
    mach_timebase_info_data_t base;
    mach_timebase_info(&base);
    TIME("fmla", "fmla v1.4s, v1.4s, v2.4s\n");
    TIME("uaddlv", "uaddlv h1, v1.8b\n");
    TIME("saddlv", "saddlv s1, v1.8h\n");
    TIME("fcvtl", "fcvtl v1.4s, v1.4h\n");
    TIME("fcvtn", "fcvtn v1.4h, v1.4s\n");
    TIME("st2.8b", "st2 {v1.8b, v2.8b}, [x9]\n");
    TIME("st2.16b", "st2 {v1.16b, v2.16b}, [x9]\n");
    TIME("ld2.8h", "ld2 {v3.8h, v4.8h}, [x9]\n eor v1.16b, v3.16b, v4.16b\n eor v0.16b, v0.16b, v1.16b\n");
    TIME("ld4.8b", "ld4 {v3.8b, v4.8b, v5.8b, v6.8b}, [x9]\n eor v1.16b, v3.16b, v4.16b\n eor v2.16b, v5.16b, v6.16b\n eor v1.16b, v1.16b, v2.16b\n eor v0.16b, v0.16b, v1.16b\n");
    TIME("ld4.16b", "ld4 {v3.16b, v4.16b, v5.16b, v6.16b}, [x9]\n eor v1.16b, v3.16b, v4.16b\n eor v2.16b, v5.16b, v6.16b\n eor v1.16b, v1.16b, v2.16b\n eor v0.16b, v0.16b, v1.16b\n");
    TIME("st4.16b", "st4 {v3.16b, v4.16b, v5.16b, v6.16b}, [x9]\n");
    TIME("uqxtn.8b", "uqxtn v1.8b, v1.8h\n");
    TIME("uqxtn.4h", "uqxtn v1.4h, v1.4s\n");
    TIME("uqxtn.2s", "uqxtn v1.2s, v1.2d\n");
    TIME("uqrshrn", "uqrshrn v1.8b, v1.8h, #4\n");
    TIME("frinta", "frinta d1, d1\n");
    TIME("frintx", "frintx d1, d1\n");
    TIME("fcvtas", "fcvtas x10, d1\n add x11, x11, x10\n");
    TIME("fcvtau", "fcvtau w10, s1\n add x11, x11, x10\n");
    TIME("ushl.8h", "ushl v1.8h, v1.8h, v2.8h\n");
    TIME("sshl.8h", "sshl v1.8h, v1.8h, v2.8h\n");
    TIME("dc zva", "dc zva, x9\n");
    TIME("isb", "isb\n");
    double best = 1e9;
    for (int t = 0; t < 5; ++t) {
        const u64 begin = mach_absolute_time();
        for (int i = 0; i < 200000; ++i) mach_absolute_time();
        const double ns = (double)(mach_absolute_time() - begin) * base.numer / base.denom / 200000;
        if (ns < best) best = ns;
    }
    printf("%-10s %6.2f ns\n", "mach time", best);
    return 0;
}

int main(int argc, char** argv) {
    page_size = (size_t)getpagesize();
    uint8_t* pages = mmap(NULL, 3 * page_size, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (pages == MAP_FAILED || mprotect(pages + page_size, page_size, PROT_READ | PROT_WRITE)) return 2;
    page = pages + page_size;
    if (argc > 1 && !strcmp(argv[1], "time")) return measure();
    // "old": without the checks that the runners before s483n fail (Inexact of FRINTA, FRINTI and FRINTN, the flags of
    // FCVTAU for -0.5 < x < 0, FCVTAS just above the least integer, DC ZVA inside a block), to try the rest of the sample on them.
    const int strict = !(argc > 1 && !strcmp(argv[1], "old"));
    for (int round = 0; round < 33000; ++round) {
        if (sums(round) || narrows(round) || shifts(round) || floats(round, strict)) return 1;
        if (round % 4 == 0 && structures(round)) return 1;
        if (zero_block(round, strict && round % 2)) return 1;
    }
    puts("PASS simd slow paths");
    return 0;
}
