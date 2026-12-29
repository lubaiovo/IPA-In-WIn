"""Drive a hidden UIKit window. No global key state or desktop touch injection."""
import argparse
import ctypes
from ctypes import wintypes
import json
import math
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / "scripts"), str(ROOT / "tests")]
from verify_window_keyboard import HEIGHT, WIDTH, Window  # noqa: E402


def build():
    from build_native_dyld_sample import build_system_sample
    return build_system_sample("NativePinchZoom", "pinch_zoom.m", "-fobjc-arc",
                               "-framework", "Foundation", "-framework", "UIKit", "-framework", "CoreGraphics")


def location(w, x, y):
    p = wintypes.POINT(round(x * w.width / WIDTH), round(y * w.height / HEIGHT))
    if not w.user.ClientToScreen(wintypes.HWND(w.picture), ctypes.byref(p)):
        raise ctypes.WinError(ctypes.get_last_error())
    return ctypes.c_int32((p.y & 65535) << 16 | (p.x & 65535)).value


def wheel(w, center, deltas):
    for delta in deltas:
        # MK_CONTROL in the message, also used by precision touchpads.
        w.post(w.frame, 0x20A, (delta & 65535) << 16 | 8, location(w, *center))
        time.sleep(.045)


def touch(w):
    # Two unrelated ids. Add the second after the first down has been
    # sampled, rotate while spreading, then leave just the second moving.
    def send(msg, ident, sign, step):
        angle, radius = .015 * step, 65 + 2 * step
        x, y = 195 + sign * radius * math.cos(angle), 420 + sign * radius * math.sin(angle)
        flags = {0x246: 7, 0x245: 6, 0x247: 0}[msg]  # NEW, INRANGE, INCONTACT
        # PostMessage rejects WM_POINTER* (1002). The hidden picture
        # unwraps WM_APP + WM_POINTER* before dispatching touch input.
        w.post(w.picture, 0x8000 + msg, ident | flags << 16, location(w, x, y))

    send(0x246, 107, -1, 0)
    time.sleep(.05)
    send(0x246, 82, 1, 0)
    for i in range(1, 37):
        time.sleep(.015)
        send(0x245, 107, -1, i)
        send(0x245, 82, 1, i)
    send(0x247, 107, -1, 36)
    time.sleep(.06)
    send(0x245, 82, 1, 39)
    time.sleep(.04)
    send(0x247, 82, 1, 39)


def check(w, drive, direction, center=None):
    start = len(w.text())
    w.seen = start
    drive()
    w.wait(r"^hand 0 .*")
    time.sleep(.35)
    log = w.text()[start:]
    hands = re.findall(r"^hand (\d+) \+(\d+) -(\d+) cancel=(\d+) at ([\d.-]+) ([\d.-]+)", log, re.M)
    active = [int(row[0]) for row in hands]
    assert max(active) == 2 and active[-1] == 0, hands
    assert [sum(int(row[i]) for row in hands) for i in (1, 2, 3)] == [2, 2, 0], hands
    assert "unexpected " not in log, log
    if center:
        assert all(abs(float(x) - center[0]) < 2 and abs(float(y) - center[1]) < 2
                   for n, _, _, _, x, y in hands if n == "2"), hands
        assert "rotate " not in log
    else:
        assert 1 in active[active.index(2):], active
        angles = [float(v) for v in re.findall(r"^rotate \d 2 ([\d.-]+)", log, re.M)]
        assert angles and max(map(abs, angles)) > .2, angles
    states = re.findall(r"^pinch (\d) (\d+) ([\d.]+)", log, re.M)
    assert states and states[0][:2] == ("1", "2") and states[-1][0] == "3", states
    scales = [float(v) for _, count, v in states if count == "2"]
    zoom = [float(v) for v in re.findall(r"^zoom ([\d.]+)", log, re.M)]
    for values in scales, zoom:
        assert len(values) >= 3 and direction * (values[-1] / values[0] - 1) > .06, values
        assert all(direction * (b - a) >= -.0001 for a, b in zip(values, values[1:])), values
    return {"steps": len(scales), "scale": scales[-1], "zoom": zoom[-1], "remaining": active[-1]}


def verify(runner, scene, app, cache, shim, log, host_cache, *, static_trust_cache=None, cryptex_trust_cache=None):
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp, Path(log).open("wb") as output:
        settings = Path(tmp) / "display.json"
        settings.write_text(json.dumps({"profile": "iphone13", "orientation": "portrait", "refresh_hz": 60}))
        options = []
        if static_trust_cache:
            options.extend(["--static-trust-cache", static_trust_cache])
        if cryptex_trust_cache:
            options.extend(["--cryptex-trust-cache", cryptex_trust_cache])
        process = subprocess.Popen([str(v) for v in (
            runner, scene, "--client-app", app, "--dyld-cache", cache, "--dyld-start", "--launchd-service",
            "com.apple.frontboard.systemappservices", "--shim", shim, "--hidden-window", "--mute-audio", "--fast-faults",
            "--host-cache", host_cache, "--device-state", Path(tmp) / "device", "--display-settings", settings,
            "--exec-timeout-ms", 90000, *options, "--", "dev.ipaworkbench.native.nativepinchzoom")],
            stdout=output, stderr=subprocess.STDOUT, creationflags=subprocess.CREATE_NO_WINDOW)
        try:
            w = Window(process, log, time.monotonic() + 90)
            w.wait(r"^zoom ready")
            result = {}
            for name, center, deltas in [("open", (195, 420), [120, 120, 120]),
                                         ("close", (34, 400), [-30] * 8),
                                         ("notch", (220, 410), [120])]:
                result[name] = check(w, lambda: wheel(w, center, deltas), 1 if deltas[0] > 0 else -1, center)
            result["screen"] = check(w, lambda: touch(w), 1)
            assert "unexpected " not in w.text()
            return result
        finally:
            process.kill()
            process.wait(timeout=10)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for option in ("runner", "scene", "cache", "shim", "log", "host-cache"):
        parser.add_argument("--" + option, type=Path, required=True)
    parser.add_argument("--app", type=Path)
    parser.add_argument("--static-trust-cache", type=Path)
    parser.add_argument("--cryptex-trust-cache", type=Path)
    args = parser.parse_args()
    print(json.dumps(verify(args.runner, args.scene, args.app or build(), args.cache, args.shim, args.log, args.host_cache,
                            static_trust_cache=args.static_trust_cache, cryptex_trust_cache=args.cryptex_trust_cache)))
