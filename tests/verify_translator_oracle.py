"""Run generated ARM64 code against Unicorn, including both JIT configurations.

Use --build-only once, then --run-only with the same seed, seeds and count.
The driver and the generated code have no imports and run at zero slide in
Unicorn. Only the signal test uses Darwin services, with explicit expectations.
"""
from __future__ import annotations

import argparse
from pathlib import Path
import struct

from unicorn import Uc, UC_ARCH_ARM64, UC_MODE_ARM
from unicorn.arm64_const import UC_ARM64_REG_LR, UC_ARM64_REG_PC, UC_ARM64_REG_SP, UC_ARM64_REG_X0

from verify_translator import CONDITIONS, DRIVER, ROOT, RUNNER, Generator, build_program, call, names


class Oracle:
    """Load only the self-contained arm64 Mach-O built here (classic rebases)."""

    def __init__(self, path):
        self.uc = uc = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
        data = path.read_bytes()
        self.symbols = {}
        offset = 32
        for _ in range(struct.unpack_from("<I", data, 16)[0]):
            cmd, size = struct.unpack_from("<II", data, offset)
            if cmd == 0x19:  # LC_SEGMENT_64
                address, length, start, count = struct.unpack_from("<4Q", data, offset + 24)
                if address and length:  # skip __PAGEZERO
                    # The last segment can end partway through a page.
                    uc.mem_map(address, (length + 4095) & ~4095)
                    uc.mem_write(address, data[start:start + count])
            elif cmd == 2:  # LC_SYMTAB
                start, count, strings = struct.unpack_from("<3I", data, offset + 8)
                for i in range(count):
                    name, address = struct.unpack_from("<I4xQ", data, start + 16 * i)
                    pos = strings + name
                    self.symbols[data[pos:data.index(b"\0", pos)].decode()] = address
            offset += size
        self.top = 0x20000000
        uc.mem_map(self.top - 0x100000, 0x100000)

    def __call__(self, symbol, *args):
        uc = self.uc
        uc.reg_write(UC_ARM64_REG_SP, self.top)
        uc.reg_write(UC_ARM64_REG_LR, self.top)
        for i, value in enumerate(args):
            uc.reg_write(UC_ARM64_REG_X0 + i, value)
        uc.emu_start(self.symbols["_" + symbol], self.top, timeout=60_000_000)
        if uc.reg_read(UC_ARM64_REG_PC) != self.top:
            raise TimeoutError(symbol)
        return uc.reg_read(UC_ARM64_REG_X0)


def bitfields():
    # Two functions per immr. Preserve each result, including W's upper half.
    for s, bits in (("w", 32), ("x", 64)):
        for r in range(bits):
            lines = ["ldp x0, x1, [x19]", f"extr {s}3, {s}0, {s}1, #{r}"]
            for m in range(bits):
                lines += ["mov x2, x0", f"bfm {s}2, {s}1, #{r}, #{m}", f"str x2, [x19, #{8*m}]"]
            yield "\n".join(lines)
            lines = ["ldp x0, x1, [x19]"]
            for m in range(bits):
                lines += [f"sbfm {s}2, {s}0, #{r}, #{m}", f"ubfm {s}3, {s}1, #{r}, #{m}",
                          f"str x2, [x19, #{8*m}]", f"str x3, [x19, #{512+8*m}]"]
            yield "\n".join(lines)


def directed(g):
    # Cross a conditional side exit with live flags. Alternate short forward
    # paths, including compare/test branches that must not change NZCV.
    for s in "wx":
        lines = ["ldp x0, x1, [x19]"]
        for i, cond in enumerate(CONDITIONS):
            branch = g.r.choice([f"cbz {s}2,", "cbnz w2,", "tbz x0, #63,", "tbnz w1, #31,"])
            lines += [f"adds {s}2, {s}0, {s}1", f"b.{cond} 1f", "mov w2, w2",
                      f"{branch} 1f", "eor x0, x0, x2", f"1: csel {s}3, {s}2, {s}1, {cond}",
                      f"ccmp {s}3, {s}1, #{i}, {cond}", f"ccmn {s}2, #31, #{15-i}, ne",
                      f"adcs {s}0, {s}0, {s}3", f"sbcs {s}1, {s}1, {s}2", "mrs x4, nzcv",
                      f"stp x0, x1, [x19, #{i*16}]", f"stp x3, x4, [x19, #{256+i*16}]"]
        yield "\n".join(lines)
    yield """mov x0, #-1
mov w0, w0
mov x1, #0x80000000
mov w2, #0x7fffffff
adds w3, w2, #1
mov x4, #0
cbz x4, 1f
mov x5, #-1
1: adc x6, x0, x1
tbz x0, #32, 2f
mov x6, #0
2: csel x7, x0, x1, vs
mov x8, #13
3: adcs x9, x9, x7
sub x8, x8, #1
cbnz x8, 3b
sbc x10, x9, x6
mov w11, #9
4: eor w10, w10, w11
subs w11, w11, #1
b.ne 4b
cset x12, eq"""
    for s in "wx":
        lines = []
        for i, value in enumerate((0, 0x7fffffff, 0x80000000, -1, -4096, -4095 << 12)):
            load = f"mov {s}0, #{value}" if i < 5 else f"mov {s}0, #4095\nneg {s}0, {s}0, lsl #12"
            lines += [load, f"adds {s}1, {s}2, {s}0", "mrs x3, nzcv",
                      f"subs {s}4, {s}1, #4095, lsl #12", f"sbc {s}5, {s}0, {s}4",
                      f"stp x1, x3, [x19, #{32*i}]", f"stp x4, x5, [x19, #{32*i+16}]"]
        yield "\n".join(lines)
    # More live guest values than allocatable host GPRs across a side exit.
    regs = g.r.sample(range(16), 16)
    yield "\n".join([f"eor x{i}, x{i}, x{(i+1)%16}, ror #{i+1}" for i in regs] +
                    ["cmp x0, x1", "b.lo 1f"] +
                    [f"csel w{i}, w{i}, w{(i+7)%16}, ne" for i in reversed(regs)] +
                    ["1: mrs x16, nzcv", "str x16, [x19]"])
    yield """1: ldaxr x0, [x19]
add x0, x0, #1
stlxr w1, x0, [x19]
cbnz w1, 1b
ldxr w2, [x19]
clrex
stxr w3, w4, [x19]
ldr x5, [x19]"""
    # Alternate targets at one indirect site. Also give TryInlineLeaf a
    # nearby backward BL, with live flags and an observable link address.
    yield """str x30, [sp, #-16]!
mov x8, #12
b 3f
1: adc x0, x0, x1
ret
2: sbc x0, x0, x2
ret
3: adr x16, 1b
tbz x8, #0, 4f
adr x16, 2b
4: cmp x0, x2
blr x16
subs x8, x8, #1
b.ne 3b
adds x1, x0, x2
bl 1b
5: csel x4, x0, x1, cs
adr x16, 5b
sub x5, x30, x16
ldr x30, [sp], #16"""
    # Halfway cases of both signs, payload selection and quieting of sNaNs.
    # Share one FP arithmetic PC across all FPCR modes.
    yield """mov w0, #0x3f800000
mov w1, #0x33800000
mov w2, #0x7fc00000
movk w2, #0x123
mov w3, #0xff800000
movk w3, #0x456
dup v0.4s, w0
dup v1.4s, w1
mov v0.s[2], w2
mov v0.s[3], w3
mov v1.s[2], w3
mov v1.s[3], w2
mov x4, #0
1: lsl x5, x4, #22
msr fpcr, x5
fadd v2.4s, v0.4s, v1.4s
fneg s3, s0
fsub s4, s3, s1
fmov s5, w2
fmov s6, w3
fmul s7, s5, s6
add x6, x19, x4, lsl #6
stp q2, q4, [x6]
stp q7, q3, [x6, #32]
add x4, x4, #1
cmp x4, #4
b.ne 1b
msr fpcr, xzr
mov x6, #0
ldp q0, q1, [x19, #256]
add v2.4s, v0.4s, v1.4s
zip1 v3.8h, v1.8h, v2.8h
eor v4.16b, v3.16b, v0.16b
addp v5.16b, v4.16b, v2.16b
umov w7, v5.b[12]"""
    yield """mov x0, #0x3ff0000000000000
mov x1, #0x3ca0000000000000
mov x2, #0x7ff8000000000000
movk x2, #0x9876
mov x3, #0xfff0000000000000
movk x3, #0x1234
fmov d0, x0
fmov d1, x1
fmov d2, x2
fmov d3, x3
mov x4, #0
1: lsl x5, x4, #22
msr fpcr, x5
fadd d4, d0, d1
fneg d5, d0
fsub d5, d5, d1
fadd d6, d2, d3
fmadd d7, d3, d0, d2
add x16, x19, x4, lsl #5
stp d4, d5, [x16]
stp d6, d7, [x16, #16]
add x4, x4, #1
cmp x4, #4
b.ne 1b
msr fpcr, xzr"""


def program(seed, seeds, count):
    # Reuse the exhaustive sweep at the same PCs with fresh inputs per seed.
    shared = list(bitfields())
    text = [".text"] + [f"_bf_{i}:\n{body}\nret" for i, body in enumerate(shared)]
    functions, pointers = [], []
    for n in range(seed, seed + seeds):
        g = Generator(n)
        functions.extend(shared)
        pointers.extend(f".quad _bf_{i}" for i in range(len(shared)))
        for body in directed(g):
            name = f"_direct_{len(functions)}"
            pointers.append(f".quad {name}")
            text.append(f"{name}:\n{body}\nret")
            functions.append(body)
        g.leaves = []
        for i in range(count):
            # Reset local labels and call targets per seed.
            body = g.function(i)
            text.append(body.replace("_random_", f"_s{n}_").replace("L", f"Ls{n}_"))
            pointers.append(f".quad _s{n}_{i}")
            functions.append(body)
    text += [".section __DATA,__const", ".p2align 3", ".globl _random_functions", "_random_functions:",
             *pointers, ".globl _random_function_count", f"_random_function_count: .quad {len(functions)}"]
    text.append(Path(__file__).with_name("translator_interrupts.s").read_text(encoding="utf-8").rstrip())
    return functions, "\n".join(text) + "\n"


def verify(app, runner, functions, first, stride, rounds):
    oracle = Oracle(app / "NativeRandomCode")
    expected = oracle("random_code", 0, len(functions), rounds)
    for options in ((), ("--fast-faults",)):
        def actual(symbol, *args):
            value = call(runner, app, options, symbol, *args)
            if isinstance(value, str):
                raise RuntimeError(value)
            return value

        def differs(lo, hi, reps):
            return actual("random_code", lo, hi, reps) != oracle("random_code", lo, hi, reps)

        result = actual("random_code", 0, len(functions), rounds)
        mode = "fast" if options else "precise"
        print(f"{first}: {mode} {result:#018x}, Unicorn {expected:#018x}", flush=True)
        if result == expected:
            error = call(runner, app, options, "check_interrupts", first, first + len(functions) // stride,
                         int(not options))
            if error:
                raise AssertionError(f"{mode} interrupt check failed (seed + 1): {error}")
            print(f"{mode}: {len(functions) // stride} signals" + (" and fault retries" if not options else "")
                  + " passed", flush=True)
            continue
        lo, hi = 0, len(functions)
        while hi - lo > 1:
            mid = (lo + hi) // 2
            if differs(lo, mid, rounds):
                hi = mid
            else:
                lo = mid
        print(f"seed {first + lo // stride} function {lo % stride}\n{functions[lo]}", flush=True)
        for r in range(rounds):
            if differs(lo, hi, r + 1):
                for i, name in enumerate(names()):
                    a = oracle("random_state", lo, r, i)
                    b = actual("random_state", lo, r, i)
                    if a != b:
                        raise AssertionError(f"round {r} {name}: {mode} {b:#x}, Unicorn {a:#x}")
        raise AssertionError("difference depends on execution history")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--seeds", type=int, default=1)
    parser.add_argument("--count", type=int, default=32, help="additional random functions per seed")
    parser.add_argument("--rounds", type=int, default=2)
    parser.add_argument("--runner", type=Path, default=RUNNER)
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--build-only", action="store_true")
    group.add_argument("--run-only", action="store_true")
    args = parser.parse_args()
    if min(args.seeds, args.rounds) < 1 or min(args.seed, args.count) < 0:
        parser.error("expected nonnegative seed/count and positive seeds/rounds")
    end = args.seed + args.seeds
    for first in range(args.seed, end, 32):
        batch = min(32, end - first)
        out = ROOT / ".build/native-tests/oracle" / f"{first}-{batch}-{args.count}"
        functions, text = program(first, batch, args.count)
        stride = len(functions) // batch
        if not args.run_only:
            build_program(out, text, first * stride)
        elif ((out / "random_functions.s").read_text(encoding="utf-8").rstrip() != text.rstrip() or
              (out / "random_driver.c").read_text(encoding="utf-8") != DRIVER):
            raise RuntimeError(f"stale generated sources in {out}, rebuild before --run-only")
        if not args.build_only:
            verify(out / "NativeRandomCode.app", args.runner.resolve(), functions, first, stride, args.rounds)


if __name__ == "__main__":
    main()
