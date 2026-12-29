"""The last touch can be up but still waiting for its sampling slot."""
import re
import time

from verify_pointer_lifetime import finger, mouse, run


def handoff(w):
    for i in range(4):
        finger(w, 0x246, 70+i, 100)
        finger(w, 0x247, 70+i, 100)
        mouse(w, 0x201, .7)
        mouse(w, 0x202, .7)
        time.sleep(.25)
    time.sleep(.4)
    rows = re.findall(r"^hand (\d+) \+(\d+) -(\d+) cancel=(\d+) at ([\d.]+)", w.text(), re.M)
    starts = [round(float(x)) for _, began, _, _, x in rows if began == "1"]
    print("touch, mouse starts:", starts)
    assert len(starts) == 8 and all(abs(x - (273 if i % 2 else 100)) < 2 for i, x in enumerate(starts))
    assert sum(int(row[2]) for row in rows) == 8 and rows[-1][0] == "0"


if __name__ == "__main__":
    run(handoff)
