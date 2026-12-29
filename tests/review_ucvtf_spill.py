"""UCVTF Sd, Xn while every host register holds a live value (found in review with tests/review_pressure.py).

    python tests/review_ucvtf_spill.py --runner <runner> --out <new folder>

Without AVX-512 the emitter asked for its second scratch register after the branch on the operand's sign. With no
register free, the allocator's move of a live value to the stack was therefore emitted on the side for operands with
the top bit set only; for all other operands the value was later read from a stack slot that it had never reached.
Only --fast-faults keeps enough values in registers for that (blocks go on past branches, registers are stored late).

The program calls one function twice. Worked out from the Arm ARM:
  first call:  X15 = 0x8000000000000000, ADDS X13, X3, X6, LSR #17 = 1 + 0: N = V = 0, so B.GE is taken;
  second call: X15 = 1, ADDS = 0x8000000000000000 + 0: N = 1, V = 0, so B.GE is not taken, and
               STR W7, [X20], #-4 stores 0x1234 at X19 + 256 and leaves X20 = X19 + 252.
main returns 0 when both hold. The wrong code read the first call's flags in the second call, took the branch and
returned 1.
"""
from pathlib import Path
import argparse
import ctypes
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).parent))
from verify_return_stack import fixture  # noqa: E402

WORDS = [
    # main:
    0xa9be7bfd,  # stp x29, x30, [sp, #-32]!
    0xa90153f3,  # stp x19, x20, [sp, #16]
    0xd11003ff,  # sub sp, sp, #1024
    0x910003f3,  # mov x19, sp
    0x91040274,  # add x20, x19, #256
    0x4f00e410,  # movi v16.16b, #0
    0x1e2e1003,  # fmov s3, #1.0
    0xd2804000,  # mov x0, #0x200
    0xd2800023,  # mov x3, #1
    0xd2800006,  # mov x6, #0
    0xd2824687,  # mov x7, #0x1234
    0xd28000ac,  # mov x12, #5
    0xd2f0000f,  # mov x15, #0x8000000000000000
    0x94000010,  # bl func
    0xd2f00003,  # mov x3, #0x8000000000000000
    0xd280002f,  # mov x15, #1
    0x9400000d,  # bl func
    0xcb130289,  # sub x9, x20, x19
    0xd103f129,  # sub x9, x9, #252
    0xb941026a,  # ldr w10, [x19, #256]
    0x5282468b,  # mov w11, #0x1234
    0x4a0b014a,  # eor w10, w10, w11
    0xaa0a0129,  # orr x9, x9, x10
    0xf100013f,  # cmp x9, #0
    0x1a9f07e0,  # cset w0, ne
    0x911003ff,  # add sp, sp, #1024
    0xa94153f3,  # ldp x19, x20, [sp, #16]
    0xa8c27bfd,  # ldp x29, x30, [sp], #32
    0xd65f03c0,  # ret
    # func: by UCVTF the block that begins after the call has a live value in every host register it may use.
    0xa9bf7bfd,  # stp x29, x30, [sp, #-16]!
    0x94000010,  # bl leaf
    0x93c024e1,  # extr x1, x7, x0, #9
    0x2d4c1260,  # ldp s0, s4, [x19, #96]
    0xab46446d,  # adds x13, x3, x6, lsr #17
    0x93407d8b,  # sxtw x11, w12
    0x1e790202,  # fcvtzu w2, d16
    0x9e2301f1,  # ucvtf s17, x15
    0x1a8f746e,  # csinc w14, w3, w15, vc
    0x5400006a,  # b.ge +12
    0xda80c042,  # csinv x2, x2, x0, gt
    0xb81fc687,  # str w7, [x20], #-4
    0x3400002c,  # cbz w12, +4
    0x9105c262,  # add x2, x19, #368
    0xb940204d,  # ldr w13, [x2, #32]
    0xa8c17bfd,  # ldp x29, x30, [sp], #16
    0xd65f03c0,  # ret
    # leaf:
    0x1e232070,  # fcmpe s3, s3
    0xd65f03c0,  # ret
]


def verify(runner, folder):
    folder = Path(folder)
    folder.mkdir(parents=True)
    ctypes.windll.kernel32.SetErrorMode(3)  # a runner that fails must not wait for a dialog
    results = []
    for mode, options in (("precise", []), ("fast", ["--fast-faults"])):
        with tempfile.TemporaryDirectory(dir=folder, ignore_cleanup_errors=True) as cache:  # from new code
            run = subprocess.run([str(runner), str(fixture(folder, "UcvtfSpill", WORDS)), "--mute-audio", *options, "--host-cache", cache],
                                 capture_output=True, creationflags=0x08000000, timeout=60)
        log = (run.stdout + run.stderr).decode("utf8", "replace")
        (folder / (mode + ".txt")).write_text(log, encoding="utf8")
        results.append((mode, run.returncode == 0 and "status=exited exit=0" in log, f"exit={run.returncode & 0xffffffff:#x} " + log[-300:]))
    return results


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True, help="a new folder")
    args = parser.parse_args()
    failed = 0
    for mode, passed, detail in verify(args.runner.resolve(), args.out.resolve()):
        print("PASS" if passed else "FAIL", mode, "" if passed else detail)
        failed += not passed
    raise SystemExit(1 if failed else 0)
