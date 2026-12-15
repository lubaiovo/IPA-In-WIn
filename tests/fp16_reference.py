"""Writes samples/native/fp16_arith_table.h: expected FEAT_FP16 results for samples/native/fp16_arith.c.

An independent reference for the Arm ARM pseudocode (FPAdd, FPSub, FPMul, FPDiv,
FPSqrt, FPMax, FPMin, FPMaxNum, FPMinNum, FPMulX, FPCompare*, FPProcessNaNs,
FPRound) on half precision with FPCR.FZ16 = 0 and FPCR.AHP = 0: exact rational
arithmetic, then one rounding. FPSR bits: IOC 0, DZC 1, OFC 2, UFC 3, IXC 4.

Usage: python tests/fp16_reference.py
"""
from __future__ import annotations

from fractions import Fraction
from math import floor, isqrt
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
IOC, DZC, OFC, UFC, IXC = 1, 2, 4, 8, 16
RN, RP, RM, RZ = 0, 1, 2, 3  # FPCR.RMode
OPS = ["add", "sub", "mul", "div", "max", "min", "maxnm", "minnm", "mulx", "abd", "nmul", "sqrt",
       "cmeq", "cmge", "cmgt", "acge", "acgt"]
INPUTS = [0x0000, 0x8000, 0x3c00, 0xbc00, 0x4200, 0x3555, 0x7bff, 0xfbff, 0x0001, 0x83ff, 0x0400,
          0x7c00, 0xfc00, 0x7e01, 0x7d01, 0x5640, 0x1400, 0x3c01, 0x3e00, 0x4000]


def is_nan(h): return (h & 0x7c00) == 0x7c00 and (h & 0x3ff) != 0
def is_snan(h): return is_nan(h) and not (h & 0x200)
def is_inf(h): return (h & 0x7fff) == 0x7c00
def is_zero(h): return (h & 0x7fff) == 0
def sign(h): return h >> 15


def value(h) -> Fraction:
    e, f = (h >> 10) & 0x1f, h & 0x3ff
    v = Fraction(f, 1 << 24) if e == 0 else Fraction(1024 + f, 1 << 10) * Fraction(2) ** (e - 15)
    return -v if sign(h) else v


def round_half(x: Fraction, mode: int, negative_zero: bool = False) -> tuple[int, int]:
    """FPRound to half precision (x nonzero; negative_zero only names the sign of an exact zero)."""
    if x == 0:
        return (0x8000 if negative_zero else 0), 0
    s = 1 if x < 0 else 0
    m = -x if s else x
    e = floor(m.numerator.bit_length() - m.denominator.bit_length())
    while Fraction(2) ** e > m: e -= 1
    while Fraction(2) ** (e + 1) <= m: e += 1
    tiny = e < -14
    quantum = Fraction(1, 1 << 24) if tiny else Fraction(2) ** (e - 10)
    q = m / quantum
    n = q.numerator // q.denominator
    rest = q - n
    up = {RN: rest > Fraction(1, 2) or (rest == Fraction(1, 2) and n % 2 == 1),
          RP: rest > 0 and not s, RM: rest > 0 and s, RZ: False}[mode]
    n += up
    flags = 0
    if rest != 0:
        flags |= IXC | (UFC if tiny else 0)
    r = n * quantum
    if r >= 65536 or (r > 65504):
        overflow_to_inf = {RN: True, RP: not s, RM: bool(s), RZ: False}[mode]
        return (s << 15) | (0x7c00 if overflow_to_inf else 0x7bff), flags | OFC | IXC
    if r == 0:
        return s << 15, flags
    if r < Fraction(1, 1 << 14):
        return (s << 15) | int(r * (1 << 24)), flags
    e2 = 0
    while Fraction(2) ** (e2 + 1) <= r: e2 += 1
    while Fraction(2) ** e2 > r: e2 -= 1
    frac = (r / Fraction(2) ** e2 - 1) * 1024
    return (s << 15) | ((e2 + 15) << 10) | int(frac), flags


def nans(*ops):
    for h in ops:
        if is_snan(h): return h | 0x200, IOC
    for h in ops:
        if is_nan(h): return h, 0
    return None


def fp_add(a, b, mode, negate_b=False):
    if negate_b and not is_nan(b): b ^= 0x8000
    n = nans(a, b)
    if n: return n
    if is_inf(a) and is_inf(b) and sign(a) != sign(b): return 0x7e00, IOC
    if is_inf(a): return a, 0
    if is_inf(b): return b, 0
    if is_zero(a) and is_zero(b) and sign(a) == sign(b): return a, 0
    x = value(a) + value(b)
    return round_half(x, mode, negative_zero=(x == 0 and mode == RM))


def fp_mul(a, b, mode):
    n = nans(a, b)
    if n: return n
    s = sign(a) ^ sign(b)
    if (is_inf(a) and is_zero(b)) or (is_zero(a) and is_inf(b)): return 0x7e00, IOC
    if is_inf(a) or is_inf(b): return (s << 15) | 0x7c00, 0
    if is_zero(a) or is_zero(b): return s << 15, 0
    return round_half(value(a) * value(b), mode)


def fp_div(a, b, mode):
    n = nans(a, b)
    if n: return n
    s = sign(a) ^ sign(b)
    if (is_inf(a) and is_inf(b)) or (is_zero(a) and is_zero(b)): return 0x7e00, IOC
    if is_inf(a) or is_zero(b): return (s << 15) | 0x7c00, (0 if is_inf(a) else DZC)
    if is_zero(a) or is_inf(b): return s << 15, 0
    return round_half(value(a) / value(b), mode)


def fp_sqrt(a, mode):
    if is_nan(a): return (a | 0x200, IOC) if is_snan(a) else (a, 0)
    if is_zero(a): return a, 0
    if is_inf(a) and not sign(a): return a, 0
    if sign(a): return 0x7e00, IOC
    v = value(a)
    k = 80
    scaled = v * (1 << (2 * k))
    root = isqrt(scaled.numerator // scaled.denominator)
    exact = Fraction(root, 1 << k) ** 2 == v
    approx = Fraction(root, 1 << k) + (0 if exact else Fraction(1, 1 << (k + 2)))
    return round_half(approx, mode)


def fp_maxmin(a, b, is_max, numeric):
    if numeric:
        if is_nan(a) and not is_snan(a) and not is_nan(b): a = 0xfc00 if is_max else 0x7c00
        elif is_nan(b) and not is_snan(b) and not is_nan(a): b = 0xfc00 if is_max else 0x7c00
    n = nans(a, b)
    if n: return n
    va = Fraction(-1 if sign(a) else 1) * 10**9 if is_inf(a) else value(a)
    vb = Fraction(-1 if sign(b) else 1) * 10**9 if is_inf(b) else value(b)
    first = va > vb if is_max else va < vb
    pick = a if first else b
    if is_zero(pick):
        s = (sign(a) & sign(b)) if is_max else (sign(a) | sign(b))
        return s << 15, 0
    return pick, 0


def fp_compare(a, b, op):
    if op in ("acge", "acgt"):
        a &= 0x7fff
        b &= 0x7fff
    if is_nan(a) or is_nan(b):
        signal = op != "cmeq" or is_snan(a) or is_snan(b)
        return 0, IOC if signal else 0
    va = Fraction(-1 if sign(a) else 1) * 10**9 if is_inf(a) else value(a)
    vb = Fraction(-1 if sign(b) else 1) * 10**9 if is_inf(b) else value(b)
    r = va == vb if op == "cmeq" else va >= vb if op in ("cmge", "acge") else va > vb
    return (0xffff if r else 0), 0


def operation(op, a, b, mode):
    if op == "add": return fp_add(a, b, mode)
    if op == "sub": return fp_add(a, b, mode, negate_b=True)
    if op == "mul": return fp_mul(a, b, mode)
    if op == "nmul":
        r, f = fp_mul(a, b, mode)
        return r ^ 0x8000, f
    if op == "div": return fp_div(a, b, mode)
    if op == "sqrt": return fp_sqrt(a, mode)
    if op in ("max", "min", "maxnm", "minnm"): return fp_maxmin(a, b, op.startswith("max"), op.endswith("nm"))
    if op == "mulx":
        n = nans(a, b)
        if n: return n
        if (is_inf(a) and is_zero(b)) or (is_zero(a) and is_inf(b)):
            return ((sign(a) ^ sign(b)) << 15) | 0x4000, 0
        return fp_mul(a, b, mode)
    if op == "abd":
        r, f = fp_add(a, b, mode, negate_b=True)
        return r & 0x7fff, f
    return fp_compare(a, b, op)


def fixed_to_half(value_int: int, fbits: int, mode: int):
    if value_int == 0: return 0, 0
    return round_half(Fraction(value_int, 1 << fbits), mode)


def half_to_int16(h: int, mode: str, is_unsigned: bool):
    """FPToFixed(h, 0, unsigned) to 16 bits: mode n/p/m/z/a."""
    if is_nan(h): return 0, IOC
    lo, hi = (0, 65535) if is_unsigned else (-32768, 32767)
    if is_inf(h): return (lo if sign(h) else hi) & 0xffff, IOC
    v = value(h)
    down = floor(v)
    error = v - down
    up = {"n": error > Fraction(1, 2) or (error == Fraction(1, 2) and down % 2 == 1),
          "a": error > Fraction(1, 2) or (error == Fraction(1, 2) and v > 0),
          "p": error != 0, "m": False, "z": error != 0 and v < 0}[mode]
    r = down + up
    if r < lo or r > hi: return (lo if r < lo else hi) & 0xffff, IOC
    return r & 0xffff, (IXC if error else 0)


INT_OPS = ["scvtf", "ucvtf", *(f"fcvt{m}s" for m in "npmza"), *(f"fcvt{m}u" for m in "npmza")]
INT_INPUTS = [0x0000, 0x8000, 0x3c00, 0xbc00, 0x3800, 0xb800, 0x3e00, 0xbe00, 0x4100, 0xc100, 0x3a66, 0xb8cd,
              0x7800, 0xf800, 0x7bff, 0xfbff, 0x7c00, 0xfc00, 0x7e01, 0x7d01, 0x0001, 0x5800, 0xd801, 0x7a00]


def main() -> None:
    rows = []
    for op in OPS:
        modes = (RN, RP, RM, RZ) if op in ("add", "sub", "mul", "div", "sqrt", "nmul") else (RN,)
        for mode in modes:
            for a in INPUTS:
                for b in (INPUTS if op != "sqrt" else [0]):
                    r, f = operation(op, a, b, mode)
                    rows.append(f"    {{{OPS.index(op)}, {mode}, 0x{a:04x}, 0x{b:04x}, 0x{r:04x}, 0x{f:02x}}},")
    conversions = []
    for v, signed in ((1, True), (-1, True), (65504, True), (65520, True), (-70000, True), (2049, True),
                      (0xffffffffffffffff, False), (0x8000000000000000, True), (3, False), (12345, False)):
        for fbits in (0, 4):
            for mode in (RN, RZ):
                real = v - (1 << 64) if signed and v >= 1 << 63 else v
                r, f = fixed_to_half(real, fbits, mode)
                conversions.append(f"    {{0x{v & 0xffffffffffffffff:016x}ULL, {int(signed)}, {fbits}, {mode}, 0x{r:04x}, 0x{f:02x}}},")
    ints = []
    for index, op in enumerate(INT_OPS):
        for a in INT_INPUTS:
            if op in ("scvtf", "ucvtf"):
                real = a - 65536 if op == "scvtf" and a >= 32768 else a
                r, f = fixed_to_half(real, 0, RN)
            else:
                r, f = half_to_int16(a, op[4], op.endswith("u"))
            ints.append(f"    {{{index}, 0x{a:04x}, 0x{r:04x}, 0x{f:02x}}},")
    text = ("// Generated by tests/fp16_reference.py: {op, FPCR.RMode, a, b, result, FPSR}.\n"
            "static const struct Case { unsigned char op, mode; unsigned short a, b, result; unsigned char flags; } kCases[] = {\n"
            + "\n".join(rows) + "\n};\n"
            "// {value, signed, fbits, FPCR.RMode, result, FPSR} for SCVTF/UCVTF Hd, Xn, #fbits.\n"
            "static const struct Conversion { unsigned long long value; unsigned char is_signed, fbits, mode; "
            "unsigned short result; unsigned char flags; } kConversions[] = {\n" + "\n".join(conversions) + "\n};\n"
            "// {op: SCVTF UCVTF FCVT[NPMZA]S FCVT[NPMZA]U, a, result, FPSR} for the same-size forms (RN).\n"
            "static const struct IntConversion { unsigned char op; unsigned short a, result; unsigned char flags; } "
            "kIntConversions[] = {\n" + "\n".join(ints) + "\n};\n")
    (ROOT / "samples/native/fp16_arith_table.h").write_text(text, encoding="utf-8", newline="\n")
    print(f"{len(rows)} cases, {len(conversions)} conversions")


if __name__ == "__main__":
    main()
