"""The keyboard, the characters of the input method and the wheel of the PC, sent to the hidden window of a UIKit App."""
import ctypes
import json
import re
import subprocess
import sys
import tempfile
import time
from ctypes import wintypes
from pathlib import Path

from verify_text_input import find_picture

WIDTH, HEIGHT = 390, 844
KEYDOWN, KEYUP, CHAR, WHEEL, HWHEEL = 0x100, 0x101, 0x102, 0x20A, 0x20E
BACK, TAB, RETURN, SHIFT, CONTROL, LEFT, RIGHT, DELETE = 8, 9, 13, 0x10, 0x11, 0x25, 0x27, 0x2E
EXTENDED = {LEFT, RIGHT, DELETE}


class Window:
    def __init__(self, process, log, deadline, launched=True, *, points=(WIDTH, HEIGHT)):
        self.points_wide, self.points_high = points
        self.process, self.log, self.deadline, self.seen = process, Path(log), deadline, 0
        self.user, self.picture = find_picture(process.pid, deadline, launched)
        self.user.GetParent.restype = wintypes.HWND
        self.user.GetParent.argtypes = [wintypes.HWND]
        self.user.PostMessageW.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM]
        self.frame = self.user.GetParent(self.picture)
        area = wintypes.RECT()
        self.user.GetClientRect(wintypes.HWND(self.picture), ctypes.byref(area))
        self.width, self.height = area.right, area.bottom
        # Windows reads posted keys with the Ctrl, Alt, Shift and Caps Lock of the real keyboard (TranslateMessage,
        # GetKeyState). Attached to the thread of the window, the test gives it a key state of its own in down().
        kernel = ctypes.WinDLL("kernel32", use_last_error=True)
        self.user.PeekMessageW(ctypes.byref(wintypes.MSG()), None, 0, 0, 0)  # gives this thread a message queue
        if not self.user.AttachThreadInput(kernel.GetCurrentThreadId(), self.user.GetWindowThreadProcessId(wintypes.HWND(self.frame), None), True):
            raise ctypes.WinError(ctypes.get_last_error())

    def text(self):
        return self.log.read_bytes().decode("utf8", "replace").replace("\r\n", "\n")

    def wait(self, pattern, seconds=20):
        """The next line that matches, after the one of the last call."""
        end = min(self.deadline, time.monotonic() + seconds)
        while True:
            text = self.text()
            found = re.compile(pattern, re.M).search(text, self.seen)
            if found:
                self.seen = found.end()
                return found
            if self.process.poll() is not None or time.monotonic() > end:
                raise RuntimeError(f"missing {pattern!r}, runner exit={self.process.poll()}; the App said:\n" +
                                   "\n".join(re.findall(r"^(?:list|pager|row|press|name|secret|letter|copied|pasted|\[exec\] stopped|IPAShim).*", text, re.M)[-25:]))
            time.sleep(0.02)

    def post(self, window, message, wparam, lparam):
        if not self.user.PostMessageW(window, message, wparam, lparam):
            raise ctypes.WinError(ctypes.get_last_error())

    def down(self, key, again=False):
        if not self.user.SetKeyboardState((ctypes.c_ubyte * 256)()):
            raise ctypes.WinError(ctypes.get_last_error())
        self.post(self.frame, KEYDOWN, key, 1 | (key in EXTENDED) << 24 | again << 30)

    def up(self, key):
        self.post(self.frame, KEYUP, key, 0xC0000001 | (key in EXTENDED) << 24)

    def press(self, key, *held):
        for other in held:
            self.down(other)
        self.down(key)
        self.up(key)
        if CONTROL in held:  # posted keys do not change the keyboard state: Windows makes a letter of this one
            time.sleep(0.6)
        for other in reversed(held):
            self.up(other)

    def type(self, text):  # as from the input method: one message for each UTF-16 unit
        data = text.encode("utf-16-le")
        for i in range(0, len(data), 2):
            self.post(self.frame, CHAR, data[i] | data[i + 1] << 8, 1)

    def click(self, x, y):
        at = round(y * self.height / self.points_high) << 16 | round(x * self.width / self.points_wide)
        for message, buttons in ((0x201, 1), (0x202, 0)):
            self.post(self.picture, message, buttons, at)
            time.sleep(0.05)

    def drag(self, x, y, to, steps=25):
        at = lambda x: round(y * self.height / self.points_high) << 16 | round(x * self.width / self.points_wide)
        self.post(self.picture, 0x201, 1, at(x))
        for i in range(1, steps + 1):
            time.sleep(0.01)
            self.post(self.picture, 0x200, 1, at(x + (to - x) * i / steps))
        self.post(self.picture, 0x202, 0, at(to))

    def wheel(self, x, y, notches, sideways=False):
        point = wintypes.POINT(round(x * self.width / self.points_wide), round(y * self.height / self.points_high))
        self.user.ClientToScreen(wintypes.HWND(self.picture), ctypes.byref(point))
        at = (point.y & 0xFFFF) << 16 | (point.x & 0xFFFF)
        self.post(self.picture, HWHEEL if sideways else WHEEL, (round(notches * 120) & 0xFFFF) << 16, ctypes.c_int32(at).value)


def scroll(w, result):
    w.wheel(195, 400, -1)
    leaves, rests = int(w.wait(r"^list leaves at (-?\d+)")[1]), int(w.wait(r"^list rests at (-?\d+)")[1])
    result["one notch"] = {"leaves": leaves, "rests": rests}
    # The finger goes all 100 points of a notch, 0.24 s long, and is still down at the next notch of a slow turn.
    assert 90 <= leaves <= 110 and 220 <= rests <= 330, result
    for _ in range(10):
        w.wheel(195, 400, -1)
        time.sleep(0.03)
    result["ten more"] = int(w.wait(r"^list rests at (-?\d+)")[1]) - rests
    assert 850 <= result["ten more"] <= 1500, result
    w.wheel(195, 400, 30)
    w.wait(r"^list rests at 0$")
    w.wheel(195, 670, -1)
    w.wait(r"^pager rests at 240$")
    w.wheel(195, 670, 1)
    w.wait(r"^pager rests at 0$")
    # The button may go down while the wheel still turns, and a click is a click afterwards.
    w.wheel(195, 400, -3)
    time.sleep(0.03)
    w.click(195, 400)
    w.wait(r"^list rests at (-?\d+)")
    time.sleep(0.5)
    w.click(195, 400)
    result["row"] = int(w.wait(r"^row (\d+) chosen")[1])
    assert "chosen" not in w.text()[w.seen:], "a turn of the wheel chose a row"


def keys(w, result):
    for key, usage, text in ((ord("W"), 26, "w"), (0x20, 44, " "), (ord("7"), 36, "7")):
        w.down(key)
        w.wait(rf'^press {usage} down "{text}"')
        w.down(key, again=True)
        w.up(key)
        w.wait(rf'^press {usage} up "{text}"')
    w.press(ord("W"), SHIFT)
    w.wait(r"^press 225 down")
    w.wait(r'^press 26 down "W"')
    w.wait(r"^press 225 up")
    w.type("x")  # no text field: a character alone goes nowhere
    result["keys without a text field"] = 4


def typing(w, result):
    w.click(100, 80)
    w.wait(r"^name editing")
    time.sleep(0.8)
    w.press(ord("H"))
    w.wait(r'^name asks 0\+0 "h"')
    w.type("i 你好😀")
    w.wait(r'^name = "hi 你好😀" at 7\+0')
    w.type("#")  # the delegate says no
    w.wait(r'^name asks 7\+0 "#"')
    w.press(BACK)
    w.wait(r'^name = "hi 你好" at 5\+0')
    w.press(LEFT)
    w.press(LEFT)
    w.wait(r'^name = "hi 你好" at 3\+0')
    w.type("大家")
    w.wait(r'^name = "hi 大家你好" at 5\+0')
    w.press(RIGHT, SHIFT)
    w.wait(r'^name = "hi 大家你好" at 5\+1')
    w.press(DELETE)
    w.wait(r'^name = "hi 大家好" at 5\+0')
    # Text right after a key keeps its place.
    w.press(LEFT)
    w.type("们")
    w.press(BACK)
    w.type("人")
    w.wait(r'^name = "hi 大人家好" at 5\+0')
    w.press(ord("A"), CONTROL)
    w.wait(r'^name = "hi 大人家好" at 0\+7')
    w.press(ord("C"), CONTROL)
    copied = time.monotonic()
    w.press(RIGHT)
    w.wait(r'^name = "hi 大人家好" at 7\+0')
    # The first copy of an App takes a second or more to the window, because filecoordinationd starts for it. Until
    # then Ctrl+V has nothing to insert, and Ctrl (usage 227) goes up again without a change of the text.
    while True:
        result["first copy, ms"] = round((time.monotonic() - copied) * 1000)
        w.press(ord("V"), CONTROL)
        if w.wait(r'^name = "hi 大人家好hi 大人家好" at 14\+0|^press 227 up')[0].startswith("name"):
            break
        assert result["first copy, ms"] < 10000, result
    w.down(BACK)
    for _ in range(7):
        time.sleep(0.03)
        w.down(BACK, again=True)
    w.up(BACK)
    w.wait(r'^name = "hi 大人" at 5\+0|^name = "hi 大人家" at 6\+0')
    result["held delete"] = w.text()[w.seen - 40:w.seen].splitlines()[-1]
    w.press(ord("A"), CONTROL)
    w.wait(r"at 0\+\d+")
    w.press(ord("X"), CONTROL)
    w.wait(r'^name = "" at 0\+0')
    w.press(ord("Z"), CONTROL)
    w.wait(r'^name = "hi 大人')
    time.sleep(0.5)
    w.press(ord("A"), CONTROL)
    w.wait(r"at 0\+\d+")
    w.press(ord("X"), CONTROL)
    w.wait(r'^name = "" at 0\+0')
    w.type("好")
    w.wait(r'^name = "好" at 1\+0')
    w.press(RETURN)
    w.wait(r"^name returns")
    w.wait(r"^name done")
    time.sleep(1)
    w.click(290, 80)
    w.wait(r"^secret editing")
    time.sleep(0.8)
    w.type("p1")
    w.wait(r'^secret = "p1" at 2\+0')
    w.click(190, 180)
    w.wait(r"^letter editing")
    time.sleep(0.8)
    w.type("第一行")
    w.press(RETURN)
    w.type("第二行")
    w.wait(r'^letter = "第一行\|第二行" at 7\+0')
    result["text"] = "hi 你好😀, 第一行|第二行"
    # A picture goes through the clipboard of Windows as a CF_DIB: 61x40, orange above blue, the right half on white.
    w.press(ord("E"), CONTROL)
    w.wait(r"^copied a picture")
    time.sleep(1)
    w.press(ord("V"), CONTROL)
    w.wait(r"^pasted 61x40 ff6600ff ffffffff")
    result["picture"] = "61x40"
    # Five million characters: the App keeps running, and the text is there for the PC.
    w.press(ord("L"), CONTROL)
    w.wait(r"^copied a long text")
    time.sleep(2)
    w.type("。")
    w.wait(r'^letter = "第一行\|第二行。" at 8\+0')
    result["long_text"] = 5 << 20


def back(w, result):
    w.press(ord("P"), CONTROL)
    w.wait(r"^page 2 shows")
    time.sleep(0.5)
    w.drag(120, 500, 380)
    w.wait(r"^page touched")
    time.sleep(1)
    assert "shows" not in w.text()[w.seen:], "a drag from the middle of the screen went back"
    w.drag(3, 500, 300)
    w.wait(r"^page 1 shows")
    result["swipe back"] = "from the edge only"


def pinyin(w, result):
    """Letters of the on-screen keyboard become Chinese characters; those of the PC stay what they are."""
    keys = {letter: (19.5 + 39 * i + shift, y) for row, y, shift in (("qwertyuiop", 656, 0), ("asdfghjkl", 710, 19.5), ("\0zxcvbnm", 765, 19.5))
            for i, letter in enumerate(row)}

    def tap(letters):
        for letter in letters:
            w.click(*keys[letter])
            time.sleep(0.4)

    tap("nihao")
    w.wait(r"^text 'ni\shao' composing$")  # a thin space, U+2006
    time.sleep(1)
    w.click(195, 819)  # the space bar takes the first candidate
    w.wait(r"^text '你好'$")
    w.type("abc中")
    w.wait(r"^text '你好abc中'$")
    tap("shi")
    w.wait(r"^text '你好abc中shi' composing$")
    w.press(BACK)
    w.wait(r"^text '你好abc中sh' composing$")
    tap("i")
    w.wait(r"^text '你好abc中shi' composing$")
    time.sleep(1)
    w.click(26, 610)  # the first candidate itself
    result["chinese_keyboard"] = w.wait(r"^text '你好abc中([\u4e00-\u9fff])'$")[1]


def verify(runner, scene, app, cache, shim, log, *, seconds=150, chinese=False):
    result = {}
    with tempfile.TemporaryDirectory() as tmp, Path(log).open("wb") as output:
        settings, frame = Path(tmp) / "display.json", Path(tmp) / "frame.bmp"
        settings.write_text(json.dumps({"profile": "iphone13", "orientation": "portrait", **({"languages": ["zh-Hans"], "region": "CN"} if chinese else {"languages": ["en"], "region": "US"})}), encoding="utf8")
        process = subprocess.Popen([str(v) for v in (
            runner, scene, "--client-app", app, "--dyld-cache", cache, "--dyld-start", "--launchd-service",
            "com.apple.frontboard.systemappservices", "--shim", shim, "--hidden-window", "--mute-audio", "--device-state", Path(tmp) / "device",
            "--display-settings", settings, "--capture-frame", frame, "--exec-timeout-ms", seconds * 1000,
            "--", f"dev.ipaworkbench.native.native{'pinyinkeyboard' if chinese else 'keyboardinput'}")], stdout=output, stderr=subprocess.STDOUT, creationflags=0x08000000)
        try:
            w = Window(process, log, time.monotonic() + seconds)
            w.wait(r"^keyboard zh-Hans" if chinese else r"^keyboard sample ready", 60)
            time.sleep(3 if chinese else 1)
            for part in (pinyin,) if chinese else (scroll, keys, typing, back):
                part(w, result)
            text = w.text()
            if "unsupported" in text.lower() or process.poll() is not None:
                raise RuntimeError(f"the App stopped or met something unsupported, exit={process.poll()}")
        finally:
            process.kill()
            process.wait()
    return result


def build(output_dir=None, chinese=False):
    name = "PinyinKeyboard" if chinese else "KeyboardInput"
    root = Path(__file__).resolve().parents[1]
    sys.path[:0] = [str(root / "scripts")]
    from build_native_dyld_sample import build_system_sample, entitle
    return entitle(build_system_sample("Native" + name, "pinyin_keyboard.m" if chinese else "keyboard_input.m",
                                       *"-framework UIKit -framework CoreGraphics -framework Foundation -lobjc -fobjc-arc".split(),
                                       **({"output_dir": output_dir} if output_dir else {})), f"dev.ipaworkbench.native.native{name.lower()}")


if __name__ == "__main__":
    import argparse
    root = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--shim", type=Path, required=True)
    parser.add_argument("--scene", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True, help="a new folder")
    args = parser.parse_args()
    args.out.mkdir(parents=True)
    sys.stdout.reconfigure(encoding="utf-8")
    for chinese in (False, True):
        print(json.dumps(verify(args.runner, args.scene, build(args.out.resolve(), chinese), root / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e",
                                args.shim, args.out / ("pinyin.log" if chinese else "run.log"), chinese=chinese), ensure_ascii=False, indent=1))
