"""Send messages only to the hidden NativePinchZoom window."""
import argparse
import json
from pathlib import Path
import re
import subprocess
import time

from verify_pinch_zoom import location, wheel
from verify_window_keyboard import Window


def finger(w, msg, ident, x=150):
    flags = {0x246: 7, 0x245: 6, 0x247: 0, 0x24C: 0}[msg]
    w.post(w.picture, 0x8000 + msg, ident | flags << 16, location(w, x, 400))


def mouse(w, msg, x=.5):
    point = (w.height // 2 << 16) | (round(w.width * x) & 65535)
    w.post(w.picture, msg, int(msg != 0x202), point)


def lifecycle(w):
    # Moving focus between the two HWNDs should leave the same hand alive.
    finger(w, 0x246, 31)
    w.wait(r"^hand 1 \+1")
    w.post(w.frame, 8, w.picture, 0)
    finger(w, 0x246, 32, 250)
    w.wait(r"^hand 2 \+1")
    w.post(w.picture, 8, 0, 0)  # WM_KILLFOCUS, no subsequent up
    w.wait(r"^hand 0 \+0 -0 cancel=2", 3)
    finger(w, 0x247, 31)
    finger(w, 0x247, 32)
    for message in (8, 0x1C):  # focus and activation loss independently
        mouse(w, 0x201)
        w.wait(r"^hand 1 \+1")
        w.post(w.frame, message, 0, 0)
        w.wait(r"^hand 0 \+0 -0 cancel=1", 3)
        mouse(w, 0x202)
    mouse(w, 0x201)
    w.wait(r"^hand 1 \+1")
    mouse(w, 0x200, -.1)
    time.sleep(.08)
    mouse(w, 0x202, -.1)
    w.wait(r"^hand 0 \+0 -1 cancel=0")
    finger(w, 0x246, 33)
    w.wait(r"^hand 1 \+1")
    w.post(w.frame, 5, 1, 0)  # WM_SIZE, SIZE_MINIMIZED
    w.wait(r"^hand 0 \+0 -0 cancel=1")
    w.post(w.frame, 5, 0, 0)
    time.sleep(.2)
    wheel(w, (195, 390), [120])
    w.wait(r"^hand 2 \+2")
    w.wheel(195, 390, -1)
    w.wait(r"^hand 0 \+0 -0 cancel=2")
    w.wait(r"^hand 1 \+1")
    w.wait(r"^hand 0 \+0 -1 cancel=0")
    time.sleep(.15)
    rows = re.findall(r"^hand (\d+) \+(\d+) -(\d+) cancel=(\d+)", w.text(), re.M)
    totals = [sum(int(row[i]) for row in rows) for i in (1, 2, 3)]
    assert totals == [9, 2, 7], rows
    print("down/up/cancel", totals)


def run(check, bundle="nativepinchzoom", ready=r"^zoom ready"):
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("runner", "scene", "app", "cache", "shim", "out", "host-cache"):
        parser.add_argument("--" + name, type=Path, required=True)
    args = parser.parse_args()
    args.out.mkdir(parents=True)
    settings, log = args.out / "display.json", args.out / "run.log"
    settings.write_text(json.dumps(dict(profile="iphone13", orientation="portrait", refresh_hz=60)))
    with log.open("wb") as output:
        process = subprocess.Popen([str(v) for v in (
            args.runner, args.scene, "--client-app", args.app, "--dyld-cache", args.cache, "--dyld-start",
            "--launchd-service", "com.apple.frontboard.systemappservices", "--shim", args.shim,
            "--hidden-window", "--mute-audio", "--fast-faults", "--host-cache", args.host_cache,
            "--device-state", args.out / "device", "--display-settings", settings,
            "--exec-timeout-ms", 90000, "--", f"dev.ipaworkbench.native.{bundle}")],
            stdout=output, stderr=subprocess.STDOUT, creationflags=subprocess.CREATE_NO_WINDOW)
        try:
            w = Window(process, log, time.monotonic() + 90)
            w.wait(ready)
            check(w)
        finally:
            process.kill()
            process.wait(timeout=10)


if __name__ == "__main__":
    run(lifecycle)
