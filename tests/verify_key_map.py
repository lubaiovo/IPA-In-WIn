"""Exercise keyboard contacts through UIKit, without desktop mouse injection."""
import argparse
import ctypes
from ctypes import wintypes
import os
import struct
import zlib
import json
import math
from pathlib import Path
import plistlib
import re
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / "scripts"), str(ROOT / "tests")]
from verify_window_keyboard import HEIGHT, WIDTH, RETURN, Window  # noqa: E402

MAP = [
    {"type": "tap", "key": "J", "at": [.75, .75]},
    {"type": "tap", "key": "K", "at": [.9, .7]},
    {"type": "tap", "key": "L", "at": [.9, .6]},
    {"type": "tap", "key": "I", "at": [.9, .5]},
    {"type": "stick", "keys": list("WASD"), "center": [.25, .75], "radius": .2},
    {"type": "look", "key": "Q", "min": [.4, .3], "max": [.8, .5]},
    {"type": "swipe", "key": "E", "from": [.2, .6], "to": [.8, .3], "ms": 180},
    {"type": "tap", "key": "PadA", "at": [.6, .9]},
    {"type": "tap", "key": "PadRT", "at": [.7, .85]},
    {"type": "stick", "keys": ["PadUp", "PadLeft", "PadDown", "PadRight"], "center": [.25, .75], "radius": .1},
]
EXTRA = [
    {"type": "look", "key": "MouseRight", "min": [.48, .19], "max": [.88, .63], "toggle": True},
    {"type": "drag", "key": "R", "at": [.78, .78], "sensitivity": 2},
    {"type": "drag", "key": "F12", "at": [.91, .70]},
    {"type": "tap", "key": "MouseLeft", "at": [.88, .84]},
    {"type": "tap", "key": "MouseMiddle", "at": [.14, .28]},
    {"type": "tap", "key": "MouseX1", "at": [.23, .28]},
    {"type": "tap", "key": "MouseX2", "at": [.32, .28]},
    {"type": "tap", "key": "WheelUp", "at": [.91, .35]},
    {"type": "tap", "key": "Alt", "at": [.12, .46]},
    {"type": "tap", "key": "Num7", "at": [.53, .78]},
    {"type": "tap", "key": "Semicolon", "at": [.61, .78]},
    {"type": "tap", "key": "PageDown", "at": [.93, .50]},
    {"type": "stick", "keys": list("WASD"), "center": [.23, .72], "radius": .135},
    {"type": "swipe", "key": "E", "from": [.36, .53], "to": [.49, .34]},
]
F1, F2, ESC, CTRL = 0x70, 0x71, 27, 17
FINGER = r"^finger (\S+) (\w+) ([\d.-]+) ([\d.-]+)$"


def build():
    from build_native_dyld_sample import build_system_sample
    app = build_system_sample("NativeKeyMap", "key_map.m", "-fobjc-arc",
                              "-framework", "Foundation", "-framework", "UIKit", "-framework", "CoreGraphics")
    info = plistlib.loads((app / "Info.plist").read_bytes())
    info["UILaunchScreen"] = {}
    info["UIDeviceFamily"] = [1, 2]
    info["UISupportedInterfaceOrientations"] = ["UIInterfaceOrientation" + name for name in
                                                ("Portrait", "LandscapeLeft", "LandscapeRight")]
    (app / "Info.plist").write_bytes(plistlib.dumps(info))
    return app


def at(p, x, y):
    return math.dist(p, (x, y)) < 2


def event(w, phase, identity=None, xy=None):
    found = w.wait(FINGER, seconds=6)
    assert found[2] == phase and (identity is None or found[1] == identity), (found[0], phase, identity)
    p = float(found[3]), float(found[4])
    if xy:
        assert at(p, *xy), (found[0], xy)
    return found[1], p


def path(w, identity, target):
    points = []
    for _ in range(100):
        _, p = event(w, "move", identity)
        points.append(p)
        if at(p, *target):
            return points
    raise AssertionError((points, target))


def mouse(w, msg, x, y, buttons=0):
    w.post(w.picture, msg, buttons, (round(y) & 65535) << 16 | (round(x) & 65535))


def verify_default(w):
    w.down(ord("W"))
    w.down(ord("W"), again=True)
    w.up(ord("W"))
    w.wait(r"^press 26 up$")
    assert re.findall(r"^press .*", w.text(), re.M) == ["press 26 down", "press 26 up"]
    assert not re.search(FINGER, w.text(), re.M)
    w.click(190, 300)
    button, _ = event(w, "down", xy=(190, 300))
    event(w, "up", button, (190, 300))


def verify_map(w):
    results = {}
    j, k, q = map(ord, "JKQ")
    w.down(j)
    w.down(j, again=True)
    j_id, _ = event(w, "down", xy=(.75 * WIDTH, .75 * HEIGHT))
    mouse(w, 0x201, w.width / 2, w.height / 2, 1)
    button, _ = event(w, "down", xy=(WIDTH / 2, HEIGHT / 2))
    w.down(k)
    k_id, _ = event(w, "down", xy=(.9 * WIDTH, .7 * HEIGHT))
    assert len({button, j_id, k_id}) == 3
    w.up(j)
    event(w, "up", j_id)
    mouse(w, 0x200, w.width * .6, w.height / 2, 1)
    path(w, button, (.6 * WIDTH, HEIGHT / 2))
    mouse(w, 0x202, w.width * .6, w.height / 2)
    event(w, "up", button)
    w.up(k)
    event(w, "up", k_id)
    results["tap_and_mouse"] = 3

    cx, cy, r = WIDTH / 4, HEIGHT * .75, min(WIDTH, HEIGHT) * .2
    w.down(ord("W"))
    stick, _ = event(w, "down", xy=(cx, cy))
    north = path(w, stick, (cx, cy - r))
    assert len(north) >= 2 and all(abs(x - cx) < 2 for x, y in north), north
    assert all(a[1] >= b[1] for a, b in zip(north, north[1:])), north
    w.down(ord("D"))
    diagonal = path(w, stick, (cx + r / math.sqrt(2), cy - r / math.sqrt(2)))
    w.up(ord("W"))
    east = path(w, stick, (cx + r, cy))
    w.up(ord("D"))
    event(w, "up", stick, (cx + r, cy))
    results["stick_moves"] = list(map(len, (north, diagonal, east)))

    w.press(ord("E"))
    swipe, _ = event(w, "down", xy=(.2 * WIDTH, .6 * HEIGHT))
    line = path(w, swipe, (.8 * WIDTH, .3 * HEIGHT))
    assert len(line) >= 3 and all(a[0] <= b[0] and a[1] >= b[1] for a, b in zip(line, line[1:])), line
    assert all(abs(x / WIDTH + 2 * y / HEIGHT - 1.4) < .01 for x, y in line), line
    event(w, "up", swipe, (.8 * WIDTH, .3 * HEIGHT))
    results["swipe_moves"] = len(line)

    w.down(q)
    center = (.6 * WIDTH, .4 * HEIGHT)
    look, _ = event(w, "down", xy=center)
    mouse(w, 0x200, w.width // 2 + .1 * w.width, w.height // 2)
    path(w, look, (.7 * WIDTH, .4 * HEIGHT))
    mouse(w, 0x200, w.width // 2 + .15 * w.width, w.height // 2)
    event(w, "move", look, (.8 * WIDTH, .4 * HEIGHT))
    event(w, "up", look, (.8 * WIDTH, .4 * HEIGHT))
    again, _ = event(w, "down", xy=center)
    path(w, again, (.65 * WIDTH, .4 * HEIGHT))
    w.up(q)
    event(w, "up", again)
    results["look_contacts"] = 2

    # The first controller: XINPUT_GAMEPAD::wButtons, then the triggers (render_window.cpp WindowGamepad::simulate).
    def pad(buttons=0, right=0):
        w.post(w.picture, 0x8000 + 0x321, 1 << 32 | right << 24 | buttons, 0)
    pad(0x1000)
    a, _ = event(w, "down", xy=(.6 * WIDTH, .9 * HEIGHT))
    pad(0x1000, 200)
    trigger, _ = event(w, "down", xy=(.7 * WIDTH, .85 * HEIGHT))
    pad(0x1000 | 8)
    changes = {}
    for _ in range(2):
        found = w.wait(FINGER, seconds=6)
        changes[found[2]] = found[1]
    cross = changes["down"]
    assert changes["up"] == trigger and a != cross, changes
    path(w, cross, (cx + r / 2, cy))
    pad(0x1000 | 1)
    path(w, cross, (cx, cy - r / 2))
    pad(0x1000 | 8)  # Up -> Right in a single report keeps the same contact.
    path(w, cross, (cx + r / 2, cy))
    pad()
    assert {event(w, "up")[0], event(w, "up")[0]} == {a, cross}
    results["pad"] = 3
    four = set()
    for key in map(ord, "JKLI"):
        w.down(key)
        four.add(event(w, "down")[0])
    pad(0x1000)
    fifth, _ = event(w, "down")
    pad(0, 200)  # Release A and press RT with a full hand.
    event(w, "up", fifth)
    fifth, _ = event(w, "down", xy=(.7 * WIDTH, .85 * HEIGHT))
    w.post(w.picture, 0x8000 + 0x321, 0, 0)  # switched off
    event(w, "up", fifth)
    for key in map(ord, "JKLI"):
        w.up(key)
        four.remove(event(w, "up")[0])
    results["pad_swap_and_unplug"] = True

    # Fill the hand, ignore a sixth contact, then lose keyboard focus.
    keys = list(map(ord, "JKLIQ"))
    held = set()
    for key in keys:
        w.down(key)
        held.add(event(w, "down")[0])
    assert len(held) == 5
    w.press(ord("E"))
    w.post(w.frame, 8, 0, 0)  # WM_KILLFOCUS
    for _ in keys:
        held.remove(event(w, "cancel")[0])
    for key in keys:
        w.up(key)
    w.press(j)
    w.post(w.frame, 7, 0, 0)  # WM_SETFOCUS
    w.down(k)
    after, _ = event(w, "down", xy=(.9 * WIDTH, .7 * HEIGHT))
    w.post(w.frame, 0x1C, 0, 0)  # WM_ACTIVATEAPP(FALSE)
    event(w, "cancel", after)
    w.up(k)
    w.post(w.frame, 7, 0, 0)
    results["cancelled"] = 6
    assert not re.search(r"^press ", w.text(), re.M)

    w.down(j)
    j_id, _ = event(w, "down")
    w.post(w.frame, 5, 1, 0)  # WM_SIZE / SIZE_MINIMIZED
    event(w, "cancel", j_id)
    w.up(j)
    w.post(w.frame, 5, 0, 0)
    results["cancelled"] += 1
    w.click(100, 80)
    w.wait(r"^editing$")
    time.sleep(.8)
    start = len(w.text())
    w.press(ord("W"))
    w.wait(r"^typed w$")
    w.press(RETURN)
    w.wait(r"^resigned$")
    time.sleep(.25)
    assert not re.search(FINGER, w.text()[start:], re.M)
    w.press(j)
    last, _ = event(w, "down", xy=(.75 * WIDTH, .75 * HEIGHT))
    event(w, "up", last)
    results["typing"] = "w"
    return results


def verify_lifecycle(w):
    # Opening an editor must also cancel a finger that was already held.
    w.down(ord("J"))
    held, _ = event(w, "down")
    w.click(100, 80)
    w.wait(rf"^finger {re.escape(held)} cancel ")
    assert re.search(r"^editing$", w.text(), re.M)
    w.up(ord("J"))
    time.sleep(.5)
    w.press(RETURN)
    w.wait(r"^resigned$")
    time.sleep(.25)
    w.down(ord("Q"))
    look, _ = event(w, "down")
    w.post(w.frame, 0x10, 0, 0)  # WM_CLOSE starts the scene's transition to the background
    event(w, "cancel", look)
    assert w.process.wait(timeout=15) == 0
    return "editor and close cancelled held contacts"


def until(predicate, reason):
    deadline = time.monotonic() + 6
    while time.monotonic() < deadline:
        if predicate():
            return
        time.sleep(.025)
    raise AssertionError(reason)


def shot(w, bitmap, output):
    """Composite the actual premultiplied layer on neutral gray. No desktop capture."""
    bitmap.unlink(missing_ok=True)
    w.post(w.picture, 0x8000 + 0x331, 0, 0)
    until(lambda: bitmap.exists() and bitmap.stat().st_size == w.width * w.height * 4, "no overlay bitmap")
    data = bitmap.read_bytes()
    assert max(data[3::4]) >= 100
    popup = []
    callback = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)

    @callback
    def visit(hwnd, _):
        name = ctypes.create_unicode_buffer(96)
        w.user.GetClassNameW(wintypes.HWND(hwnd), name, 96)
        if name.value == "IPAWorkbench.KeyOverlay" and w.user.GetWindow(hwnd, 4) == w.frame:
            popup.append(hwnd)
        return True

    w.user.EnumWindows(visit, 0)
    assert len(popup) == 1 and not w.user.IsWindowVisible(wintypes.HWND(popup[0])), popup
    if output:
        def chunk(tag, b):
            return struct.pack(">I", len(b)) + tag + b + struct.pack(">I", zlib.crc32(tag + b))
        rows = bytearray()
        for y in range(w.height):
            rows.append(0)
            for i in range(y * w.width * 4, (y + 1) * w.width * 4, 4):
                b, g, r, a = data[i:i + 4]
                gray = (255 - a) * 124 // 255
                rows.extend((r + gray, g + gray, b + gray))
        header = struct.pack(">2I5B", w.width, w.height, 8, 2, 0, 0, 0)
        output.parent.mkdir(exist_ok=True, parents=True)
        output.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) + chunk(b"IDAT", zlib.compress(rows)) +
                           chunk(b"IEND", b""))
    return data[3::4]


def toolbar(w, index, gain=False):
    dpi = w.user.GetDpiForWindow(wintypes.HWND(w.frame)) / 96
    scale = min(w.width / 350, w.height / 190, max(dpi, min(min(w.width, w.height) / 480, dpi * 1.35)))
    cell = min(62, (w.width / scale - 26) / 8)
    # The controls change sides when a gesture is in their way.
    top = shot(w, w.bitmap, None)[round(20 * scale) * w.width + w.width // 2] > 240
    x, y = w.width / 2 + (index - 3.5) * cell * scale, 35 * scale if top else w.height - (75 if gain else 35) * scale
    mouse(w, 0x201, x, y, 1)
    mouse(w, 0x202, x, y)


def verify_editor(w, folder, bitmap, shots):
    path = folder / "map-我的方案.json"
    record = folder / "selection.json"
    w.press(F2)
    w.press(ord("Y"))
    w.click(117, 312)
    # A composing IME can replace 'B' by VK_PROCESSKEY. Only the scan survives.
    w.post(w.frame, 0x100, 0xe5, 0x300001)
    w.post(w.frame, 0x101, 0xe5, 0xc0300001)
    w.drag(117, 312, 210, steps=3)
    w.drag(210, 312, 300, steps=3)
    w.press(ord("Z"), CTRL)
    toolbar(w, 1)
    toolbar(w, 3)
    alpha = shot(w, bitmap, shots / "editor-portrait.png" if shots else None)
    assert alpha.count(90) > len(alpha) // 2
    w.press(F2)
    until(record.exists, "no new selection")
    assert json.loads(record.read_bytes()) == {"name": "我的方案", "hints": True}
    saved = json.loads(path.read_bytes())
    assert saved[0] == {"type": "tap", "at": [round(210 / WIDTH, 4), round(312 / HEIGHT, 4)], "key": "B"}, saved
    assert saved[1]["keys"] == list("WASD") and saved[2]["toggle"] and saved[2]["key"] == "MouseRight", saved
    w.press(ord("B"))
    finger, _ = event(w, "down", xy=(210, 312))
    event(w, "up", finger)
    assert not re.search(r"^press ", w.text(), re.M)
    original = path.read_bytes(), record.read_bytes()
    w.press(F2)
    w.click(170, 230)
    w.press(ESC)  # discard the new, unbound circle
    w.click(90, 400)
    w.press(ord("N"))
    w.press(ESC)  # discard the entire edit
    w.press(ord("B"))
    event(w, "down", xy=(210, 312))
    event(w, "up")
    assert original == (path.read_bytes(), record.read_bytes())
    # Exercise the frame's non-client keyboard button (HTHELP). It posts F2.
    for msg in (0xa1, 0xa2):
        w.post(w.frame, msg, 21, 0)
    until(lambda: w.user.GetPropW(wintypes.HWND(w.picture), "IPAWorkbench.KeyEditing"), "keyboard button")
    w.click(100, 420)
    for buttons in (0x1000, 0):
        w.post(w.picture, 0x8000 + 0x321, (1 << 32) | buttons, 0)
    path.chmod(0o444)
    try:
        w.press(F2)
        assert shot(w, bitmap, None).count(90) > len(alpha) // 2
        assert path.read_bytes() == original[0]
    finally:
        path.chmod(0o666)
    toolbar(w, 7)
    until(lambda: len(json.loads(path.read_bytes())) == 4, "retry after read-only")
    assert json.loads(path.read_bytes())[-1]["key"] == "PadA"
    for buttons in (0x1000, 0):
        w.post(w.picture, 0x8000 + 0x321, (1 << 32) | buttons, 0)
    event(w, "down", xy=(100, 420))
    event(w, "up")
    w.press(F2)
    toolbar(w, 6)
    toolbar(w, 7)
    until(lambda: json.loads(record.read_bytes())["name"] == "", "clear scheme")
    w.press(ord("B"))
    w.wait(r"^press 5 up$")
    # The scheme that was switched off stays as it was; a new one gets a name of its own.
    kept = path.read_bytes()
    w.press(F2)
    w.click(130, 400)
    w.press(ord("G"))
    w.press(F2)
    until(lambda: json.loads(record.read_bytes())["name"] == "我的方案 2", "second scheme")
    assert path.read_bytes() == kept
    assert [b["key"] for b in json.loads((folder / "map-我的方案 2.json").read_bytes())] == ["G"]
    return "new, move, undo, IME, defaults, cancel, retry, controller, clear, second scheme OK"


def verify_extra(w, folder, bitmap, shots):
    record = folder / "selection.json"
    w.press(F1)
    until(lambda: json.loads(record.read_bytes()).get("hints") is False, "F1 off")
    w.press(F1)
    until(lambda: json.loads(record.read_bytes()).get("hints") is True, "F1 on")
    assert json.loads(record.read_bytes()) == {"name": "test", "hints": True, "other": {"keep": 12}}
    alpha = shot(w, bitmap, shots / "hints-landscape.png" if shots else None)
    assert alpha.count(0) > len(alpha) * .7 and max(alpha) < 255
    for key, x, y in [(0x67, .53, .78), (0xba, .61, .78), (0x22, .93, .50)]:
        w.press(key)
        event(w, "down", xy=(WIDTH * x, HEIGHT * y))
        event(w, "up")
    for msg in (0x104, 0x105):
        w.post(w.frame, msg, 0x12, 0x20000001 if msg == 0x104 else 0xc0000001)
    event(w, "down", xy=(.12 * WIDTH, .46 * HEIGHT))
    event(w, "up")
    for msg, high, x in [(0x207, 0, .14), (0x20b, 1, .23), (0x20b, 2, .32)]:
        w.post(w.frame, msg, high << 16, 0)
        w.post(w.picture, msg + 1, high << 16, 0)
        event(w, "down", xy=(WIDTH * x, HEIGHT * .28))
        event(w, "up")
    w.wheel(250, 320, .5)
    w.wheel(250, 320, 1.5)
    for _ in range(2):
        event(w, "down", xy=(WIDTH * .91, HEIGHT * .35))
        event(w, "up")
    w.wheel(250, 320, -1)
    scroll, _ = event(w, "down", xy=(250, 320))
    w.wait(rf"^finger {re.escape(scroll)} up ")

    def right():
        mouse(w, 0x204, 100, 250, 2)
        mouse(w, 0x204, 100, 250, 2)
        w.post(w.frame, 0x205, 0, 0)

    def move(x, y):
        mouse(w, 0x200, w.width // 2 + x * w.width, w.height // 2 + y * w.height)

    mouse(w, 0x201, 150, 320, 1)
    finger, _ = event(w, "down", xy=(150, 320))
    right()
    look, _ = event(w, "down", xy=(.68 * WIDTH, .41 * HEIGHT))
    mouse(w, 0x202, 200, 400)
    event(w, "up", finger, (150, 320))
    w.down(ord("R"))
    drag, _ = event(w, "down", xy=(.78 * WIDTH, .78 * HEIGHT))
    w.press(0x7b)  # a second drag is ignored
    move(.2, -.05)
    event(w, "move", drag, (WIDTH, .68 * HEIGHT))
    w.up(ord("R"))
    event(w, "up", drag)
    move(.05, 0)
    event(w, "move", look, (.73 * WIDTH, .41 * HEIGHT))
    mouse(w, 0x201, 100, 300, 1)
    left, _ = event(w, "down", xy=(.88 * WIDTH, .84 * HEIGHT))
    right()
    event(w, "up", look)
    mouse(w, 0x202, 200, 300)
    event(w, "up", left)
    right()
    look, _ = event(w, "down")
    w.press(F2)
    event(w, "cancel", look)
    w.click(round(.68 * WIDTH), round(.41 * HEIGHT))
    w.press(ord("Q"))
    shot(w, bitmap, shots / "editor-landscape.png" if shots else None)
    w.press(F2)
    path = folder / "map-test.json"
    until(lambda: json.loads(path.read_bytes())[0]["key"] == "Q", "save to named scheme")
    w.down(ord("Q"))
    w.down(ord("Q"), again=True)
    w.up(ord("Q"))
    look, _ = event(w, "down")
    w.post(w.frame, 8, 0, 0)
    event(w, "cancel", look)
    assert not re.search(r"^press ", w.text(), re.M)
    w.post(w.frame, 7, 0, 0)
    # A physical left finger, already down, keeps its original position
    # when the view lock comes on. Lifting it opens the text field.
    mouse(w, 0x201, 110, 80, 1)
    w.press(ord("Q"))
    mouse(w, 0x202, 110, 80)
    field, _ = event(w, "down")
    look, _ = event(w, "down")
    event(w, "up", field)
    w.wait(rf"^finger {re.escape(look)} cancel ")
    assert re.search(r"^editing$", w.text(), re.M)
    return "hints, names, wheel, mouse capture, toggle, drag handoff and cancellation OK"


def verify_handles(w, folder, bitmap, shots):
    def drag(a, b):
        mouse(w, 0x201, *a, 1)
        mouse(w, 0x200, *b, 1)
        mouse(w, 0x202, *b)

    w.press(F2)
    w.click(90, 155)
    w.press(32)
    w.click(145, 220)
    w.press(32)  # move the existing key
    w.press(ord("Z"), CTRL)
    toolbar(w, 2)
    w.press(0x72)
    drag((.4 * WIDTH, .58 * HEIGHT), (90, 390))
    drag((.6 * WIDTH, .36 * HEIGHT), (90, 230))
    toolbar(w, 1)
    w.wheel(85, 625, 1)
    toolbar(w, 3)
    toolbar(w, 4, gain=True)
    w.press(ord("R"))
    mouse(w, 0x201, WIDTH / 2, HEIGHT / 2, 1)
    mouse(w, 0x200, 290, 605, 1)
    alpha = shot(w, bitmap, None)  # nothing covers the picture while a gesture is being dragged
    assert max(alpha[13 * w.width + w.width // 2], alpha[(w.height - 13) * w.width + w.width // 2]) == 90
    mouse(w, 0x202, 290, 605)
    w.press(0x2e)
    w.press(ord("Z"), CTRL)
    alpha = shot(w, bitmap, shots / "editor-portrait.png" if shots else None)
    assert alpha[13 * w.width + w.width // 2] > 240 and alpha[(w.height - 13) * w.width + w.width // 2] == 90
    w.press(F2)
    path = folder / "map-我的方案.json"
    until(path.exists, "handle edits were not saved")
    tap, swipe, stick, look, skill = json.loads(path.read_bytes())
    assert tap["key"] == "Space" and tap["at"][0] == round(90 / WIDTH, 4), tap
    assert swipe["from"] == [round(90 / WIDTH, 4), round(390 / HEIGHT, 4)], swipe
    assert swipe["to"] == [round(90 / WIDTH, 4), round(230 / HEIGHT, 4)], swipe
    assert stick["radius"] == .1595 and look["toggle"]
    assert skill["type"] == "drag" and skill["at"] == [round(290 / WIDTH, 4), round(605 / HEIGHT, 4)]
    w.down(ord("R"))
    contact, _ = event(w, "down", xy=(290, 605))
    w.post(w.frame, 0x104, 0x73, 0x203e0001)  # Alt+F4
    event(w, "cancel", contact)
    assert w.process.wait(timeout=15) == 0
    return "conflict undo, swipe handles, stick resize, drag, delete undo and Alt+F4 OK"


def verify_layout(w, folder, bitmap, shots):
    # In landscape the lower strip is crowded. The controls must move to
    # the upper edge and stay clickable there, including the second row.
    shot(w, bitmap, shots / "hints-landscape.png" if shots else None)
    w.press(F2)
    w.click(round(.68 * WIDTH), round(.41 * HEIGHT))
    w.press(ord("Q"))
    alpha = shot(w, bitmap, shots / "editor-landscape.png" if shots else None)
    assert alpha[round(w.height * .06) * w.width + w.width // 2] > 230
    assert alpha[round(w.height * .95) * w.width + w.width // 2] == 90
    dpi = w.user.GetDpiForWindow(wintypes.HWND(w.frame)) / 96
    ui = min(min(w.width, w.height) / 480, 1.35 * dpi)
    for offset in (23, 101):  # gain +, switch to hold
        w.click(WIDTH / 2 + ui * offset, ui * 76)
    w.wheel(700, 340, 1)
    w.press(F2)
    path = folder / "map-test.json"
    until(lambda: json.loads(path.read_bytes())[0]["key"] == "Q", "layout edit")
    look = json.loads(path.read_bytes())[0]
    assert look["toggle"] is False and look["sensitivity"] == 1.1 and look["min"][0] < .48, look
    w.down(ord("Q"))
    contact, _ = event(w, "down")
    w.up(ord("Q"))
    event(w, "up", contact)
    return "automatic top toolbar, gain, mode, resize and hot reload OK"


def verify_schema(args):
    names = ("MouseLeft MouseRight MouseMiddle MouseX1 MouseX2 WheelUp WheelDown Alt Insert Delete Home End "
             "PageUp PageDown Minus Equal BracketLeft BracketRight Backslash Semicolon Quote Comma Period Slash "
             "Backquote NumAdd NumSubtract NumMultiply NumDivide NumDecimal").split()
    names.extend(f"F{i}" for i in range(3, 13))
    names.extend(f"Num{i}" for i in range(10))
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        path = root / "keys.json"

        def check(items, failure=None):
            path.write_text(json.dumps(items))
            command = [args.runner, args.app, "--hidden-window", "--mute-audio", "--fast-faults",
                       "--device-state", root / "device", "--host-cache", args.host_cache,
                       "--load-only", "--key-map", path]
            result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=20,
                                    creationflags=subprocess.CREATE_NO_WINDOW | subprocess.IDLE_PRIORITY_CLASS)
            if failure:
                assert result.returncode and failure.encode() in result.stdout, result.stdout[-500:]
            else:
                assert result.returncode == 0, result.stdout[-500:]

        check([{"type": "tap", "key": key, "at": [.2, .3]} for key in names])
        for reserved in ("F1", "F2"):
            check([{"type": "tap", "key": reserved, "at": [.2, .3]}], "reserved")
        check([dict(EXTRA[1], key="WheelDown")], "wheel requires tap")
        check([dict(EXTRA[1], sensitivity=21)], "number out of range")
        check([dict(EXTRA[0], toggle="no")], "--key-map: binding 1")
        return {"new_names": len(names), "rejected": 5}


def verify(args, mapped):
    log = args.log if mapped else args.log.with_suffix(".default.log")
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp, log.open("wb") as output:
        settings = Path(tmp) / "display.json"
        settings.write_text(json.dumps({"profile": "ipad", "orientation": "landscape", "refresh_hz": 240} if args.ipad else
                                       {"profile": "iphone13", "orientation": "portrait", "refresh_hz": 60}))
        options = []
        if args.static_trust_cache:
            options.extend(["--static-trust-cache", args.static_trust_cache])
        if args.cryptex_trust_cache:
            options.extend(["--cryptex-trust-cache", args.cryptex_trust_cache])
        folder = Path(tmp) / "maps"
        bitmap = Path(tmp) / "overlay.bgra"
        env = os.environ.copy()
        if args.case in ("extra", "editor", "layout", "handles"):
            options.extend(["--key-map-folder", folder])
            env["IPA_TEST_KEY_BITMAP"] = str(bitmap)
            if args.case in ("extra", "layout"):
                folder.mkdir()
                (folder / "selection.json").write_text(json.dumps({"name": "test", "other": {"keep": 12}}))
                path = folder / "map-test.json"
                path.write_text(json.dumps(EXTRA))
                options.extend(["--key-map", path])
        elif mapped:
            path = args.key_map or Path(tmp) / "keys.json"
            if not args.key_map:
                path.write_text(json.dumps(MAP))
            options.extend(["--key-map", path])
        process = subprocess.Popen([str(v) for v in (
            args.runner, args.scene, "--client-app", args.app, "--dyld-cache", args.cache, "--dyld-start",
            "--launchd-service", "com.apple.frontboard.systemappservices", "--shim", args.shim,
            "--hidden-window", "--mute-audio", "--fast-faults", "--host-cache", args.host_cache,
            "--device-state", Path(tmp) / "device", "--display-settings", settings,
            "--exec-timeout-ms", 90000, *options, "--", "dev.ipaworkbench.native.nativekeymap")],
            stdout=output, stderr=subprocess.STDOUT, env=env,
            creationflags=subprocess.CREATE_NO_WINDOW | subprocess.IDLE_PRIORITY_CLASS)
        try:
            w = Window(process, log, time.monotonic() + 90, points=(WIDTH, HEIGHT))
            w.bitmap = bitmap
            w.wait(r"^key map ready")
            if args.case == "handles":
                return verify_handles(w, folder, bitmap, args.shots)
            if args.case == "layout":
                return verify_layout(w, folder, bitmap, args.shots)
            if args.case == "editor":
                return verify_editor(w, folder, bitmap, args.shots)
            if args.case == "extra":
                return verify_extra(w, folder, bitmap, args.shots)
            if args.case == "lifecycle":
                return verify_lifecycle(w)
            if mapped:
                return verify_map(w)
            verify_default(w)
            return "default keyboard and click OK"
        finally:
            process.kill()
            process.wait(timeout=10)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for option in ("runner", "scene", "cache", "shim", "log", "host-cache"):
        parser.add_argument("--" + option, type=Path, required=True)
    parser.add_argument("--app", type=Path)
    parser.add_argument("--key-map", type=Path, help="Read the Studio export of the MAP fixture directly")
    parser.add_argument("--static-trust-cache", type=Path)
    parser.add_argument("--cryptex-trust-cache", type=Path)
    parser.add_argument("--shots", type=Path)
    parser.add_argument("--case", choices=["default", "map", "lifecycle", "both", "editor", "extra", "layout", "handles", "schema"], default="both")
    parser.add_argument("--ipad", action="store_true", help="in landscape at 240 Hz, in place of an iPhone in portrait")
    args = parser.parse_args()
    if args.case == "layout":
        args.ipad = True
    elif args.ipad and args.case in ("editor", "handles"):
        parser.error("editor and handles use portrait coordinates; use layout for landscape")
    if args.ipad:
        WIDTH, HEIGHT = 1194, 834
    args.app = args.app or build()
    if args.case == "schema":
        print(json.dumps(verify_schema(args)))
        sys.exit(0)
    for name in (("default", "map") if args.case == "both" else (args.case,)):
        print(json.dumps(verify(args, name != "default")))
