"""Writes samples/native/simd_ext_table.h: expected results for samples/native/simd_ext.c.

An independent reference for the Arm ARM pseudocode of
  FMLAL / FMLSL (FPMulAddH, FPProcessNaNs3H: half factors, single addend),
  BFCVT / BFCVTN (FPConvertBF: FPRoundBase with 8 exponent and 7 fraction bits),
  SQRSHL / UQRSHL (rounding shift by SInt(Vm<7:0>), then SatQ),
with FPCR.FZ = FZ16 = DN = 0: exact rational arithmetic, then one rounding.
FPSR bits: IOC 0, DZC 1, OFC 2, UFC 3, IXC 4; QC is bit 27 (reported as 1/0).

Usage: python tests/simd_ext_reference.py
"""
from __future__ import annotations

from fractions import Fraction
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
IOC, DZC, OFC, UFC, IXC = 1, 2, 4, 8, 16
RN, RP, RM, RZ = 0, 1, 2, 3  # FPCR.RMode


class Format:
    def __init__(self, ebits: int, fbits: int):
        self.E, self.F = ebits, fbits
        self.bias = (1 << (ebits - 1)) - 1
        self.emin = 1 - self.bias
        self.width = 1 + ebits + fbits

    def fields(self, x):
        return x >> (self.E + self.F), (x >> self.F) & ((1 << self.E) - 1), x & ((1 << self.F) - 1)

    def is_nan(self, x):
        _, e, f = self.fields(x)
        return e == (1 << self.E) - 1 and f != 0

    def is_snan(self, x): return self.is_nan(x) and not (x >> (self.F - 1)) & 1
    def is_inf(self, x): return self.fields(x)[1] == (1 << self.E) - 1 and self.fields(x)[2] == 0
    def is_zero(self, x): return (x & ((1 << (self.width - 1)) - 1)) == 0

    def value(self, x) -> Fraction:
        s, e, f = self.fields(x)
        v = Fraction(f, 1 << self.F) * Fraction(2) ** self.emin if e == 0 else \
            Fraction((1 << self.F) + f, 1 << self.F) * Fraction(2) ** (e - self.bias)
        return -v if s else v

    def round(self, x: Fraction, mode: int, negative_zero: bool = False) -> tuple[int, int]:
        """FPRoundBase (x nonzero; negative_zero names the sign of an exact zero)."""
        top = self.width - 1
        if x == 0:
            return (1 << top if negative_zero else 0), 0
        s = 1 if x < 0 else 0
        m = -x if s else x
        e = m.numerator.bit_length() - m.denominator.bit_length()
        while Fraction(2) ** e > m: e -= 1
        while Fraction(2) ** (e + 1) <= m: e += 1
        tiny = e < self.emin
        quantum = Fraction(2) ** ((self.emin if tiny else e) - self.F)
        q = m / quantum
        n = q.numerator // q.denominator
        rest = q - n
        up = {RN: rest > Fraction(1, 2) or (rest == Fraction(1, 2) and n % 2 == 1),
              RP: rest > 0 and not s, RM: rest > 0 and bool(s), RZ: False}[mode]
        n += up
        flags = IXC | (UFC if tiny else 0) if rest != 0 else 0
        r = n * quantum
        largest = (2 - Fraction(1, 1 << self.F)) * Fraction(2) ** self.bias
        if r > largest:
            to_inf = {RN: True, RP: not s, RM: bool(s), RZ: False}[mode]
            emax = (1 << self.E) - 1
            body = emax << self.F if to_inf else ((emax - 1) << self.F) | ((1 << self.F) - 1)
            return (s << top) | body, flags | OFC | IXC
        if r < Fraction(2) ** self.emin:
            return (s << top) | int(r / Fraction(2) ** (self.emin - self.F)), flags
        e2 = 0
        while Fraction(2) ** (e2 + 1) <= r: e2 += 1
        while Fraction(2) ** e2 > r: e2 -= 1
        frac = (r / Fraction(2) ** e2 - 1) * (1 << self.F)
        return (s << top) | ((e2 + self.bias) << self.F) | int(frac), flags


HALF, SINGLE, BF16 = Format(5, 10), Format(8, 23), Format(8, 7)
DEFAULT_NAN = 0x7fc00000


def widen_nan(h):  # FPConvertNaN, half to single
    return ((h >> 15) << 31) | 0x7f800000 | ((h & 0x3ff) << 13)


def mul_add_h(addend: int, a: int, b: int, mode: int) -> tuple[int, int]:
    """FPMulAddH(addend, a, b) with FPProcessNaNs3H."""
    inf_zero = (HALF.is_inf(a) and HALF.is_zero(b)) or (HALF.is_zero(a) and HALF.is_inf(b))
    if SINGLE.is_snan(addend): return addend | 0x400000, IOC
    if HALF.is_snan(a): return widen_nan(a) | 0x400000, IOC
    if HALF.is_snan(b): return widen_nan(b) | 0x400000, IOC
    if SINGLE.is_nan(addend): return (DEFAULT_NAN, IOC) if inf_zero else (addend, 0)
    if HALF.is_nan(a): return widen_nan(a), 0
    if HALF.is_nan(b): return widen_nan(b), 0
    if inf_zero: return DEFAULT_NAN, IOC
    sp = (a >> 15) ^ (b >> 15)
    sa = addend >> 31
    inf_p = HALF.is_inf(a) or HALF.is_inf(b)
    zero_p = HALF.is_zero(a) or HALF.is_zero(b)
    if SINGLE.is_inf(addend) and inf_p and sa != sp: return DEFAULT_NAN, IOC
    if SINGLE.is_inf(addend): return addend, 0
    if inf_p: return (sp << 31) | 0x7f800000, 0
    if SINGLE.is_zero(addend) and zero_p and sa == sp: return sa << 31, 0
    x = SINGLE.value(addend) + HALF.value(a) * HALF.value(b)
    return SINGLE.round(x, mode, negative_zero=(x == 0 and mode == RM))


def bfcvt(x: int, mode: int) -> tuple[int, int]:
    if SINGLE.is_snan(x): return (x | 0x400000) >> 16, IOC
    if SINGLE.is_nan(x) or SINGLE.is_inf(x) or SINGLE.is_zero(x): return x >> 16, 0
    return BF16.round(SINGLE.value(x), mode)


def rounding_shift(a: int, shift_byte: int, esize: int, signed: bool) -> tuple[int, int]:
    """SQRSHL / UQRSHL on one element: (result, QC)."""
    mask = (1 << esize) - 1
    value = a - (1 << esize) if signed and a >> (esize - 1) else a
    shift = shift_byte - 256 if shift_byte >= 128 else shift_byte
    round_const = (1 << (-shift - 1)) if shift < 0 else 0
    element = (value + round_const) << shift if shift >= 0 else (value + round_const) >> -shift
    lo, hi = (-(1 << (esize - 1)), (1 << (esize - 1)) - 1) if signed else (0, mask)
    if element < lo: return lo & mask, 1
    if element > hi: return hi & mask, 1
    return element & mask, 0


HALF_INPUTS = [0x0000, 0x8000, 0x3c00, 0xbc00, 0x3555, 0x7bff, 0xfbff, 0x0001, 0x83ff, 0x0400,
               0x7c00, 0xfc00, 0x7e01, 0x7d01, 0x5640, 0x3c01]
SINGLE_INPUTS = [0x00000000, 0x80000000, 0x3f800000, 0xbf800000, 0x7f7fffff, 0x00800000, 0x00000001,
                 0x7f800000, 0xff800000, 0x7fc00001, 0x7fa00001, 0x33800000, 0x4f800000, 0x3eaaaaab]
BF_INPUTS = [0x00000000, 0x80000000, 0x3f800000, 0x3f808000, 0x3f818000, 0x3f808001, 0xbf80ffff, 0x7f7fffff,
             0xff7f8000, 0x7f7f7fff, 0x007fffff, 0x00008000, 0x00018000, 0x807f8001, 0x00800000,
             0x7f800000, 0xff800000, 0x7fc12345, 0xffa12345, 0x40490fdb, 0xc2f6e979, 0x3eaaaaab]
SHIFTS = [0, 1, 3, 7, 8, 9, 15, 16, 17, 31, 32, 33, 63, 64, 65, 127,
          0xff, 0xfe, 0xf9, 0xf8, 0xf7, 0xf1, 0xf0, 0xef, 0xe1, 0xe0, 0xdf, 0xc1, 0xc0, 0xbf, 0x81, 0x80]


def shift_inputs(esize: int) -> list[int]:
    mask = (1 << esize) - 1
    top = 1 << (esize - 1)
    return [0, 1, 2, 3, 5, top - 1, top, top + 1, mask, mask - 1, (top - 1) // 3, top | 0x55, 0x40 & mask,
            (top >> 1) + 1, mask ^ 0x5]


def main() -> None:
    mlal = []
    for op in (0, 1):  # FMLAL, FMLSL (op1 negated, NaNs included)
        for mode in (RN, RP, RM, RZ):
            for addend in SINGLE_INPUTS:
                for a in HALF_INPUTS:
                    for b in HALF_INPUTS[::3] if mode != RN else HALF_INPUTS:
                        r, f = mul_add_h(addend, a ^ (0x8000 if op else 0), b, mode)
                        mlal.append(f"    {{{op}, {mode}, 0x{addend:08x}, 0x{a:04x}, 0x{b:04x}, 0x{r:08x}, 0x{f:02x}}},")
    bf = []
    for mode in (RN, RP, RM, RZ):
        for x in BF_INPUTS:
            r, f = bfcvt(x, mode)
            bf.append(f"    {{{mode}, 0x{x:08x}, 0x{r:04x}, 0x{f:02x}}},")
    shifts = []
    for signed in (1, 0):
        for size in range(4):
            esize = 8 << size
            for a in shift_inputs(esize):
                for s in SHIFTS:
                    r, qc = rounding_shift(a, s, esize, bool(signed))
                    shifts.append(f"    {{{signed}, {size}, 0x{a:x}ULL, 0x{s:02x}, 0x{r:x}ULL, {qc}}},")
    text = ("// Generated by tests/simd_ext_reference.py.\n"
            "// {op: FMLAL FMLSL, FPCR.RMode, addend, Vn half, Vm half, result, FPSR}\n"
            "static const struct MlalCase { unsigned char op, mode; unsigned addend; unsigned short a, b; "
            "unsigned result; unsigned char flags; } kMlal[] = {\n" + "\n".join(mlal) + "\n};\n"
            "// {FPCR.RMode, single, BFloat16, FPSR}\n"
            "static const struct BFloatCase { unsigned char mode; unsigned input; unsigned short result; "
            "unsigned char flags; } kBFloat[] = {\n" + "\n".join(bf) + "\n};\n"
            "// {signed, size, element, shift byte, result, QC}\n"
            "static const struct ShiftCase { unsigned char is_signed, size; unsigned long long a; unsigned char shift; "
            "unsigned long long result; unsigned char qc; } kShift[] = {\n" + "\n".join(shifts) + "\n};\n")
    (ROOT / "samples/native/simd_ext_table.h").write_text(text, encoding="utf-8", newline="\n")
    # Spot checks against values worked out by hand.
    assert mul_add_h(0x3f800000, 0x3c00, 0x3c00, RN) == (0x40000000, 0)       # 1 + 1*1
    assert mul_add_h(0x00000000, 0x0001, 0x0001, RN) == (0x27800000, 0)       # 2^-24 squared = 2^-48, exact
    assert mul_add_h(0x7fc00001, 0x7c00, 0x0000, RN) == (DEFAULT_NAN, IOC)
    assert bfcvt(0x3f808000, RN) == (0x3f80, IXC) and bfcvt(0x3f818000, RN) == (0x3f82, IXC)
    assert bfcvt(0x7f7fffff, RN) == (0x7f80, OFC | IXC) and bfcvt(0x7f7fffff, RZ) == (0x7f7f, IXC)
    assert bfcvt(0x00008000, RN) == (0x0000, UFC | IXC)
    assert rounding_shift(0x7f, 1, 8, True) == (0x7f, 1) and rounding_shift(0x7f, 0xff, 8, True) == (0x40, 0)
    assert rounding_shift(0xffffffffffffffff, 0xc0, 64, False) == (1, 0)
    print(f"{len(mlal)} FMLAL/FMLSL, {len(bf)} BFCVT, {len(shifts)} shift cases")


if __name__ == "__main__":
    main()
