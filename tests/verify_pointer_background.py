"""Background notification with a captured touch but no WM_KILLFOCUS."""
import re
import time

from verify_pointer_lifetime import finger, run, wheel
from verify_window_keyboard import CONTROL


def background(w):
    time.sleep(.7)
    w.type("\u4e2d")
    w.wait(r"^text <\u4e2d>")
    w.down(CONTROL)
    wheel(w, (195, 330), [120])
    w.up(CONTROL)
    for _ in range(2):
        w.wait(r"^touch ended")
    w.type("a")
    w.wait(r"^text <\u4e2da>")
    finger(w, 0x246, 31)
    w.wait(r"^touch began")
    w.type("!")
    w.wait(r"^background")
    w.wait(r"^foreground")
    lines = re.findall(r"^touch (\w+)", w.text(), re.M)
    assert lines == ["began", "began", "ended", "ended", "began", "cancelled"], lines
    finger(w, 0x247, 31)
    w.click(180, 300)
    w.wait(r"^touch began")
    w.wait(r"^touch ended")
    print("text preserved, pinch ended, background cancelled, foreground tap delivered")


if __name__ == "__main__":
    run(background, "nativepointerbackground", r"^field ready")
