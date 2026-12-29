"""Exercise keyboard contacts through UIKit, without desktop mouse injection."""
import argparse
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
        if mapped:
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
            stdout=output, stderr=subprocess.STDOUT, creationflags=subprocess.CREATE_NO_WINDOW)
        try:
            w = Window(process, log, time.monotonic() + 90, points=(WIDTH, HEIGHT))
            w.wait(r"^key map ready")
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
    parser.add_argument("--case", choices=["default", "map", "lifecycle", "both"], default="both")
    parser.add_argument("--ipad", action="store_true", help="in landscape at 240 Hz, in place of an iPhone in portrait")
    args = parser.parse_args()
    if args.ipad:
        WIDTH, HEIGHT = 1194, 834
    args.app = args.app or build()
    for name in (("default", "map") if args.case == "both" else (args.case,)):
        print(json.dumps(verify(args, name != "default")))
