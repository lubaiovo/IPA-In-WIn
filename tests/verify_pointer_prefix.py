"""Use NativePinchZoom with exactly one prefix-only endpoint."""
import re
import sys
import time

from verify_pointer_lifetime import finger, mouse, run, wheel


def legacy(w):
    # Ordinary button and wheel reports never need the extension.
    mouse(w, 0x201)
    w.wait(r"^hand 1 \+1")
    mouse(w, 0x202)
    w.wait(r"^hand 0 \+0 -1")
    w.wheel(195, 420, -1)
    w.wait(r"^hand 1 \+1")
    w.wait(r"^hand 0 \+0 -1")
    wheel(w, (195, 420), [120])
    w.wait(r"^hand 1 \+1", 3)
    w.wait(r"^hand 0 \+0 -1")
    expected = 3
    if not old_runner:
        # An old runner has no simulated WM_POINTER messages.
        finger(w, 0x246, 4)
        w.wait(r"^hand 1 \+1 -0 cancel=0 at 1[45]\d\.")
        finger(w, 0x246, 5, 270)
        finger(w, 0x245, 5, 290)
        finger(w, 0x245, 4, 120)
        time.sleep(.12)
        finger(w, 0x247, 4, 120)
        w.wait(r"^hand 0 \+0 -1")
        finger(w, 0x245, 5, 310)
        finger(w, 0x247, 5, 310)
        finger(w, 0x246, 4)
        w.wait(r"^hand 1 \+1")
        finger(w, 0x24C, 4)
        w.wait(r"^hand 0 \+0 -0 cancel=1")
        expected += 2
    time.sleep(.15)
    rows = re.findall(r"^hand (\d+) \+(\d+) -(\d+) cancel=(\d+)", w.text(), re.M)
    totals = [sum(int(row[i]) for row in rows) for i in (1, 2, 3)]
    assert max(int(row[0]) for row in rows) == 1 and rows[-1][0] == "0", rows
    assert totals == [expected, expected - int(not old_runner), int(not old_runner)], rows
    print("down/up/cancel", totals)


if __name__ == "__main__":
    old_runner = "--old-runner" in sys.argv
    if old_runner:
        sys.argv.remove("--old-runner")
    run(legacy)
