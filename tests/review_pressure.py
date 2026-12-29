"""Long ARM64 functions with many live registers, against Unicorn (see verify_translator_oracle.py).

The functions of verify_translator.py keep to v0-v7 and at most 60 statements. These run 120 to 500 statements in
one stretch over x0-x15, v0-v7 and v16-v31, so one translated block holds more values than the host has registers of
either kind, more than four conversions with a rare path, more than four comparisons kept in host flags and more
than four address bases; short forward branches and calls of small leaves sit in between.

    python tests/review_pressure.py --runner <runner> --out <new folder> [--seed 1] [--count 96] [--rounds 3]
    --build-only / --run-only as in verify_translator_oracle.py.
"""
from __future__ import annotations

import argparse
from pathlib import Path

from unicorn import Uc
from unicorn.arm64_const import UC_CPU_ARM64_MAX

import verify_translator_oracle
from verify_translator import CONDITIONS, Generator, build_program, call
from verify_translator_oracle import Oracle


def newest_processor(arch, mode):
    """FJCVTZS needs a later processor than Unicorn's default; the model is set before anything else."""
    uc = Uc(arch, mode)
    uc.ctl_set_cpu_model(UC_CPU_ARM64_MAX)
    return uc


verify_translator_oracle.Uc = newest_processor


VECTORS = [*range(8), *range(16, 32)]  # the low halves of v8-v15 belong to the caller


class Pressure(Generator):
    def v(self):
        return self.r.choice(VECTORS)

    def wide(self):
        """One statement on v0-v7 and v16-v31; scalar forms clear the rest of their register."""
        r = self.r
        a, b, c = (self.v() for _ in range(3))
        k = r.choice("sd")
        i = {"s": "w", "d": "x"}[k]
        t, e = r.choice([("4s", "s"), ("2d", "d")])
        n = r.choice(["16b", "8h", "4s", "2d"])
        m = r.choice(["16b", "8h", "4s"])
        x = r.randrange(16)
        return r.choice([
            f"fadd {k}{a}, {k}{b}, {k}{c}", f"fsub {k}{a}, {k}{b}, {k}{c}", f"fmul {k}{a}, {k}{b}, {k}{c}", f"fdiv {k}{a}, {k}{b}, {k}{c}",
            f"fmadd {k}{a}, {k}{b}, {k}{c}, {k}{self.v()}", f"fnmsub {k}{a}, {k}{b}, {k}{c}, {k}{self.v()}",
            f"fsqrt {k}{a}, {k}{b}", f"fabs {k}{a}, {k}{b}", f"fneg {k}{a}, {k}{b}", f"fmin {k}{a}, {k}{b}, {k}{c}", f"fmaxnm {k}{a}, {k}{b}, {k}{c}",
            f"frinta {k}{a}, {k}{b}", f"frintx {k}{a}, {k}{b}", f"frintm {k}{a}, {k}{b}", f"fcvt d{a}, s{b}", f"fcvt s{a}, d{b}",
            f"fadd v{a}.{t}, v{b}.{t}, v{c}.{t}", f"fsub v{a}.{t}, v{b}.{t}, v{c}.{t}", f"fmul v{a}.{t}, v{b}.{t}, v{c}.{t}",
            f"fmla v{a}.{t}, v{b}.{t}, v{c}.{t}", f"fmul v{a}.4s, v{b}.4s, v{c}.s[{r.randrange(4)}]", f"fmax v{a}.{t}, v{b}.{t}, v{c}.{t}",
            f"fabs v{a}.{t}, v{b}.{t}", f"scvtf v{a}.{t}, v{b}.{t}", f"fcvtzs v{a}.{t}, v{b}.{t}", f"fcmgt v{a}.{t}, v{b}.{t}, v{c}.{t}",
            f"add v{a}.{n}, v{b}.{n}, v{c}.{n}", f"sub v{a}.{n}, v{b}.{n}, v{c}.{n}", f"mul v{a}.{m}, v{b}.{m}, v{c}.{m}",
            f"mla v{a}.{m}, v{b}.{m}, v{c}.{m}", f"cmeq v{a}.{n}, v{b}.{n}, v{c}.{n}", f"cmhi v{a}.{n}, v{b}.{n}, v{c}.{n}",
            f"umax v{a}.{m}, v{b}.{m}, v{c}.{m}", f"smin v{a}.{m}, v{b}.{m}, v{c}.{m}", f"sqadd v{a}.{n}, v{b}.{n}, v{c}.{n}",
            f"uqsub v{a}.{n}, v{b}.{n}, v{c}.{n}", f"abs v{a}.{n}, v{b}.{n}", f"neg v{a}.{n}, v{b}.{n}",
            f"eor v{a}.16b, v{b}.16b, v{c}.16b", f"and v{a}.16b, v{b}.16b, v{c}.16b", f"orr v{a}.16b, v{b}.16b, v{c}.16b",
            f"bic v{a}.16b, v{b}.16b, v{c}.16b", f"bsl v{a}.16b, v{b}.16b, v{c}.16b", f"mvn v{a}.16b, v{b}.16b",
            f"shl v{a}.4s, v{b}.4s, #{r.randrange(32)}", f"ushr v{a}.2d, v{b}.2d, #{r.randrange(1, 65)}", f"sshr v{a}.8h, v{b}.8h, #{r.randrange(1, 17)}",
            f"zip1 v{a}.{n}, v{b}.{n}, v{c}.{n}", f"uzp2 v{a}.{n}, v{b}.{n}, v{c}.{n}", f"trn1 v{a}.{n}, v{b}.{n}, v{c}.{n}",
            f"ext v{a}.16b, v{b}.16b, v{c}.16b, #{r.randrange(16)}", f"rev64 v{a}.{m}, v{b}.{m}", f"cnt v{a}.16b, v{b}.16b",
            f"tbl v{a}.16b, {{v{b}.16b}}, v{c}.16b", f"addp v{a}.{m}, v{b}.{m}, v{c}.{m}", f"xtn v{a}.4h, v{b}.4s", f"uxtl v{a}.4s, v{b}.4h",
            f"umull v{a}.2d, v{b}.2s, v{c}.2s", f"addv s{a}, v{b}.4s", f"umaxv b{a}, v{b}.16b",
            f"dup v{a}.4s, w{x}", f"dup v{a}.2d, x{x}", f"dup v{a}.8h, v{b}.h[{r.randrange(8)}]", f"mov v{a}.d[{r.randrange(2)}], x{x}",
            f"mov v{a}.s[{r.randrange(4)}], v{b}.s[{r.randrange(4)}]", f"mov v{a}.16b, v{b}.16b", f"movi v{a}.16b, #{r.randrange(256)}",
            f"umov w{x}, v{b}.h[{r.randrange(8)}]", f"mov x{x}, v{b}.d[{r.randrange(2)}]", f"fmov {k}{a}, {i}{x}", f"fmov {i}{x}, {k}{b}",
            f"fcsel {k}{a}, {k}{b}, {k}{c}, {r.choice(CONDITIONS)}", f"fcmp {k}{a}, {k}{b}", f"fccmp {k}{a}, {k}{b}, #{r.randrange(16)}, {r.choice(CONDITIONS)}",
        ])

    def convert(self):
        """Conversions whose saturating or inexact cases are emitted apart from the block."""
        r = self.r
        k, a, x = r.choice("sd"), self.v(), r.randrange(16)
        i = r.choice("wx")
        return r.choice([
            f"fcvtzs {i}{x}, {k}{a}", f"fcvtzu {i}{x}, {k}{a}", f"fcvtas {i}{x}, {k}{a}", f"fcvtau {i}{x}, {k}{a}", f"fcvtns {i}{x}, {k}{a}",
            f"fcvtms {i}{x}, {k}{a}", f"fcvtpu {i}{x}, {k}{a}", f"fcvtzs {i}{x}, {k}{a}, #{r.randrange(1, 33 if i == 'w' else 65)}",
            f"scvtf {k}{a}, {i}{x}", f"ucvtf {k}{a}, {i}{x}", f"scvtf {k}{a}, {i}{x}, #{r.randrange(1, 33 if i == 'w' else 65)}",
            f".inst {0x1e7e0000 | int(a) << 5 | x:#x}",  # fjcvtzs w<x>, d<a>: the assembler wants ARMv8.3 named for the mnemonic
            f"fcvtzs {k}{a}, {k}{self.v()}", f"ucvtf {k}{a}, {k}{self.v()}",
        ])

    def based(self):
        """An access through an address that only this statement computes; the register ends as a number."""
        r = self.r
        p, x = r.sample(range(16), 2)
        q, q2 = r.sample(VECTORS, 2)
        op, reg, width = r.choice([("ldr", f"x{x}", 8), ("str", f"x{x}", 8), ("ldr", f"w{x}", 4), ("strh", f"w{x}", 2),
                                   ("ldr", f"q{q}", 16), ("str", f"q{q}", 16), ("ldr", f"d{q}", 8)])
        start = r.randrange(0, 400, 16)
        return r.choice([
            f"add x{p}, x19, #{start}\n{op} {reg}, [x{p}, #{r.randrange(0, 32) * width}]\nmov x{p}, #{r.randrange(65536)}",
            f"and x16, x{p}, #0x1f8\nadd x17, x19, x16\n{op} {reg}, [x17, #{r.randrange(0, 16) * width}]",
            f"and x16, x{p}, #0x3f\n{op} {reg}, [x19, x16, lsl #{width.bit_length() - 1}]",
            f"stp x{p}, x{x}, [x19, #{start + 8}]", f"ldp x{p}, x{x}, [x19, #{start}]", f"stp q{q}, q{q2}, [x19, #{start}]",
            f"ldp q{q}, q{q2}, [x19, #{start}]",
        ])

    def leaf(self, index):
        lines = [f".p2align 2\n_leaf_{index}:"]
        for _ in range(self.r.randrange(0, 6)):
            lines.append(self.r.choice([self.integer, self.integer, self.wide, self.flags, self.use_flags])())
        return "\n".join(lines + ["ret"])

    def function(self, index):
        r = self.r
        lines = [f".p2align 2\n_random_{index}:", "stp x29, x30, [sp, #-16]!"]
        # v16-v31 are the caller's to lose: give them values that depend on the inputs alone.
        for k in range(16, 32):
            lines.append(r.choice([f"mov v{k}.16b, v{k % 8}.16b", f"mvn v{k}.16b, v{(k + 3) % 8}.16b", f"add v{k}.2d, v{k % 8}.2d, v{(k + 1) % 8}.2d",
                                   f"dup v{k}.2d, x{k % 16}", f"fadd v{k}.4s, v{k % 8}.4s, v{(k + 5) % 8}.4s"]))
        pending = []
        size = r.choice([120, 250, 500])
        for at in range(size):
            for p in [p for p in pending if p[0] <= at]:
                lines.append(f"L{index}_{p[1]}:")
                pending.remove(p)
            pick = r.randrange(100)
            if pick < 12: lines.append(self.flags())
            elif pick < 19: lines.append(self.use_flags())
            elif pick < 30:
                name = len(lines)
                if r.randrange(2): lines.append(self.flags())
                lines.append(self.branch(f"L{index}_{name}"))
                pending.append((at + r.randrange(1, 12), name))
            elif pick < 46: lines.append(self.integer())
            elif pick < 54: lines.append(self.memory())
            elif pick < 61: lines.append(self.based())
            elif pick < 68: lines.append(self.convert())
            elif pick < 70: lines.append(f"bl _leaf_{r.randrange(self.leaf_count)}")
            else: lines.append(self.wide())
        for p in pending: lines.append(f"L{index}_{p[1]}:")
        # Everything that was computed in v16-v31 reaches the state.
        for k in range(16, 32):
            lines.append(f"eor v{k % 8}.16b, v{k % 8}.16b, v{k}.16b")
        return "\n".join(lines + ["ldp x29, x30, [sp], #16", "ret"])

    def program(self, count):
        self.leaf_count = 12
        leaves = [self.leaf(i) for i in range(self.leaf_count)]
        functions = [self.function(i) for i in range(count)]
        text = ".text\n" + "\n".join(leaves + functions) + "\n.section __DATA,__const\n.p2align 3\n.globl _random_functions\n_random_functions:\n"
        text += "".join(f".quad _random_{i}\n" for i in range(count)) + f".globl _random_function_count\n_random_function_count: .quad {count}\n"
        return functions, text


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--count", type=int, default=96)
    parser.add_argument("--rounds", type=int, default=3)
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--build-only", action="store_true")
    group.add_argument("--run-only", action="store_true")
    args = parser.parse_args()
    out = args.out.resolve()
    functions, text = Pressure(args.seed).program(args.count)
    if not args.run_only:
        build_program(out, text, args.seed * 1000)
    if args.build_only:
        return 0
    app = out / "NativeRandomCode.app"
    oracle = Oracle(app / "NativeRandomCode")
    failed = 0
    for options in ((), ("--fast-faults",)):
        mode = "fast" if options else "precise"
        expected = oracle("random_code", 0, len(functions), args.rounds)
        actual = call(args.runner.resolve(), app, options, "random_code", 0, len(functions), args.rounds)
        print(f"seed {args.seed}: {mode} {actual if isinstance(actual, str) else hex(actual)}, Unicorn {expected:#x}", flush=True)
        if actual == expected:
            continue
        failed += 1
        lo, hi = 0, len(functions)
        while hi - lo > 1:  # the first function whose result differs
            mid = (lo + hi) // 2
            if call(args.runner.resolve(), app, options, "random_code", lo, mid, args.rounds) != oracle("random_code", lo, mid, args.rounds):
                hi = mid
            else:
                lo = mid
        (out / f"different-{mode}-{lo}.s").write_text(functions[lo], encoding="utf-8")
        print(f"function {lo} differs, written to different-{mode}-{lo}.s", flush=True)
        for round_ in range(args.rounds):
            for word in range(34 + 128):
                a = oracle("random_state", lo, round_, word)
                b = call(args.runner.resolve(), app, options, "random_state", lo, round_, word)
                if a != b:
                    print(f"round {round_} word {word}: {mode} {b if isinstance(b, str) else hex(b)}, Unicorn {a:#x}", flush=True)
                    break
            else:
                continue
            break
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
