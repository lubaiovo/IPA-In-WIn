"""FEAT_SHA512, FEAT_SHA3, FEAT_DotProd, FEAT_JSCVT, FEAT_FP16 and FEAT_FHM in the translator against Unicorn's
MAX processor (QEMU softfloat), for the instruction words of tests/review_feature_list.py (written down from the
Arm ARM, not from the decoder table).

Each case loads V0-V3 (V15 and V31 hold V2's value), X1 = V1<63:0>, FPCR and a seeded FPSR, runs one instruction and
keeps V0, X0, FPSR and NZCV. A batch is one synthetic Mach-O that writes all its results to stdout.

    python tests/review_features2.py <runner> <new folder> [--only regex] [--skip regex] [--traps]

--traps runs every instruction alone and reports the ones the runner cannot execute (exit code and last log line).
"""
from pathlib import Path
import argparse
import collections
import os
import random
import re
import struct
import subprocess
import sys

from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM, UcError
from unicorn.arm64_const import (UC_ARM64_REG_Q0, UC_ARM64_REG_X0, UC_ARM64_REG_X1, UC_ARM64_REG_FPCR, UC_ARM64_REG_FPSR,
                                 UC_ARM64_REG_NZCV, UC_CPU_ARM64_MAX)

sys.path.insert(0, str(Path(__file__).parent))
from review_feature_list import forms  # noqa: E402
from verify_return_stack import fixture  # noqa: E402

DN, FZ, AHP, FZ16 = 1 << 25, 1 << 24, 1 << 26, 1 << 19
RMODE = [0, 1 << 22, 2 << 22, 3 << 22]  # nearest, plus infinity, minus infinity, zero
# The same shapes on single elements, which every ARMv8.0 processor has: the upper half of a 64-bit vector is absent.
BASE = [("ARMv8.0", "FRECPE 2S", 0x0ea1d820, "frecpe v0.2s, v1.2s"), ("ARMv8.0", "FRSQRTE 2S", 0x2ea1d820, "frsqrte v0.2s, v1.2s"),
        ("ARMv8.0", "FDIV 2S", 0x2e22fc20, "fdiv v0.2s, v1.2s, v2.2s"), ("ARMv8.0", "FCVTZU 32 from single", 0x1e390020, "fcvtzu w0, s1"),
        ("ARMv8.0", "FCVTAU 2S", 0x2e21c820, "fcvtau v0.2s, v1.2s")]
# FEAT_I8MM is translated but not advertised, and Unicorn's processor lacks it: dot_model() below is the reference.
MIXED = [("I8MM", f"USDOT vector Q={q}", 0x0e829c20 | q << 30, "") for q in (0, 1)] + [
    ("I8MM", f"{name} element Q={q} index={index} Vm={m}", word | q << 30 | (index & 1) << 21 | (index >> 1) << 11 | m << 16, "")
    for name, word in (("USDOT", 0x0f80f020), ("SUDOT", 0x0f00f020)) for q in (0, 1) for index in range(4) for m in (2, 31)]


def vec(*lanes):
    return int.from_bytes(struct.pack("<8H", *(lanes * (8 // len(lanes)))), "little")


def halves(rng):
    """Half values that reach the corners: zeros, subnormals, the smallest normal, ones, the largest, NaNs."""
    special = [0, 0x8000, 1, 0x8001, 0x03ff, 0x0400, 0x8400, 0x0401, 0x3c00, 0xbc00, 0x3c01, 0x3bff, 0x7bff, 0xfbff,
               0x7c00, 0xfc00, 0x7c01, 0x7e00, 0xfe00, 0x7d55, 0x7fff, 0x3800, 0xb800, 0x4000, 0x2401, 0x27fe, 0x47fe]
    return [rng.choice(special) if rng.random() < 0.6 else rng.getrandbits(16) for _ in range(8)]


# Fused multiply-add: the single rounding lands on a half midpoint that the exact result is not on.
# (1 + 2^-10) * (2 - 2^-9) = 2 - 2^-19, so 0x2401 * 0x27fe = 2^-11 - 2^-31 and 0x4001 * 0x47fe = 16 - 2^-16.
MIDPOINTS = [
    (0x3c01, 0x2401, 0x27fe),  # 1 + 2^-10 + 2^-11 - 2^-31: 0x3c01 (twice rounded: 0x3c02)
    (0x3c01, 0xa401, 0x27fe),  # 1 + 2^-10 - 2^-11 + 2^-31: 0x3c01 (twice rounded: 0x3c00)
    (0x7bff, 0x4001, 0x47fe),  # 65520 - 2^-16: 0x7bff, inexact (twice rounded: infinity, overflow)
    (0xfbff, 0xc001, 0x47fe),
    (0x0400, 0x8001, 0x3800),  # 2^-14 - 2^-25: tiny before rounding
    (0x0001, 0x0001, 0x3800),  # 2^-24 + 2^-25: a tie among subnormals
    (0x0000, 0x0400, 0x3bff),  # the product alone is tiny
    (0x7bff, 0x0001, 0x3c00),  # exponents 39 apart: inexact, no carry
    (0x4000, 0x8001, 0x3c00),  # just below a power of two
]


def inputs(feature, name, rng):
    """(FPCR, V0, V1, V2, V3) for one instruction."""
    yield 0, vec(0x2440), vec(0x19f3), vec(0x1961), vec(0xa513, 0x8877)
    yield 0, vec(0xffff, 0x7fff, 0x8080, 0xfefe), vec(0xb800, 0x81ff, 0x7bff, 0x00ff), vec(0x3c00, 0xfe80, 0x7fff, 0x00ff), vec(0x4170)
    for _ in range(4):
        yield 0, *(rng.getrandbits(128) for _ in range(4))
    if feature in ("DotProd", "I8MM"):
        # Sums at both ends of every product range, on accumulators that wrap.
        for acc, n, m in ((0xffffffff, 0x80, 0x80), (0x7fffffff, 0xff, 0xff), (0x80000000, 0xff, 0x80), (0xfffe0000, 0x7f, 0x80),
                          (0x7ffe0000, 0x80, 0xff), (0x00000001, 0x80, 0x7f), (0x80000001, 0x7f, 0x7f), (0, 0xff, 0x01)):
            yield 0, int.from_bytes(struct.pack("<I", acc) * 4, "little"), int.from_bytes(bytes([n]) * 16, "little"), \
                int.from_bytes(bytes([m]) * 16, "little"), 0
        for _ in range(20):
            yield 0, *(rng.getrandbits(128) for _ in range(4))
    if feature in ("SHA512", "SHA3", "DotProd", "I8MM"):
        return
    if feature == "JSCVT":
        for value in (0, 1, 0x8000000000000000, 0x41e0000000000000, 0xc1e0000000000000, 0xc1e0000000200000, 0x41dfffffffc00000,
                      0x41dfffffffe00000, 0x7ff0000000000000, 0xfff0000000000000, 0x7ff8000000000000, 0x7ff0000000000001,
                      0x4008000000000000, 0xbfe0000000000000, 0x3fe0000000000000, 0x43e0000000000000, 0x4340000000000001,
                      0x000fffffffffffff, 0x8000000000000001, 0x3ff0000000000000, 0xbff0000000000000, 0x41f0000000100000,
                      0x7fefffffffffffff, 0x4330000000000001, 0xc330000080000001):
            for mode in (0, FZ, RMODE[1], RMODE[2]):
                yield mode, 0, value, 0, 0
        return
    # FP16 and FHM. Lanes differ, so one NaN or tiny lane sits beside ordinary ones.
    modes = [0, DN, FZ, FZ16, FZ | FZ16, DN | FZ, AHP, *RMODE[1:], RMODE[3] | DN | FZ16]
    for acc, a, b in MIDPOINTS:
        for mode in modes:
            yield mode, vec(acc), vec(a), vec(b), vec(acc)
            yield mode, vec(acc, 0x3c00, 0x0000, 0x4000), vec(a, 0x3c00, 0x8000, 0x3555), vec(b, 0x4000, 0x7c00, 0x4200), vec(acc)
    for mode in modes:
        for _ in range(6):
            yield mode, *(vec(*halves(rng)) for _ in range(4))
    # Conversions: negative values that round to zero or to minus one, the 16-bit and 32-bit limits.
    for value in (0xb400, 0xb800, 0xbbff, 0xbc00, 0xbe00, 0x8001, 0x3800, 0x3a00, 0x7bff, 0xfbff, 0x7800, 0xf800, 0x77ff,
                  0x7c00, 0xfc00, 0x7e00, 0x7c01, 0x0001, 0x7fff, 0x8000, 0xffff):
        for mode in (0, FZ16, RMODE[2]):
            yield mode, vec(0x1234), vec(value, 0x3c00, 0, 0x4000), vec(value), vec(0)
    # Integers (X1 = V1<63:0>) on both sides of a rounding tie and of the largest half.
    for value in (2049, 2051, 4098, 65519, 65520, 65521, 0x7fffffff, 0xffffffff, 0x80000000, 0x8000000000000000,
                  0xffffffffffffffff, 0x7ff8000000000000, 0xffe0, 0xfff0, 0x8010, 0x7ff0):
        for mode in (0, RMODE[1], RMODE[3]):
            yield mode, vec(0), value, vec(0x3c00), vec(0)


def run(words, name):
    app = fixture(opts.out, name, words)
    exe = app / name
    image = bytearray(exe.read_bytes())
    size = (len(image) + 16383) & ~16383
    struct.pack_into("<Q", image, 64, size)  # vmsize and filesize of __TEXT
    struct.pack_into("<Q", image, 80, size)
    exe.write_bytes(image.ljust(size, b"\0"))
    done = subprocess.run([str(opts.runner), str(app), "--mute-audio", "--fast-faults", "--host-cache", str(opts.out / "cache")],
                          env=dict(os.environ, TEMP=str(opts.out), TMP=str(opts.out)), capture_output=True, timeout=300,
                          creationflags=0x08000000)
    (opts.out / (name + ".log")).write_bytes(done.stderr)
    return done


def program(cases):
    size = len(cases) * 32
    code = [0xd2800009 | size << 5, 0xcb2963ff, 0x910003ea]  # mov x9, #size; sub sp, sp, x9; mov x10, sp
    literals = []
    for index, (word, mode, *q) in enumerate(cases):
        for reg, value in ((0, q[0]), (1, q[1]), (2, q[2]), (3, q[3]), (15, q[2]), (31, q[2])):
            literals.append((len(code), value))
            code.append(0x9c000000 | reg)  # ldr q<reg>, literal
        code += [0x9e660021, 0xd2800000, 0xd2a00009 | mode >> 16 << 5, 0xd51b4409,  # fmov x1, d1; mov x0, #0; msr fpcr
                 0xd2800009 | (2 if index & 1 else 0) << 5, 0xd51b4429, 0xd51b421f,  # msr fpsr (DZC in odd cases); msr nzcv, xzr
                 word, 0xd53b442b, 0xd53b420c,                                       # mrs x11, fpsr; mrs x12, nzcv
                 0x3d800140, 0xf9000940, 0xb900194b, 0xb9001d4c, 0x9100814a]         # q0, x0, w11, w12 to [x10]; x10 += 32
    code += [0xd2800020, 0x910003e1, 0xd2800002 | size << 5, 0xd2800090, 0xd4001001,  # write(1, sp, size)
             0xd2800009 | size << 5, 0x8b2963ff, 0x52800000, 0xd65f03c0]
    for at, value in literals:
        code[at] |= (len(code) - at) << 5
        code.extend(struct.unpack("<4I", value.to_bytes(16, "little")))
    return code


def expected(uc, pcs, index, word, mode, q):
    for reg, value in ((0, q[0]), (1, q[1]), (2, q[2]), (3, q[3]), (15, q[2]), (31, q[2])):
        uc.reg_write(UC_ARM64_REG_Q0 + reg, value)
    for reg, value in ((UC_ARM64_REG_X0, 0), (UC_ARM64_REG_X1, q[1] & (1 << 64) - 1), (UC_ARM64_REG_FPCR, mode),
                       (UC_ARM64_REG_FPSR, 2 if index & 1 else 0), (UC_ARM64_REG_NZCV, 0)):
        uc.reg_write(reg, value)
    try:
        uc.emu_start(pcs[word], pcs[word] + 4)
    except UcError:
        return None
    return uc.reg_read(UC_ARM64_REG_Q0).to_bytes(16, "little") + struct.pack(
        "<QII", uc.reg_read(UC_ARM64_REG_X0), uc.reg_read(UC_ARM64_REG_FPSR), uc.reg_read(UC_ARM64_REG_NZCV))


def dot_model(word, index, q):
    """USDOT and SUDOT as the Arm ARM writes them; None for any other word."""
    if word & 0xbfe0fc00 == 0x0e809c00:
        group, n_signed = None, False
    elif word & 0xbf40f400 == 0x0f00f000:
        group, n_signed = (word >> 11 & 1) << 1 | word >> 21 & 1, not word >> 23 & 1
    else:
        return None
    registers = {0: q[0], 1: q[1], 2: q[2], 3: q[3], 15: q[2], 31: q[2]}
    acc, n, m = (registers[r].to_bytes(16, "little") for r in (word & 31, word >> 5 & 31, word >> 16 & 31))

    def element(data, at, signed):
        return data[at] - 256 if signed and data[at] & 0x80 else data[at]

    result = bytearray(16)
    for e in range(4 if word >> 30 & 1 else 2):
        total = sum(element(n, 4 * e + i, n_signed) * element(m, 4 * (e if group is None else group) + i, not n_signed) for i in range(4))
        struct.pack_into("<I", result, 4 * e, (struct.unpack_from("<I", acc, 4 * e)[0] + total) & 0xffffffff)
    return bytes(result) + struct.pack("<QII", 0, 2 if index & 1 else 0, 0)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("runner", type=Path)
    parser.add_argument("out", type=Path)
    parser.add_argument("--only", default=".")
    parser.add_argument("--skip", default="$^")
    parser.add_argument("--traps", action="store_true")
    opts = parser.parse_args()
    opts.runner = opts.runner.resolve()
    opts.out = opts.out.resolve()
    opts.out.mkdir(parents=True)
    selected = [(feature, name, word) for feature, name, word, _ in [*forms(), *BASE, *MIXED]
                if re.search(opts.only, feature + " " + name) and not re.search(opts.skip, feature + " " + name)]
    if opts.traps:
        failed = 0
        for index, (feature, name, word) in enumerate(selected):
            done = run(program([(word, 0, vec(0x3c00), vec(0x4000), vec(0x4200), vec(0x3800))]), f"Trap{index}")
            if done.returncode or len(done.stdout.replace(b"\r\n", b"\n")) != 32:
                failed += 1
                tail = done.stderr.decode("utf8", "replace").strip().splitlines()[-1:] or [""]
                print(f"TRAP {feature} {name} {word:08x} exit={done.returncode & 0xffffffff:#x} {tail[0][:160]}", flush=True)
        print(len(selected), "instructions,", failed, "not executed")
        raise SystemExit(1 if failed else 0)

    uc = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
    uc.ctl_set_cpu_model(UC_CPU_ARM64_MAX)
    uc.mem_map(0x10000, 65536)
    rng = random.Random(20261227)
    pcs, info, cases = {}, {}, []
    for feature, name, word in selected:
        info[word] = (feature, name)
        pcs[word] = 0x10000 + 4 * len(pcs)
        uc.mem_write(pcs[word], struct.pack("<I", word))
        cases.extend((word, *values) for values in inputs(feature, name, rng))
    print(len(pcs), "instructions,", len(cases), "cases", flush=True)
    bad = collections.Counter()
    kinds = collections.Counter()
    with (opts.out / "results.tsv").open("w") as table:
        for start in range(0, len(cases), 768):
            batch = cases[start:start + 768]
            done = run(program(batch), f"Feature{start}")
            raw = done.stdout if len(done.stdout) == len(batch) * 32 else done.stdout.replace(b"\r\n", b"\n")
            if done.returncode or len(raw) != len(batch) * 32:
                raise SystemExit(f"batch {start}: exit {done.returncode & 0xffffffff:#x}, {len(raw)} bytes: "
                                 + done.stderr.decode("utf8", "replace")[-600:])
            for index, (word, mode, *q) in enumerate(batch):
                want, got = expected(uc, pcs, start + index, word, mode, q) or dot_model(word, start + index, q), raw[32 * index:32 * index + 32]
                feature, name = info[word]
                if want is None:
                    kind = "no-reference"
                elif want == got:
                    kind = "same"
                elif want[:24] == got[:24] and want[28:] == got[28:]:
                    kind = "fpsr"
                else:
                    kind = "value"
                kinds[kind] += 1
                if kind not in ("same", "no-reference"):
                    bad[(feature, name, kind)] += 1
                print(feature, name, f"{word:08x}", f"{mode:x}", *(f"{value:032x}" for value in q), kind,
                      want.hex() if want else "-", got.hex(), sep="\t", file=table)
            table.flush()
    print(dict(kinds))
    for key, count in sorted(bad.items()):
        print(count, *key)
    raise SystemExit(1 if bad else 0)
