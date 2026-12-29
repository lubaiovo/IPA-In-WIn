"""Calls and returns of the guest, which the translator keeps on the stack of the host (native/dynarmic_ext): a return to
a wrong address faults as a jump to it does, a recursion deeper than the stack keeps is right, and so are returns that
skip calls, follow a changed rounding mode or come back to code that was replaced."""
import ctypes
import os
import plistlib
import re
import struct
import subprocess
import tempfile
from pathlib import Path

DEPTH = 1024  # the returns that are kept: A64JitState::kHostReturns in native/dynarmic_ext/superblocks/backend/x64/a64_jitstate.h


def fixture(folder, name, words):
    """One __TEXT segment at a fixed address and LC_MAIN: nothing runs before the instructions."""
    app = folder / (name + ".app")
    app.mkdir(parents=True, exist_ok=True)
    (app / "Info.plist").write_bytes(plistlib.dumps({"CFBundleExecutable": name, "CFBundleIdentifier": "dev.ipaworkbench.native." + name.lower(),
                                                    "CFBundleName": name, "CFBundleVersion": "1"}))
    segment = struct.pack("<II16s4Q4I", 0x19, 72, b"__TEXT", 0x100000000, 16384, 0, 16384, 5, 5, 0, 0)
    commands = segment + struct.pack("<IIQQ", 0x80000028, 24, 0x1000, 0)
    header = struct.pack("<8I", 0xfeedfacf, 0x0100000c, 0, 2, 2, len(commands), 0, 0)
    data = (header + commands).ljust(0x1000, b"\0") + struct.pack("<%dI" % len(words), *words)
    (app / name).write_bytes(data.ljust(16384, b"\0"))
    return app


def recursion(depth):
    # depth calls: mov x19, x30; mov x0, #depth; bl f; mov w0, #0; ret x19;  f: stp x29, x30, [sp, #-16]!; subs x0, x0, #1; b.eq 1f; bl f; 1: ldp x29, x30, [sp], #16; ret
    return [0xaa1e03f3, 0xd2800000 + (depth << 5), 0x94000003, 0x52800000, 0xd65f0260,
            0xa9bf7bfd, 0xf1000400, 0x54000040, 0x97fffffd, 0xa8c17bfd, 0xd65f03c0]


CALLER = [0xaa1e03f3, 0x94000003, 0x52800000, 0xd65f0260]  # mov x19, x30; bl f; mov w0, #0; ret x19
CASES = {
    "jump-to-no-code": [0x92800009, 0xd61f0120],  # mov x9, #-1; br x9
    "return-to-no-code": [0x92800009, 0xd65f0120],  # mov x9, #-1; ret x9
    # adr x10, .+12; blr x10; brk #1; mov x9, #-1; ret x9: one kept return lies above the one that is looked for
    "return-to-no-code-past-a-call": [0x1000006a, 0xd63f0140, 0xd4200020, 0x92800009, 0xd65f0120],
    "recursion-as-deep-as-kept": recursion(DEPTH),
    "recursion-one-deeper": recursion(DEPTH + 1),
    # blr x30, then nested calls that are left by one return through the link kept in x9
    "return-past-15-calls": [0xaa1e03f3, 0x100000be, 0x14000001, 0xd63f03c0, 0x52800000, 0xd65f0260, 0xaa1e03e9] + [0x94000001] * 15 + [0xd65f0120],
    "return-past-16-calls": [0xaa1e03f3, 0x100000be, 0x14000001, 0xd63f03c0, 0x52800000, 0xd65f0260, 0xaa1e03e9] + [0x94000001] * 16 + [0xd65f0120],
    # mov x19,x30; bl f; fmov d0,#0.5; frinti d0,d0; fcvtzs w0,d0; sub w0,w0,#1; ret x19
    # f: mov x9,#0x400000; msr fpcr,x9; ret. FRINTI translates with the caller's new mode (+inf), not ties-to-even.
    "rounding-mode-changed-in-the-callee": [0xaa1e03f3, 0x94000006, 0x1e6c1000, 0x1e67c000, 0x1e780000,
                                           0x51000400, 0xd65f0260, 0xd2a00809, 0xd51b4409, 0xd65f03c0],
    # Both pairs straddle the split in JitState. Check both full lanes in a different block after the RET.
    # mov x19,x30; mov x15,#-1; mov x16,#1,lsl #48; bl f; cmp x14,x15; b.ne bad; cmp x17,x16; b.ne bad
    # mov w0,#0; ret x19; bad: brk #1; f: stp x15,x16,[sp,#-16]!; ldp x14,x17,[sp],#16; ret
    "split-register-pair": [0xaa1e03f3, 0x9280000f, 0xd2e00030, 0x94000008, 0xeb0f01df, 0x540000a1, 0xeb10023f,
                            0x54000061, 0x52800000, 0xd65f0260, 0xd4200020, 0xa9bf43ef, 0xa8c147ee, 0xd65f03c0],
    "fault-in-the-callee": CALLER + [0xd2800009, 0x3dc00121, 0xd65f03c0],  # mov x9, #0; ldr q1, [x9]; ret
    # ic ivau, x30 at the second visit of the callee: the code it returns to is translated again
    "caller-replaced-in-the-callee": [0xaa1e03f3, 0xd2800040, 0x94000005, 0xf1000400, 0x54ffffc1, 0x52800000,
                                      0xd65f0260, 0xf100041f, 0x54000041, 0xd50b753e, 0xd65f03c0],
}
FAULT = {"jump-to-no-code": "execute fault at 0xffffffffffffffff", "return-to-no-code": "execute fault at 0xffffffffffffffff",
         "return-to-no-code-past-a-call": "execute fault at 0xffffffffffffffff", "fault-in-the-callee": "read fault at 0x0 size 16"}
# Returns that did not find themselves on the stack, of all: the code is new, so each return is found only if the
# call before it was made in translated code. A recursion deeper than the stack loses all that it kept, once.
MISSED = {"recursion-as-deep-as-kept": (0, 2), "recursion-one-deeper": (DEPTH, DEPTH + 2)}


def verify(runner, folder):
    folder = Path(folder)
    folder.mkdir(parents=True, exist_ok=True)
    ctypes.windll.kernel32.SetErrorMode(3)  # a runner that fails must not wait for a dialog
    results = []
    for name, words in CASES.items():
        with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as cache:  # each from new code
            run = subprocess.run([str(runner), str(fixture(folder, name, words)), "--mute-audio", "--fast-faults", "--host-cache", cache],
                                 capture_output=True, creationflags=0x08000000, timeout=30, env=dict(os.environ, IPA_TRACE_DISPATCH="1"))
        log = (run.stdout + run.stderr).decode("utf8", "replace")
        (folder / (name + ".txt")).write_text(log, encoding="utf8")
        if name in FAULT:
            passed = run.returncode == 134 and FAULT[name] in log
        else:
            passed = run.returncode == 0 and "status=exited exit=0" in log
        missed = re.search(r"rsb_miss=(\d+)", log)
        if name in MISSED:
            passed = passed and bool(missed) and MISSED[name][0] <= int(missed[1]) <= MISSED[name][1]
        results.append((name, passed, f"exit={run.returncode & 0xffffffff:#x} missed={missed[1] if missed else None} " + log[-500:]))
    return results


if __name__ == "__main__":
    import argparse
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True, help="a new folder")
    args = parser.parse_args()
    failed = 0
    for name, passed, detail in verify(args.runner.resolve(), args.out):
        print("PASS" if passed else "FAIL", name, "" if passed else detail)
        failed += not passed
    raise SystemExit(1 if failed else 0)
