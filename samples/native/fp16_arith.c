// FEAT_FP16 data processing: every scalar, vector (4H and 8H), by-element,
// pairwise and across-lanes form against fp16_arith_table.h, which
// tests/fp16_reference.py computes from the Arm ARM pseudocode with exact
// arithmetic. Each case checks the result bits and FPSR (IOC DZC OFC UFC IXC).
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "fp16_arith_table.h"

enum { ADD, SUB, MUL, DIV, MAX, MIN, MAXNM, MINNM, MULX, ABD, NMUL, SQRT, CMEQ, CMGE, CMGT, ACGE, ACGT };

typedef struct { uint16_t lane[8]; } Vector;

static uint64_t set_mode(unsigned mode) {
    const uint64_t control = (uint64_t)mode << 22;
    __asm__ volatile("msr fpcr, %0\n msr fpsr, xzr" :: "r"(control) : "memory");
    return control;
}

static unsigned status(void) {
    uint64_t value;
    __asm__ volatile("mrs %0, fpsr" : "=r"(value));
    return (unsigned)(value & 0x1f);
}

// Scalar: h0 = op(h1, h2).
static int scalar(unsigned op, uint16_t a, uint16_t b, uint16_t* result) {
    uint16_t out = 0;
#define S(instruction) __asm__ volatile("ldr h1, [%1]\n ldr h2, [%2]\n " instruction "\n str h0, [%0]" \
                                        :: "r"(&out), "r"(&a), "r"(&b) : "v0", "v1", "v2", "memory")
    switch (op) {
    case ADD: S("fadd h0, h1, h2"); break;
    case SUB: S("fsub h0, h1, h2"); break;
    case MUL: S("fmul h0, h1, h2"); break;
    case DIV: S("fdiv h0, h1, h2"); break;
    case MAX: S("fmax h0, h1, h2"); break;
    case MIN: S("fmin h0, h1, h2"); break;
    case MAXNM: S("fmaxnm h0, h1, h2"); break;
    case MINNM: S("fminnm h0, h1, h2"); break;
    case MULX: S("fmulx h0, h1, h2"); break;
    case ABD: S("fabd h0, h1, h2"); break;
    case NMUL: S("fnmul h0, h1, h2"); break;
    case SQRT: S("fsqrt h0, h1"); break;
    case CMEQ: S("fcmeq h0, h1, h2"); break;
    case CMGE: S("fcmge h0, h1, h2"); break;
    case CMGT: S("fcmgt h0, h1, h2"); break;
    case ACGE: S("facge h0, h1, h2"); break;
    case ACGT: S("facgt h0, h1, h2"); break;
    default: return 0;
    }
#undef S
    *result = out;
    return 1;
}

// Vector: v0 = op(v1, v2), 8H when wide, 4H otherwise (upper half zero).
static int vector(unsigned op, int wide, const Vector* a, const Vector* b, Vector* result) {
    Vector out;
    memset(&out, 0xa5, sizeof out);
#define V(eight, four) do { \
    if (wide) __asm__ volatile("ldr q0, [%0]\n ldr q1, [%1]\n ldr q2, [%2]\n " eight "\n str q0, [%0]" \
                               :: "r"(&out), "r"(a), "r"(b) : "v0", "v1", "v2", "memory"); \
    else __asm__ volatile("ldr q0, [%0]\n ldr q1, [%1]\n ldr q2, [%2]\n " four "\n str q0, [%0]" \
                          :: "r"(&out), "r"(a), "r"(b) : "v0", "v1", "v2", "memory"); \
} while (0)
#define V3(name) V(name " v0.8h, v1.8h, v2.8h", name " v0.4h, v1.4h, v2.4h")
    switch (op) {
    case ADD: V3("fadd"); break;
    case SUB: V3("fsub"); break;
    case MUL: V3("fmul"); break;
    case DIV: V3("fdiv"); break;
    case MAX: V3("fmax"); break;
    case MIN: V3("fmin"); break;
    case MAXNM: V3("fmaxnm"); break;
    case MINNM: V3("fminnm"); break;
    case MULX: V3("fmulx"); break;
    case ABD: V3("fabd"); break;
    case SQRT: V("fsqrt v0.8h, v1.8h", "fsqrt v0.4h, v1.4h"); break;
    case CMEQ: V3("fcmeq"); break;
    case CMGE: V3("fcmge"); break;
    case CMGT: V3("fcmgt"); break;
    case ACGE: V3("facge"); break;
    case ACGT: V3("facgt"); break;
    default: return 0;
    }
#undef V3
#undef V
    *result = out;
    return 1;
}

static const struct Case* find(unsigned op, unsigned mode, uint16_t a, uint16_t b) {
    for (size_t i = 0; i < sizeof kCases / sizeof *kCases; ++i) {
        const struct Case* c = &kCases[i];
        if (c->op == op && c->mode == mode && c->a == a && (op == SQRT || c->b == b)) return c;
    }
    return NULL;
}

static unsigned failures;

static void fail(const char* form, const struct Case* c, unsigned result, unsigned flags) {
    if (++failures <= 12)
        printf("%s op=%u mode=%u a=%04x b=%04x: got %04x/%02x, want %04x/%02x\n", form, c->op, c->mode, c->a, c->b,
               result, flags, c->result, c->flags);
}

// Every table case, lane by lane, in each lane position of a vector whose
// other lanes repeat a flag-free case (1.0 op 1.0), so the FPSR stays exact.
static unsigned run_cases(void) {
    unsigned count = 0;
    const struct Case* fillers[ACGT + 1][4] = {{0}};
    for (unsigned op = 0; op <= ACGT; ++op)
        for (unsigned mode = 0; mode < 4; ++mode) fillers[op][mode] = find(op, mode, 0x3c00, 0x3c00);
    for (size_t i = 0; i < sizeof kCases / sizeof *kCases; ++i) {
        const struct Case* c = &kCases[i];
        set_mode(c->mode);
        uint16_t out;
        if (c->op == SQRT && c->b != 0) continue;
        scalar(c->op, c->a, c->b, &out);
        if (out != c->result || status() != c->flags) fail("scalar", c, out, status());
        ++count;
        if (c->op == NMUL) continue;  // no vector FNMUL
        const struct Case* filler = fillers[c->op][c->mode];
        for (int wide = 0; wide < 2; ++wide) {
            const unsigned lanes = wide ? 8 : 4, slot = (unsigned)(i % lanes);
            Vector a, b, r;
            for (unsigned l = 0; l < 8; ++l) {
                a.lane[l] = l == slot ? c->a : 0x3c00;
                b.lane[l] = l == slot ? c->b : 0x3c00;
            }
            set_mode(c->mode);
            vector(c->op, wide, &a, &b, &r);
            const unsigned flags = status();
            int ok = flags == c->flags;
            for (unsigned l = 0; l < 8; ++l) {
                const uint16_t want = l >= lanes ? 0 : l == slot ? c->result : filler->result;
                ok &= r.lane[l] == want;
            }
            if (!ok) fail(wide ? "8h" : "4h", c, r.lane[slot], flags);
            ++count;
        }
    }
    return count;
}

static unsigned check(const char* what, uint16_t got, uint16_t want) {
    if (got != want) {
        if (++failures <= 12) printf("%s: got %04x, want %04x\n", what, got, want);
    }
    return 1;
}

// By element, pairwise, across lanes, compare with zero, FCSEL and the
// integer/fixed conversions, each against values the table already holds.
static unsigned run_forms(void) {
    unsigned count = 0;
    set_mode(0);
    // 1.5 * {lanes}: FMUL/FMULX by element (scalar, 4H, 8H; element 5 needs H=1).
    const Vector m = {{0x3c00, 0x4000, 0x3555, 0x7c00, 0x8000, 0x4200, 0x7bff, 0x0001}};
    const Vector n = {{0x3e00, 0x3e00, 0x3e00, 0x0000, 0x3e00, 0x3e00, 0x4000, 0x3e00}};
    Vector r;
    uint16_t h;
    __asm__ volatile("ldr q1, [%1]\n ldr q5, [%2]\n fmul h0, h1, v5.h[5]\n str h0, [%0]"
                     :: "r"(&h), "r"(&n), "r"(&m) : "v0", "v1", "v5", "memory");
    count += check("fmul h, v.h[5]", h, find(MUL, 0, 0x3e00, 0x4200)->result);
    __asm__ volatile("ldr q1, [%1]\n ldr q5, [%2]\n fmulx h0, h1, v5.h[3]\n str h0, [%0]"
                     :: "r"(&h), "r"(&n), "r"(&m) : "v0", "v1", "v5", "memory");
    count += check("fmulx h, v.h[3]", h, find(MULX, 0, 0x3e00, 0x7c00)->result);
    __asm__ volatile("ldr q1, [%1]\n ldr q5, [%2]\n fmul v0.8h, v1.8h, v5.h[2]\n str q0, [%0]"
                     :: "r"(&r), "r"(&n), "r"(&m) : "v0", "v1", "v5", "memory");
    for (unsigned l = 0; l < 8; ++l) count += check("fmul 8h by element", r.lane[l], find(MUL, 0, n.lane[l], 0x3555)->result);
    __asm__ volatile("ldr q1, [%1]\n ldr q5, [%2]\n movi v0.16b, #0\n fmulx v0.4h, v1.4h, v5.h[3]\n str q0, [%0]"
                     :: "r"(&r), "r"(&n), "r"(&m) : "v0", "v1", "v5", "memory");
    for (unsigned l = 0; l < 8; ++l)
        count += check("fmulx 4h by element", r.lane[l], l < 4 ? find(MULX, 0, n.lane[l], 0x7c00)->result : 0);
    // Pairwise: FADDP/FMAXP/FMINNMP vector take pairs of Vn then Vm.
    const Vector p = {{0x3c00, 0x4000, 0x7e01, 0x3c00, 0xfc00, 0x0001, 0x8000, 0x0000}};
    __asm__ volatile("ldr q1, [%1]\n ldr q2, [%2]\n faddp v0.8h, v1.8h, v2.8h\n str q0, [%0]"
                     :: "r"(&r), "r"(&p), "r"(&m) : "v0", "v1", "v2", "memory");
    for (unsigned l = 0; l < 8; ++l) {
        const Vector* src = l < 4 ? &p : &m;
        const unsigned k = (l % 4) * 2;
        count += check("faddp 8h", r.lane[l], find(ADD, 0, src->lane[k], src->lane[k + 1])->result);
    }
    __asm__ volatile("ldr q1, [%1]\n ldr q2, [%2]\n movi v0.16b, #0\n fminnmp v0.4h, v1.4h, v2.4h\n str q0, [%0]"
                     :: "r"(&r), "r"(&p), "r"(&m) : "v0", "v1", "v2", "memory");
    for (unsigned l = 0; l < 8; ++l) {
        const Vector* src = l < 2 ? &p : &m;
        const unsigned k = (l % 2) * 2;
        count += check("fminnmp 4h", r.lane[l], l < 4 ? find(MINNM, 0, src->lane[k], src->lane[k + 1])->result : 0);
    }
    // Scalar pairwise: the two low lanes.
    __asm__ volatile("ldr s1, [%1]\n faddp h0, v1.2h\n str h0, [%0]" :: "r"(&h), "r"(&m) : "v0", "v1", "memory");
    count += check("faddp h", h, find(ADD, 0, 0x3c00, 0x4000)->result);
    __asm__ volatile("ldr s1, [%1]\n fmaxnmp h0, v1.2h\n str h0, [%0]" :: "r"(&h), "r"(&p.lane[2]) : "v0", "v1", "memory");
    count += check("fmaxnmp h", h, find(MAXNM, 0, 0x7e01, 0x3c00)->result);
    // Across lanes, Reduce(lo half, hi half) recursively.
    const Vector x = {{0x3c00, 0xfbff, 0x4200, 0x0001, 0x7e01, 0x5640, 0x8000, 0x3555}};
    uint16_t want = find(MAXNM, 0, find(MAXNM, 0, find(MAXNM, 0, x.lane[0], x.lane[1])->result,
                                        find(MAXNM, 0, x.lane[2], x.lane[3])->result)->result,
                         find(MAXNM, 0, find(MAXNM, 0, x.lane[4], x.lane[5])->result,
                                        find(MAXNM, 0, x.lane[6], x.lane[7])->result)->result)->result;
    __asm__ volatile("ldr q1, [%1]\n fmaxnmv h0, v1.8h\n str h0, [%0]" :: "r"(&h), "r"(&x) : "v0", "v1", "memory");
    count += check("fmaxnmv 8h", h, want);
    want = find(MIN, 0, find(MIN, 0, x.lane[0], x.lane[1])->result, find(MIN, 0, x.lane[2], x.lane[3])->result)->result;
    __asm__ volatile("ldr d1, [%1]\n fminv h0, v1.4h\n str h0, [%0]" :: "r"(&h), "r"(&x) : "v0", "v1", "memory");
    count += check("fminv 4h", h, want);
    // Compare with zero: GE/GT as (x, 0), LE/LT as (0, x).
    const Vector z = {{0x0000, 0x8000, 0x3c00, 0xbc00, 0x7e00, 0x0001, 0xfc00, 0x83ff}};
    Vector ge, gt, le, lt;
    __asm__ volatile("ldr q1, [%4]\n fcmge v0.8h, v1.8h, #0.0\n str q0, [%0]\n fcmgt v0.8h, v1.8h, #0.0\n str q0, [%1]\n"
                     "fcmle v0.8h, v1.8h, #0.0\n str q0, [%2]\n fcmlt v0.8h, v1.8h, #0.0\n str q0, [%3]"
                     :: "r"(&ge), "r"(&gt), "r"(&le), "r"(&lt), "r"(&z) : "v0", "v1", "memory");
    for (unsigned l = 0; l < 8; ++l) {
        const int nan = l == 4;
        const int sign = z.lane[l] >> 15, zero = (z.lane[l] & 0x7fff) == 0;
        count += check("fcmge #0", ge.lane[l], !nan && (zero || !sign) ? 0xffff : 0);
        count += check("fcmgt #0", gt.lane[l], !nan && !zero && !sign ? 0xffff : 0);
        count += check("fcmle #0", le.lane[l], !nan && (zero || sign) ? 0xffff : 0);
        count += check("fcmlt #0", lt.lane[l], !nan && !zero && sign ? 0xffff : 0);
    }
    __asm__ volatile("ldr h1, [%1]\n fcmlt h0, h1, #0.0\n str h0, [%0]" :: "r"(&h), "r"(&z.lane[7]) : "v0", "v1", "memory");
    count += check("fcmlt h #0", h, 0xffff);
    __asm__ volatile("ldr h1, [%1]\n fcmge h0, h1, #0.0\n str h0, [%0]" :: "r"(&h), "r"(&z.lane[1]) : "v0", "v1", "memory");
    count += check("fcmge h #0", h, 0xffff);
    // FCSEL: the whole register is the selected half, zero above.
    uint64_t wide[2] = {UINT64_C(0x1111222233334444), UINT64_C(0x5555666677778888)};
    uint64_t sel[2];
    __asm__ volatile("ldr q1, [%1]\n ext v2.16b, v1.16b, v1.16b, #2\n cmp %w2, #1\n fcsel h0, h1, h2, ne\n str q0, [%0]"
                     :: "r"(sel), "r"(wide), "r"(0) : "v0", "v1", "v2", "cc", "memory");
    count += check("fcsel ne low", (uint16_t)sel[0], 0x4444);
    count += check("fcsel ne rest", (sel[0] >> 16) != 0 || sel[1] != 0, 0);
    __asm__ volatile("ldr q1, [%1]\n ext v2.16b, v1.16b, v1.16b, #2\n cmp %w2, #1\n fcsel h0, h1, h2, eq\n str q0, [%0]"
                     :: "r"(sel), "r"(wide), "r"(0) : "v0", "v1", "v2", "cc", "memory");
    count += check("fcsel eq", (uint16_t)sel[0], 0x3333);
    // SCVTF/UCVTF Hd, Xn / Wn (#fbits).
    for (size_t i = 0; i < sizeof kConversions / sizeof *kConversions; ++i) {
        const struct Conversion* c = &kConversions[i];
        set_mode(c->mode);
        uint16_t out = 0;
        if (c->is_signed && c->fbits == 0) __asm__ volatile("scvtf h0, %1\n str h0, [%0]" :: "r"(&out), "r"(c->value) : "v0", "memory");
        else if (c->is_signed) __asm__ volatile("scvtf h0, %1, #4\n str h0, [%0]" :: "r"(&out), "r"(c->value) : "v0", "memory");
        else if (c->fbits == 0) __asm__ volatile("ucvtf h0, %1\n str h0, [%0]" :: "r"(&out), "r"(c->value) : "v0", "memory");
        else __asm__ volatile("ucvtf h0, %1, #4\n str h0, [%0]" :: "r"(&out), "r"(c->value) : "v0", "memory");
        const unsigned flags = status();
        if (out != c->result || flags != c->flags) {
            if (++failures <= 12)
                printf("cvtf %016llx signed=%u fbits=%u mode=%u: got %04x/%02x, want %04x/%02x\n", c->value,
                       c->is_signed, c->fbits, c->mode, out, flags, c->result, c->flags);
        }
        ++count;
    }
    // 32-bit sources: sign of a W register.
    set_mode(0);
    __asm__ volatile("scvtf h0, %w1\n str h0, [%0]" :: "r"(&h), "r"(UINT64_C(0xfffffffd)) : "v0", "memory");
    count += check("scvtf h, w", h, 0xc200);
    __asm__ volatile("ucvtf h0, %w1\n str h0, [%0]" :: "r"(&h), "r"(UINT64_C(0x00000003)) : "v0", "memory");
    count += check("ucvtf h, w", h, 0x4200);
    return count;
}

// Same-size conversions: op 0 SCVTF, 1 UCVTF, 2-6 FCVT{N,P,M,Z,A}S, 7-11 the U forms.
static void convert(unsigned op, int form, const Vector* in, Vector* out) {
#define C(name) do { \
    if (form == 0) __asm__ volatile("ldr q1, [%1]\n movi v0.16b, #0\n " name " h0, h1\n str q0, [%0]" \
                                    :: "r"(out), "r"(in) : "v0", "v1", "memory"); \
    else if (form == 1) __asm__ volatile("ldr q1, [%1]\n movi v0.16b, #0\n " name " v0.4h, v1.4h\n str q0, [%0]" \
                                         :: "r"(out), "r"(in) : "v0", "v1", "memory"); \
    else __asm__ volatile("ldr q1, [%1]\n " name " v0.8h, v1.8h\n str q0, [%0]" \
                          :: "r"(out), "r"(in) : "v0", "v1", "memory"); \
} while (0)
    switch (op) {
    case 0: C("scvtf"); break;
    case 1: C("ucvtf"); break;
    case 2: C("fcvtns"); break;
    case 3: C("fcvtps"); break;
    case 4: C("fcvtms"); break;
    case 5: C("fcvtzs"); break;
    case 6: C("fcvtas"); break;
    case 7: C("fcvtnu"); break;
    case 8: C("fcvtpu"); break;
    case 9: C("fcvtmu"); break;
    case 10: C("fcvtzu"); break;
    case 11: C("fcvtau"); break;
    }
#undef C
}

static unsigned run_int_conversions(void) {
    enum { COUNT = sizeof kIntConversions / sizeof *kIntConversions };
    unsigned count = 0;
    for (size_t start = 0; start < COUNT; start += 8) {
        const struct IntConversion* group = &kIntConversions[start];
        const unsigned lanes_here = COUNT - start < 8 ? (unsigned)(COUNT - start) : 8;
        for (int form = 0; form < 3; ++form) {
            const unsigned lanes = form == 0 ? 1 : form == 1 ? 4 : 8;
            if (lanes > lanes_here) continue;
            int same = 1;
            for (unsigned l = 1; l < lanes; ++l) same &= group[l].op == group[0].op;
            if (!same) continue;
            Vector in = {{0}}, out;
            unsigned want_flags = 0;
            for (unsigned l = 0; l < lanes; ++l) {
                in.lane[l] = group[l].a;
                want_flags |= group[l].flags;
            }
            set_mode(0);
            convert(group[0].op, form, &in, &out);
            const unsigned flags = status();
            int ok = flags == want_flags;
            for (unsigned l = 0; l < 8; ++l) ok &= out.lane[l] == (l < lanes ? group[l].result : 0);
            if (!ok && ++failures <= 12)
                printf("convert op=%u form=%d a=%04x: got %04x/%02x, want %04x/%02x\n", group[0].op, form, group[0].a,
                       out.lane[0], flags, group[0].result, want_flags);
            ++count;
        }
        // Each lane alone as a scalar too, for its own FPSR.
        for (unsigned l = 1; l < lanes_here; ++l) {
            Vector in = {{group[l].a}}, out;
            set_mode(0);
            convert(group[l].op, 0, &in, &out);
            const unsigned flags = status();
            if ((out.lane[0] != group[l].result || flags != group[l].flags) && ++failures <= 12)
                printf("convert op=%u a=%04x: got %04x/%02x, want %04x/%02x\n", group[l].op, group[l].a, out.lane[0],
                       flags, group[l].result, group[l].flags);
            ++count;
        }
    }
    return count;
}

int main(void) {
    uint64_t old_control, old_status;
    __asm__ volatile("mrs %0, fpcr\n mrs %1, fpsr" : "=r"(old_control), "=r"(old_status));
    const unsigned cases = run_cases();
    const unsigned forms = run_forms() + run_int_conversions();
    __asm__ volatile("msr fpcr, %0\n msr fpsr, %1" :: "r"(old_control), "r"(old_status) : "memory");
    printf("FP16 arithmetic cases=%u forms=%u mismatches=%u\n", cases, forms, failures);
    return failures != 0;
}
