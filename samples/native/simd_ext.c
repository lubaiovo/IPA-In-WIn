// FEAT_FHM FMLAL/FMLSL{2} (vector and by element, 2S and 4S), FEAT_BF16
// BFCVT/BFCVTN{2} and SQRSHL/UQRSHL (vector and scalar, every size) against
// simd_ext_table.h, which tests/simd_ext_reference.py computes from the Arm
// ARM pseudocode with exact arithmetic. Each case checks every result lane,
// the lanes an instruction must keep or clear, and FPSR (IOC..IXC, QC).
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "simd_ext_table.h"

typedef struct { uint8_t b[16]; } Q;
typedef void (*Form)(Q* d, const Q* n, const Q* m);

static void set_mode(unsigned mode) {
    const uint64_t control = (uint64_t)mode << 22;
    __asm__ volatile("msr fpcr, %0\n msr fpsr, xzr" :: "r"(control) : "memory");
}

static unsigned status(void) {
    uint64_t value;
    __asm__ volatile("mrs %0, fpsr" : "=r"(value));
    return (unsigned)value;
}

#define FORM(name, instruction) \
    static void name(Q* d, const Q* n, const Q* m) { \
        __asm__ volatile("ldr q0, [%0]\n ldr q1, [%1]\n ldr q2, [%2]\n " instruction "\n str q0, [%0]" \
                         :: "r"(d), "r"(n), "r"(m) : "v0", "v1", "v2", "memory"); \
    }

// FMLAL/FMLSL forms: [op][upper][wide], and by element [op][upper][wide][index].
FORM(mlal_v_0_0, "fmlal v0.2s, v1.2h, v2.2h")
FORM(mlal_v_0_1, "fmlal v0.4s, v1.4h, v2.4h")
FORM(mlal_v_1_0, "fmlal2 v0.2s, v1.2h, v2.2h")
FORM(mlal_v_1_1, "fmlal2 v0.4s, v1.4h, v2.4h")
FORM(mlsl_v_0_0, "fmlsl v0.2s, v1.2h, v2.2h")
FORM(mlsl_v_0_1, "fmlsl v0.4s, v1.4h, v2.4h")
FORM(mlsl_v_1_0, "fmlsl2 v0.2s, v1.2h, v2.2h")
FORM(mlsl_v_1_1, "fmlsl2 v0.4s, v1.4h, v2.4h")
static const Form kMlalVector[2][2][2] = {
    {{mlal_v_0_0, mlal_v_0_1}, {mlal_v_1_0, mlal_v_1_1}},
    {{mlsl_v_0_0, mlsl_v_0_1}, {mlsl_v_1_0, mlsl_v_1_1}},
};

#define ELEMENT_FORMS(prefix, mnemonic, arrangement) \
    FORM(prefix##0, mnemonic " " arrangement ", v2.h[0]") FORM(prefix##1, mnemonic " " arrangement ", v2.h[1]") \
    FORM(prefix##2, mnemonic " " arrangement ", v2.h[2]") FORM(prefix##3, mnemonic " " arrangement ", v2.h[3]") \
    FORM(prefix##4, mnemonic " " arrangement ", v2.h[4]") FORM(prefix##5, mnemonic " " arrangement ", v2.h[5]") \
    FORM(prefix##6, mnemonic " " arrangement ", v2.h[6]") FORM(prefix##7, mnemonic " " arrangement ", v2.h[7]")
#define ELEMENT_ROW(prefix) {prefix##0, prefix##1, prefix##2, prefix##3, prefix##4, prefix##5, prefix##6, prefix##7}
ELEMENT_FORMS(mlal_e_0_0_, "fmlal", "v0.2s, v1.2h")
ELEMENT_FORMS(mlal_e_0_1_, "fmlal", "v0.4s, v1.4h")
ELEMENT_FORMS(mlal_e_1_0_, "fmlal2", "v0.2s, v1.2h")
ELEMENT_FORMS(mlal_e_1_1_, "fmlal2", "v0.4s, v1.4h")
ELEMENT_FORMS(mlsl_e_0_0_, "fmlsl", "v0.2s, v1.2h")
ELEMENT_FORMS(mlsl_e_0_1_, "fmlsl", "v0.4s, v1.4h")
ELEMENT_FORMS(mlsl_e_1_0_, "fmlsl2", "v0.2s, v1.2h")
ELEMENT_FORMS(mlsl_e_1_1_, "fmlsl2", "v0.4s, v1.4h")
static const Form kMlalElement[2][2][2][8] = {
    {{ELEMENT_ROW(mlal_e_0_0_), ELEMENT_ROW(mlal_e_0_1_)}, {ELEMENT_ROW(mlal_e_1_0_), ELEMENT_ROW(mlal_e_1_1_)}},
    {{ELEMENT_ROW(mlsl_e_0_0_), ELEMENT_ROW(mlsl_e_0_1_)}, {ELEMENT_ROW(mlsl_e_1_0_), ELEMENT_ROW(mlsl_e_1_1_)}},
};

FORM(bf_scalar, "bfcvt h0, s1")
FORM(bf_lower, "bfcvtn v0.4h, v1.4s")
FORM(bf_upper, "bfcvtn2 v0.8h, v1.4s")

// SQRSHL/UQRSHL: [signed][size][form: 64-bit vector, 128-bit vector, scalar].
FORM(sq_b8, "sqrshl v0.8b, v1.8b, v2.8b") FORM(sq_b16, "sqrshl v0.16b, v1.16b, v2.16b") FORM(sq_b, "sqrshl b0, b1, b2")
FORM(sq_h4, "sqrshl v0.4h, v1.4h, v2.4h") FORM(sq_h8, "sqrshl v0.8h, v1.8h, v2.8h") FORM(sq_h, "sqrshl h0, h1, h2")
FORM(sq_s2, "sqrshl v0.2s, v1.2s, v2.2s") FORM(sq_s4, "sqrshl v0.4s, v1.4s, v2.4s") FORM(sq_s, "sqrshl s0, s1, s2")
FORM(sq_d2, "sqrshl v0.2d, v1.2d, v2.2d") FORM(sq_d, "sqrshl d0, d1, d2")
FORM(uq_b8, "uqrshl v0.8b, v1.8b, v2.8b") FORM(uq_b16, "uqrshl v0.16b, v1.16b, v2.16b") FORM(uq_b, "uqrshl b0, b1, b2")
FORM(uq_h4, "uqrshl v0.4h, v1.4h, v2.4h") FORM(uq_h8, "uqrshl v0.8h, v1.8h, v2.8h") FORM(uq_h, "uqrshl h0, h1, h2")
FORM(uq_s2, "uqrshl v0.2s, v1.2s, v2.2s") FORM(uq_s4, "uqrshl v0.4s, v1.4s, v2.4s") FORM(uq_s, "uqrshl s0, s1, s2")
FORM(uq_d2, "uqrshl v0.2d, v1.2d, v2.2d") FORM(uq_d, "uqrshl d0, d1, d2")
static const Form kShiftForms[2][4][3] = {
    {{uq_b8, uq_b16, uq_b}, {uq_h4, uq_h8, uq_h}, {uq_s2, uq_s4, uq_s}, {0, uq_d2, uq_d}},
    {{sq_b8, sq_b16, sq_b}, {sq_h4, sq_h8, sq_h}, {sq_s2, sq_s4, sq_s}, {0, sq_d2, sq_d}},
};

static unsigned forms, mismatches;

static void report(const char* what, size_t index, const Q* got, const Q* want, unsigned got_flags, unsigned want_flags) {
    if (++mismatches > 12) return;
    printf("mismatch %s case %zu: flags %#x want %#x\n  got ", what, index, got_flags, want_flags);
    for (int i = 15; i >= 0; --i) printf("%02x", got->b[i]);
    printf("\n want ");
    for (int i = 15; i >= 0; --i) printf("%02x", want->b[i]);
    printf("\n");
}

static void put16(Q* q, int lane, uint16_t v) { memcpy(q->b + 2 * lane, &v, 2); }
static void put32(Q* q, int lane, uint32_t v) { memcpy(q->b + 4 * lane, &v, 4); }
static void put_lane(Q* q, int size, int lane, uint64_t v) { memcpy(q->b + (lane << size), &v, (size_t)1 << size); }

static void run(const char* what, size_t index, Form form, unsigned mode, Q d, const Q* n, const Q* m,
                const Q* want, unsigned flag_mask, unsigned want_flags) {
    set_mode(mode);
    form(&d, n, m);
    const unsigned flags = status() & flag_mask;
    set_mode(0);
    ++forms;
    if (memcmp(&d, want, sizeof d) != 0 || flags != want_flags) report(what, index, &d, want, flags, want_flags);
}

static void check_mlal(void) {
    const uint16_t garbage = 0x7d01;  // a signalling NaN: reading an unselected lane would show
    for (size_t i = 0; i < sizeof kMlal / sizeof kMlal[0]; ++i) {
        const struct MlalCase* c = &kMlal[i];
        for (int upper = 0; upper < 2; ++upper) {
            for (int wide = 0; wide < 2; ++wide) {
                const int lanes = wide ? 4 : 2, first = upper ? lanes : 0;
                Q d, n, m, want;
                memset(&want, 0, sizeof want);
                for (int lane = 0; lane < 4; ++lane) put32(&d, lane, c->addend);
                for (int lane = 0; lane < 8; ++lane) {
                    const int selected = lane >= first && lane < first + lanes;
                    put16(&n, lane, selected ? c->a : garbage);
                    put16(&m, lane, selected ? c->b : garbage);
                }
                for (int lane = 0; lane < lanes; ++lane) put32(&want, lane, c->result);
                run("fmlal-vector", i, kMlalVector[c->op][upper][wide], c->mode, d, &n, &m, &want, 0x1f, c->flags);
                const int index = (int)(i % 8);
                for (int lane = 0; lane < 8; ++lane) put16(&m, lane, lane == index ? c->b : garbage);
                run("fmlal-element", i, kMlalElement[c->op][upper][wide][index], c->mode, d, &n, &m, &want, 0x1f, c->flags);
            }
        }
    }
}

static void check_bfloat(void) {
    for (size_t i = 0; i < sizeof kBFloat / sizeof kBFloat[0]; ++i) {
        const struct BFloatCase* c = &kBFloat[i];
        Q d, n, want;
        memset(&d, 0xa5, sizeof d);
        memset(&n, 0, sizeof n);
        memset(&want, 0, sizeof want);
        put32(&n, 0, c->input);
        put16(&want, 0, c->result);
        run("bfcvt", i, bf_scalar, c->mode, d, &n, &n, &want, 0x1f, c->flags);
        const int lane = (int)(i % 4);
        for (int k = 0; k < 4; ++k) put32(&n, k, k == lane ? c->input : 0x3f800000);  // 1.0: exact
        memset(&want, 0, sizeof want);
        for (int k = 0; k < 4; ++k) put16(&want, k, k == lane ? c->result : 0x3f80);
        run("bfcvtn", i, bf_lower, c->mode, d, &n, &n, &want, 0x1f, c->flags);
        memcpy(want.b + 8, want.b, 8);
        memcpy(want.b, d.b, 8);  // BFCVTN2 keeps the lower half
        run("bfcvtn2", i, bf_upper, c->mode, d, &n, &n, &want, 0x1f, c->flags);
    }
}

static void check_shift(void) {
    for (size_t i = 0; i < sizeof kShift / sizeof kShift[0]; ++i) {
        const struct ShiftCase* c = &kShift[i];
        for (int form = 0; form < 3; ++form) {
            const Form f = kShiftForms[c->is_signed][c->size][form];
            if (!f) continue;
            const int lanes = form == 2 ? 1 : (form == 1 ? 16 : 8) >> c->size;
            const int lane = (int)(i % (size_t)lanes);
            Q d, n, m, want;
            memset(&d, 0xa5, sizeof d);
            memset(&n, 0, sizeof n);
            memset(&m, 0, sizeof m);
            memset(&want, 0, sizeof want);
            put_lane(&n, c->size, lane, c->a);  // other lanes: 0 shifted by 0
            put_lane(&m, c->size, lane, c->shift);
            put_lane(&want, c->size, lane, c->result);
            run(c->is_signed ? "sqrshl" : "uqrshl", i, f, 0, d, &n, &m, &want, 1u << 27, c->qc ? 1u << 27 : 0);
        }
    }
}

int main(void) {
    check_mlal();
    check_bfloat();
    check_shift();
    const unsigned cases = (unsigned)(sizeof kMlal / sizeof kMlal[0] + sizeof kBFloat / sizeof kBFloat[0] +
                                      sizeof kShift / sizeof kShift[0]);
    printf("SIMD extensions cases=%u forms=%u mismatches=%u\n", cases, forms, mismatches);
    return mismatches != 0;
}
