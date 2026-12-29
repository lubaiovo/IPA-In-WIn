"""Instruction encodings of FEAT_SHA512, FEAT_SHA3, FEAT_DotProd, FEAT_JSCVT, FEAT_FP16 and FEAT_FHM, written
down from the Arm ARM (DDI 0487, C4.1 "A64 instruction set encoding" tables) independently of the decoder table,
and where each of them lands in native/dynarmic_ext's decoder.

Registers are fixed: Rd = 0, Rn = 1, Rm = 2, Ra = 3. Each entry is (feature, mnemonic, word, what Capstone must say).
`python tests/review_feature_list.py` prints, for every word, the decoder entry that takes it (or MISSING) and checks
the word against Capstone.
"""
import re
import struct
from pathlib import Path

D, N, M, A = 0, 1, 2, 3
RN, RM, RA = N << 5, M << 16, A << 10


def forms():
    out = []

    def add(feature, name, word, expect):
        out.append((feature, name, word & 0xffffffff, expect))

    # --- FEAT_SHA512: Cryptographic three-register SHA 512 / two-register SHA 512 -------------------------
    add("SHA512", "SHA512H", 0xce608000 | RM | RN | D, "sha512h q0, q1, v2.2d")
    add("SHA512", "SHA512H2", 0xce608400 | RM | RN | D, "sha512h2 q0, q1, v2.2d")
    add("SHA512", "SHA512SU1", 0xce608800 | RM | RN | D, "sha512su1 v0.2d, v1.2d, v2.2d")
    add("SHA512", "SHA512SU0", 0xcec08000 | RN | D, "sha512su0 v0.2d, v1.2d")
    # --- FEAT_SHA3 ------------------------------------------------------------------------------------------
    add("SHA3", "EOR3", 0xce000000 | RM | RA | RN | D, "eor3 v0.16b, v1.16b, v2.16b, v3.16b")
    add("SHA3", "BCAX", 0xce200000 | RM | RA | RN | D, "bcax v0.16b, v1.16b, v2.16b, v3.16b")
    add("SHA3", "RAX1", 0xce608c00 | RM | RN | D, "rax1 v0.2d, v1.2d, v2.2d")
    for imm6 in (0, 1, 17, 63):
        add("SHA3", "XAR", 0xce800000 | RM | imm6 << 10 | RN | D, f"xar v0.2d, v1.2d, v2.2d, #{imm6:#x}" if imm6 > 9 else f"xar v0.2d, v1.2d, v2.2d, #{imm6}")
    # --- FEAT_DotProd ---------------------------------------------------------------------------------------
    for q in (0, 1):
        t, tb = ("4s", "16b") if q else ("2s", "8b")
        add("DotProd", "SDOT (vector)", 0x0e809400 | q << 30 | RM | RN | D, f"sdot v0.{t}, v1.{tb}, v2.{tb}")
        add("DotProd", "UDOT (vector)", 0x2e809400 | q << 30 | RM | RN | D, f"udot v0.{t}, v1.{tb}, v2.{tb}")
        for index in range(4):
            hl = (index >> 1) << 11 | (index & 1) << 21
            add("DotProd", "SDOT (by element)", 0x0f80e000 | q << 30 | hl | RM | RN | D, f"sdot v0.{t}, v1.{tb}, v2.4b[{index}]")
            add("DotProd", "UDOT (by element)", 0x2f80e000 | q << 30 | hl | RM | RN | D, f"udot v0.{t}, v1.{tb}, v2.4b[{index}]")
        # Rm is five bits (M:Rm) for the 4B element.
        add("DotProd", "SDOT (by element)", 0x0f80e000 | q << 30 | 31 << 16 | RN | D, f"sdot v0.{t}, v1.{tb}, v31.4b[0]")
        add("DotProd", "UDOT (by element)", 0x2f80e000 | q << 30 | 31 << 16 | RN | D, f"udot v0.{t}, v1.{tb}, v31.4b[0]")
    # --- FEAT_JSCVT -----------------------------------------------------------------------------------------
    add("JSCVT", "FJCVTZS", 0x1e7e0000 | RN | D, "fjcvtzs w0, d1")
    # --- FEAT_FHM -------------------------------------------------------------------------------------------
    for q in (0, 1):
        t, th = ("4s", "4h") if q else ("2s", "2h")
        add("FHM", "FMLAL (vector)", 0x0e20ec00 | q << 30 | RM | RN | D, f"fmlal v0.{t}, v1.{th}, v2.{th}")
        add("FHM", "FMLSL (vector)", 0x0ea0ec00 | q << 30 | RM | RN | D, f"fmlsl v0.{t}, v1.{th}, v2.{th}")
        add("FHM", "FMLAL2 (vector)", 0x2e20cc00 | q << 30 | RM | RN | D, f"fmlal2 v0.{t}, v1.{th}, v2.{th}")
        add("FHM", "FMLSL2 (vector)", 0x2ea0cc00 | q << 30 | RM | RN | D, f"fmlsl2 v0.{t}, v1.{th}, v2.{th}")
        for index in (0, 3, 5, 7):
            hlm = (index >> 2) << 11 | (index >> 1 & 1) << 21 | (index & 1) << 20
            add("FHM", "FMLAL (by element)", 0x0f800000 | q << 30 | hlm | RM | RN | D, f"fmlal v0.{t}, v1.{th}, v2.h[{index}]")
            add("FHM", "FMLSL (by element)", 0x0f804000 | q << 30 | hlm | RM | RN | D, f"fmlsl v0.{t}, v1.{th}, v2.h[{index}]")
            add("FHM", "FMLAL2 (by element)", 0x2f808000 | q << 30 | hlm | RM | RN | D, f"fmlal2 v0.{t}, v1.{th}, v2.h[{index}]")
            add("FHM", "FMLSL2 (by element)", 0x2f80c000 | q << 30 | hlm | RM | RN | D, f"fmlsl2 v0.{t}, v1.{th}, v2.h[{index}]")

    # --- FEAT_FP16 ------------------------------------------------------------------------------------------
    F = "FP16"
    # Floating-point data-processing (1 source), ftype = 11.
    for name, opcode in [("FMOV (register)", 0), ("FABS", 1), ("FNEG", 2), ("FSQRT", 3), ("FRINTN", 8), ("FRINTP", 9),
                         ("FRINTM", 10), ("FRINTZ", 11), ("FRINTA", 12), ("FRINTX", 14), ("FRINTI", 15)]:
        add(F, name + " (scalar)", 0x1ee04000 | opcode << 15 | RN | D, name.split()[0].lower() + " h0, h1")
    # Floating-point data-processing (2 source).
    for name, opcode in [("FMUL", 0), ("FDIV", 1), ("FADD", 2), ("FSUB", 3), ("FMAX", 4), ("FMIN", 5), ("FMAXNM", 6),
                         ("FMINNM", 7), ("FNMUL", 8)]:
        add(F, name + " (scalar)", 0x1ee00800 | opcode << 12 | RM | RN | D, name.lower() + " h0, h1, h2")
    # Floating-point data-processing (3 source).
    for name, o1, o0 in [("FMADD", 0, 0), ("FMSUB", 0, 1), ("FNMADD", 1, 0), ("FNMSUB", 1, 1)]:
        add(F, name, 0x1fc00000 | o1 << 21 | o0 << 15 | RM | RA | RN | D, name.lower() + " h0, h1, h2, h3")
    # Floating-point compare, conditional compare, conditional select, immediate.
    add(F, "FCMP", 0x1ee02000 | RM | RN, "fcmp h1, h2")
    add(F, "FCMP (zero)", 0x1ee02008 | RN, "fcmp h1, #0.0")
    add(F, "FCMPE", 0x1ee02010 | RM | RN, "fcmpe h1, h2")
    add(F, "FCMPE (zero)", 0x1ee02018 | RN, "fcmpe h1, #0.0")
    add(F, "FCCMP", 0x1ee00400 | RM | 0 << 12 | RN | 0xa, "fccmp h1, h2, #0xa, eq")
    add(F, "FCCMP", 0x1ee00400 | RM | 1 << 12 | RN | 0x5, "fccmp h1, h2, #5, ne")
    add(F, "FCCMPE", 0x1ee00410 | RM | 0 << 12 | RN | 0xa, "fccmpe h1, h2, #0xa, eq")
    add(F, "FCCMPE", 0x1ee00410 | RM | 1 << 12 | RN | 0x5, "fccmpe h1, h2, #5, ne")
    add(F, "FCSEL", 0x1ee00c00 | RM | 0 << 12 | RN | D, "fcsel h0, h1, h2, eq")
    add(F, "FCSEL", 0x1ee00c00 | RM | 1 << 12 | RN | D, "fcsel h0, h1, h2, ne")
    add(F, "FMOV (scalar, immediate)", 0x1ee01000 | 0x70 << 13 | D, "fmov h0, #1.00000000")
    add(F, "FMOV (scalar, immediate)", 0x1ee01000 | 0xab << 13 | D, None)
    # Conversions between floating-point and integer, ftype = 11.
    for name, rmode, opcode in [("FCVTNS", 0, 0), ("FCVTNU", 0, 1), ("SCVTF", 0, 2), ("UCVTF", 0, 3), ("FCVTAS", 0, 4),
                                ("FCVTAU", 0, 5), ("FCVTPS", 1, 0), ("FCVTPU", 1, 1), ("FCVTMS", 2, 0), ("FCVTMU", 2, 1),
                                ("FCVTZS", 3, 0), ("FCVTZU", 3, 1)]:
        to_fp = name in ("SCVTF", "UCVTF")
        for sf, r in ((0, "w"), (1, "x")):
            ops = f"h0, {r}1" if to_fp else f"{r}0, h1"
            add(F, name + " (scalar, integer)", 0x1ee00000 | sf << 31 | rmode << 19 | opcode << 16 | RN | D, f"{name.lower()} {ops}")
    add(F, "FMOV (general) W<-H", 0x1ee60000 | RN | D, "fmov w0, h1")
    add(F, "FMOV (general) X<-H", 0x9ee60000 | RN | D, "fmov x0, h1")
    add(F, "FMOV (general) H<-W", 0x1ee70000 | RN | D, "fmov h0, w1")
    add(F, "FMOV (general) H<-X", 0x9ee70000 | RN | D, "fmov h0, x1")
    # Conversions between floating-point and fixed-point, ftype = 11. scale = 64 - fbits.
    for name, rmode, opcode in [("SCVTF", 0, 2), ("UCVTF", 0, 3), ("FCVTZS", 3, 0), ("FCVTZU", 3, 1)]:
        to_fp = name in ("SCVTF", "UCVTF")
        for sf, r, fbits_list in ((0, "w", (1, 7, 16, 32)), (1, "x", (1, 7, 16, 33, 64))):
            for fbits in fbits_list:
                ops = f"h0, {r}1" if to_fp else f"{r}0, h1"
                add(F, name + " (scalar, fixed-point)",
                    0x1ec00000 | sf << 31 | rmode << 19 | opcode << 16 | (64 - fbits) << 10 | RN | D, f"{name.lower()} {ops}, #{fbits}" if fbits < 10 else f"{name.lower()} {ops}, #{fbits:#x}")

    # Advanced SIMD scalar three same FP16: 01 U 11110 a 10 Rm 00 opcode 1 Rn Rd.
    for name, u, a, opcode in [("FMULX", 0, 0, 3), ("FCMEQ (register)", 0, 0, 4), ("FRECPS", 0, 0, 7), ("FRSQRTS", 0, 1, 7),
                               ("FCMGE (register)", 1, 0, 4), ("FACGE", 1, 0, 5), ("FABD", 1, 1, 2), ("FCMGT (register)", 1, 1, 4),
                               ("FACGT", 1, 1, 5)]:
        add(F, name + " (scalar)", 0x5e400400 | u << 29 | a << 23 | opcode << 11 | RM | RN | D, name.split()[0].lower() + " h0, h1, h2")
    # Advanced SIMD three same FP16: 0 Q U 01110 a 10 Rm 00 opcode 1 Rn Rd.
    for name, u, a, opcode in [("FMAXNM", 0, 0, 0), ("FMLA", 0, 0, 1), ("FADD", 0, 0, 2), ("FMULX", 0, 0, 3), ("FCMEQ (register)", 0, 0, 4),
                               ("FMAX", 0, 0, 6), ("FRECPS", 0, 0, 7), ("FMINNM", 0, 1, 0), ("FMLS", 0, 1, 1), ("FSUB", 0, 1, 2),
                               ("FMIN", 0, 1, 6), ("FRSQRTS", 0, 1, 7), ("FMAXNMP", 1, 0, 0), ("FADDP", 1, 0, 2), ("FMUL", 1, 0, 3),
                               ("FCMGE (register)", 1, 0, 4), ("FACGE", 1, 0, 5), ("FMAXP", 1, 0, 6), ("FDIV", 1, 0, 7),
                               ("FMINNMP", 1, 1, 0), ("FABD", 1, 1, 2), ("FCMGT (register)", 1, 1, 4), ("FACGT", 1, 1, 5),
                               ("FMINP", 1, 1, 6)]:
        for q in (0, 1):
            t = "8h" if q else "4h"
            add(F, name + " (vector)", 0x0e400400 | q << 30 | u << 29 | a << 23 | opcode << 11 | RM | RN | D,
                f"{name.split()[0].lower()} v0.{t}, v1.{t}, v2.{t}")
    # Advanced SIMD scalar two-register miscellaneous FP16: 01 U 11110 a 111100 opcode 10 Rn Rd.
    two_misc = [("FCVTNS", 0, 0, 0x1a), ("FCVTMS", 0, 0, 0x1b), ("FCVTAS", 0, 0, 0x1c), ("SCVTF (integer)", 0, 0, 0x1d),
                ("FCMGT (zero)", 0, 1, 0x0c), ("FCMEQ (zero)", 0, 1, 0x0d), ("FCMLT (zero)", 0, 1, 0x0e), ("FCVTPS", 0, 1, 0x1a),
                ("FCVTZS (integer)", 0, 1, 0x1b), ("FRECPE", 0, 1, 0x1d), ("FRECPX", 0, 1, 0x1f), ("FCVTNU", 1, 0, 0x1a),
                ("FCVTMU", 1, 0, 0x1b), ("FCVTAU", 1, 0, 0x1c), ("UCVTF (integer)", 1, 0, 0x1d), ("FCMGE (zero)", 1, 1, 0x0c),
                ("FCMLE (zero)", 1, 1, 0x0d), ("FCVTPU", 1, 1, 0x1a), ("FCVTZU (integer)", 1, 1, 0x1b), ("FRSQRTE", 1, 1, 0x1d)]
    for name, u, a, opcode in two_misc:
        zero = ", #0.0" if "zero" in name else ""
        add(F, name + " (scalar)", 0x5e780800 | u << 29 | a << 23 | opcode << 12 | RN | D, f"{name.split()[0].lower()} h0, h1{zero}")
    # Advanced SIMD two-register miscellaneous FP16: 0 Q U 01110 a 111100 opcode 10 Rn Rd.
    vec_misc = [x for x in two_misc if x[0] != "FRECPX"] + [
        ("FRINTN", 0, 0, 0x18), ("FRINTM", 0, 0, 0x19), ("FABS", 0, 1, 0x0f), ("FRINTP", 0, 1, 0x18), ("FRINTZ", 0, 1, 0x19),
        ("FRINTA", 1, 0, 0x18), ("FRINTX", 1, 0, 0x19), ("FNEG", 1, 1, 0x0f), ("FRINTI", 1, 1, 0x19), ("FSQRT", 1, 1, 0x1f)]
    for name, u, a, opcode in vec_misc:
        zero = ", #0.0" if "zero" in name else ""
        for q in (0, 1):
            t = "8h" if q else "4h"
            add(F, name + " (vector)", 0x0e780800 | q << 30 | u << 29 | a << 23 | opcode << 12 | RN | D,
                f"{name.split()[0].lower()} v0.{t}, v1.{t}{zero}")
    # Advanced SIMD scalar pairwise, half: 01 0 11110 a 0 11000 opcode 10 Rn Rd.
    for name, a, opcode in [("FMAXNMP", 0, 0x0c), ("FADDP", 0, 0x0d), ("FMAXP", 0, 0x0f), ("FMINNMP", 1, 0x0c), ("FMINP", 1, 0x0f)]:
        add(F, name + " (scalar)", 0x5e300800 | a << 23 | opcode << 12 | RN | D, f"{name.lower()} h0, v1.2h")
    # Advanced SIMD across lanes, half: 0 Q 0 01110 a 0 11000 opcode 10 Rn Rd.
    for name, a, opcode in [("FMAXNMV", 0, 0x0c), ("FMAXV", 0, 0x0f), ("FMINNMV", 1, 0x0c), ("FMINV", 1, 0x0f)]:
        for q in (0, 1):
            add(F, name, 0x0e300800 | q << 30 | a << 23 | opcode << 12 | RN | D, f"{name.lower()} h0, v1.{'8h' if q else '4h'}")
    # By element, size = 00: index H:L:M, Rm four bits.
    for name, u, opcode in [("FMLA", 0, 1), ("FMLS", 0, 5), ("FMUL", 0, 9), ("FMULX", 1, 9)]:
        for index in (0, 1, 2, 4, 7):
            hlm = (index >> 2) << 11 | (index >> 1 & 1) << 21 | (index & 1) << 20
            add(F, name + " (scalar, by element)", 0x5f000000 | u << 29 | opcode << 12 | hlm | RM | RN | D,
                f"{name.lower()} h0, h1, v2.h[{index}]")
            for q in (0, 1):
                t = "8h" if q else "4h"
                add(F, name + " (vector, by element)", 0x0f000000 | q << 30 | u << 29 | opcode << 12 | hlm | RM | RN | D,
                    f"{name.lower()} v0.{t}, v1.{t}, v2.h[{index}]")
        add(F, name + " (scalar, by element)", 0x5f000000 | u << 29 | opcode << 12 | 15 << 16 | RN | D, f"{name.lower()} h0, h1, v15.h[0]")
    # Shift by immediate, immh = 001x: fbits = 32 - immh:immb.
    for name, u, opcode in [("SCVTF (fixed-point)", 0, 0x1c), ("UCVTF (fixed-point)", 1, 0x1c), ("FCVTZS (fixed-point)", 0, 0x1f),
                            ("FCVTZU (fixed-point)", 1, 0x1f)]:
        for fbits in (1, 5, 15, 16):
            imm = (32 - fbits) << 16
            f = f"#{fbits}" if fbits < 10 else f"#{fbits:#x}"
            add(F, name + " (scalar)", 0x5f000400 | u << 29 | opcode << 11 | imm | RN | D, f"{name.split()[0].lower()} h0, h1, {f}")
            for q in (0, 1):
                t = "8h" if q else "4h"
                add(F, name + " (vector)", 0x0f000400 | q << 30 | u << 29 | opcode << 11 | imm | RN | D,
                    f"{name.split()[0].lower()} v0.{t}, v1.{t}, {f}")
    # Modified immediate: op = 0, cmode = 1111, o2 = 1.
    for q in (0, 1):
        add(F, "FMOV (vector, immediate)", 0x0f00fc00 | q << 30 | 0x3 << 16 | 0x10 << 5 | D, f"fmov v0.{'8h' if q else '4h'}, #1.00000000")
        add(F, "FMOV (vector, immediate)", 0x0f00fc00 | q << 30 | 0x5 << 16 | 0x0b << 5 | D, None)
    return out


def decoder(root):
    """The matchers in the order Decode tries them (frontend/A64/decoder/a64.h)."""
    entries = []
    for line in (root / "frontend/A64/decoder/a64.inc").read_text(encoding="utf8").splitlines():
        found = re.match(r'\s*INST\((\w+),\s*"([^"]*)",\s*"([01a-zA-Z-]{32})"', line)
        if not found:
            continue
        fn, name, bits = found.groups()
        mask = int("".join("1" if c in "01" else "0" for c in bits), 2)
        expect = int("".join(c if c in "01" else "0" for c in bits), 2)
        entries.append((fn, name, mask, expect))
    entries.sort(key=lambda e: -bin(e[2]).count("1"))  # stable
    first = {"MOVI, MVNI, ORR, BIC (vector, immediate)", "FMOV (vector, immediate)", "Unallocated SIMD modified immediate"}
    return [e for e in entries if e[1] in first] + [e for e in entries if e[1] not in first]


def lookup(table, word):
    for fn, name, mask, expect in table:
        if word & mask == expect:
            return fn
    return None


if __name__ == "__main__":
    import sys
    from capstone import Cs, CS_ARCH_ARM64, CS_MODE_ARM
    cs = Cs(CS_ARCH_ARM64, CS_MODE_ARM)
    root = Path(sys.argv[1] if len(sys.argv) > 1 else ".build/native-deps/dynarmic-a41c380/src/dynarmic")
    table = decoder(root)
    bad = 0
    handlers = {}
    for feature, name, word, expect in forms():
        asm = next(cs.disasm(struct.pack("<I", word), 0), None)
        text = f"{asm.mnemonic} {asm.op_str}" if asm else "(capstone: undefined)"
        ok = expect is None or text == expect
        fn = lookup(table, word)
        if not ok or not fn:
            bad += 1
        handlers.setdefault((feature, name), set()).add(fn or "MISSING")
        if not ok or not fn or "-v" in sys.argv:
            print(f"{feature:8} {name:34} {word:08x} {text:44} -> {fn or 'MISSING'}{'' if ok else '   EXPECTED ' + expect}")
    for (feature, name), fns in handlers.items():
        print(f"{feature:8} {name:34} {' '.join(sorted(fns))}")
    print(len(forms()), "words,", bad, "problems")
