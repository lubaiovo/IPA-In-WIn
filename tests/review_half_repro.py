"""FEAT_FP16 corner cases found in review, with the results worked out by hand from the Arm ARM pseudocode
(FixedToFP, FPToFixed, FPCompareEQ, FPRecipEstimate, FPRSqrtEstimate, FPDiv). No reference emulator is needed.

    python tests/review_half_repro.py <runner> <new folder>

Each case is one instruction word, FPCR = 0, FPSR = 0 before it. Lanes are 16 bits wide, lane 0 first.
"""
from pathlib import Path
import argparse
import struct
import sys

sys.path.insert(0, str(Path(__file__).parent))
import review_features2 as harness  # noqa: E402

IOC, DZC, IXC = 1, 2, 16


def lanes(*values):
    """Eight half lanes; the listed ones first, the rest zero."""
    return sum(value << 16 * index for index, value in enumerate(values))


# (text, word, V1, V2, V0 after, X0 after or None, FPSR after)
CASES = [
    # Fixed-point conversions on half elements: fbits = 32 - immh:immb.
    # 3 / 2^1 = 1.5, exact.
    ("scvtf h0, h1, #1", 0x5f1fe420, lanes(0x0003, 0x7c01), 0, lanes(0x3e00), None, 0),
    # -3 / 2 = -1.5, exact.
    ("scvtf h0, h1, #1 (negative)", 0x5f1fe420, lanes(0xfffd), 0, lanes(0xbe00), None, 0),
    # 65533 / 2 = 32766.5 lies between the halves 32752 and 32768 and is nearer to 32768: inexact.
    ("ucvtf h0, h1, #1", 0x7f1fe420, lanes(0xfffd), 0, lanes(0x7800), None, IXC),
    # 65535 / 65536 rounds to 1.0 (inexact); 32768 / 65536 = 0.5; 1 / 65536 = 2^-16 is an exact subnormal (256 * 2^-24).
    ("ucvtf v0.8h, v1.8h, #16", 0x6f10e420, lanes(0xffff, 0x8000, 0x0001, 0, 0x0400), 0,
     lanes(0x3c00, 0x3800, 0x0100, 0, 0x2400), None, IXC),
    # 1.5 * 16 = 24; -1.0 * 16 = -16; +infinity saturates (invalid); 0x3555 = 0.333251953125, times 16 = 5.33 -> 5 (inexact).
    ("fcvtzs v0.4h, v1.4h, #4", 0x0f1cfc20, lanes(0x3e00, 0xbc00, 0x7c00, 0x3555, 0x3e00), 0,
     lanes(0x0018, 0xfff0, 0x7fff, 0x0005), None, IOC | IXC),
    # 0.5 * 65536 = 32768.
    # -0.5 * 2 = -1: sixteen bits, and the rest of V0 is zero (Unicorn 2.1.4 extends the sign to bit 31 here).
    ("fcvtzs h0, h1, #1 (-0.5)", 0x5f1ffc20, lanes(0xb800, 0x3c00), 0, lanes(0xffff), None, 0),
    ("fcvtzu h0, h1, #16", 0x7f10fc20, lanes(0x3800, 0x3c00), 0, lanes(0x8000), None, 0),
    # -0.25 * 4 = -1: out of range for an unsigned result (invalid), result 0.
    ("fcvtzu h0, h1, #2 (-0.25)", 0x7f1efc20, lanes(0xb400), 0, lanes(0), None, IOC),
    # -0.25 * 2 = -0.5 truncates to zero: in range, inexact.
    ("fcvtzu h0, h1, #1 (-0.25)", 0x7f1ffc20, lanes(0xb400), 0, lanes(0), None, IXC),
    # FPToFixed rounds first and saturates after: -0.25 truncates to 0 (inexact), but its floor is -1 (invalid).
    ("fcvtzu w0, h1 (-0.25)", 0x1ef90020, lanes(0xb400), 0, None, 0, IXC),
    ("fcvtmu w0, h1 (-0.25)", 0x1ef10020, lanes(0xb400), 0, None, 0, IOC),
    ("fcvtnu x0, h1 (-0.5)", 0x9ee10020, lanes(0xb800), 0, None, 0, IXC),   # the tie goes to the even 0
    ("fcvtau w0, h1 (-0.5)", 0x1ee50020, lanes(0xb800), 0, None, 0, IOC),   # the tie goes away from zero, to -1
    ("fcvtzu w0, h1, #3 (-0.0625)", 0x1ed9f420, lanes(0xac00), 0, None, 0, IXC),  # -0.0625 * 8 = -0.5 -> 0
    ("fcvtzu w0, h1, #4 (-0.0625)", 0x1ed9f020, lanes(0xac00), 0, None, 0, IOC),  # -0.0625 * 16 = -1
    # A scalar compare reads lane 0 alone: the signalling NaN in lane 1 takes no part.
    ("fcmeq h0, h1, h2", 0x5e422420, lanes(0x3c00, 0x7c01), lanes(0x3c00, 0x3c00), lanes(0xffff), None, 0),
    ("fcmeq h0, h1, h2 (signalling NaN in lane 0)", 0x5e422420, lanes(0x7c01), lanes(0x3c00), lanes(0), None, IOC),
    # A 4H estimate has four lanes: 1.0 -> 511/512 = 0x3bfc. The absent upper lanes do not divide by zero.
    ("frecpe v0.4h, v1.4h", 0x0ef9d820, lanes(0x3c00, 0x3c00, 0x3c00, 0x3c00), 0, lanes(0x3bfc, 0x3bfc, 0x3bfc, 0x3bfc), None, 0),
    ("frsqrte v0.4h, v1.4h", 0x2ef9d820, lanes(0x3c00, 0x3c00, 0x3c00, 0x3c00), 0, lanes(0x3bfc, 0x3bfc, 0x3bfc, 0x3bfc), None, 0),
    ("frecpe v0.4h, v1.4h (a zero lane)", 0x0ef9d820, lanes(0x3c00, 0x0000, 0x3c00, 0x3c00), 0,
     lanes(0x3bfc, 0x7c00, 0x3bfc, 0x3bfc), None, DZC),
    # The same on single lanes, which every ARMv8.0 processor has: 3.0 / 2.0 and 1.0 / 1.0 are exact, and the two
    # absent lanes take no part (0 / 0 would be invalid).
    ("fdiv v0.2s, v1.2s, v2.2s", 0x2e22fc20, lanes(0, 0x4040, 0, 0x3f80), lanes(0, 0x4000, 0, 0x3f80), lanes(0, 0x3fc0, 0, 0x3f80), None, 0),
    ("frecpe v0.2s, v1.2s", 0x0ea1d820, lanes(0, 0x3f80, 0, 0x3f80), 0, lanes(0x8000, 0x3f7f, 0x8000, 0x3f7f), None, 0),
    # Fused multiply-add rounds once: 0x2401 * 0x27fe + 0x3c01 lies just below the midpoint above 0x3c01, and
    # 0x4001 * 0x47fe + 0x7bff just below the overflow threshold. Rounding to single first would land on both midpoints.
    ("fmla v0.8h, v1.8h, v2.8h", 0x4e420c20, lanes(*[0x2401] * 8), lanes(*[0x27fe] * 8), lanes(*[0x3c01] * 8), None, IXC),
]
START = {0x4e420c20: lanes(*[0x3c01] * 8)}  # V0 before the instruction, otherwise 0x1234 in every lane


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("runner", type=Path)
    parser.add_argument("out", type=Path)
    opts = parser.parse_args()
    opts.runner, opts.out = opts.runner.resolve(), opts.out.resolve()
    opts.out.mkdir(parents=True)
    harness.opts = opts
    failed = 0
    for index, (text, word, v1, v2, q0, x0, fpsr) in enumerate(CASES):
        start = START.get(word, lanes(*[0x1234] * 8))
        # One instruction per program: one that the translator refuses stops only its own case.
        done = harness.run(harness.program([(word, 0, start, v1, v2, start)]), f"Repro{index}")
        raw = done.stdout if len(done.stdout) == 32 else done.stdout.replace(b"\r\n", b"\n")
        if done.returncode or len(raw) != 32:
            tail = done.stderr.decode("utf8", "replace").strip().splitlines()[-1:] or [""]
            print(f"FAIL {text} ({word:08x}): not executed, exit {done.returncode & 0xffffffff:#x} {tail[0][:150]}", flush=True)
            failed += 1
            continue
        got_q0 = int.from_bytes(raw[:16], "little")
        got_x0, got_fpsr, _ = struct.unpack_from("<QII", raw, 16)
        problems = []
        if q0 is not None and got_q0 != q0:
            problems.append(f"V0 {got_q0:032x}, expected {q0:032x}")
        if x0 is not None and got_x0 != x0:
            problems.append(f"X0 {got_x0:#x}, expected {x0:#x}")
        if got_fpsr != fpsr:
            problems.append(f"FPSR {got_fpsr:#x}, expected {fpsr:#x}")
        failed += bool(problems)
        print("FAIL" if problems else "pass", f"{text} ({word:08x})", *problems, sep=": " if problems else " ", flush=True)
    print(f"{len(CASES)} cases, {failed} failed")
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
