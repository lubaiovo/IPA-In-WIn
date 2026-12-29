"""An App turns its scene to landscape and back, as a video player does. The window of the runner takes its shape, the
picture is upright, and a click lands where the App draws its button."""
import argparse
import json
import plistlib
import re
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / "scripts"), str(ROOT / "tests")]
from build_native_dyld_sample import build_system_sample
from verify_window_keyboard import Window

APP = "dev.ipaworkbench.native.turnscene"
STATE = re.compile(r"TURN (?!will|refused)(.+?) orientation=(\d) screen=(\d+)x(\d+) window=(\d+)x(\d+) view=(\d+)x(\d+) "
                   r"safe=([\d.]+),([\d.]+),([\d.]+),([\d.]+) first=([\d.]+),([\d.]+)")


def client_size(window, handle):
    import ctypes
    from ctypes import wintypes
    area = wintypes.RECT()
    window.user.GetClientRect(wintypes.HWND(handle), ctypes.byref(area))
    return area.right, area.bottom


def white(picture, x, y, width):
    """Whether the buttons, 200 by 44 points and 60 apart, are white where the App has put them, and not beside them."""
    scale = picture.width() / width
    at = lambda u, v: picture.pixelColor(round(u * scale), round(v * scale)).lightness()
    return all(at(x - 95, y + 60 * i) > 240 and at(x + 95, y + 60 * i) > 240 and at(x, y + 60 * i + 30) < 200 for i in range(4))


def verify(runner, shim, scene, cache, out, profile="iphone13", timeout=120):
    from PySide6.QtGui import QImage
    out = Path(out)
    out.mkdir(parents=True, exist_ok=True)
    size = {"iphone13": (390, 844), "ipad": (834, 1194)}[profile]
    (out / "display.json").write_text(json.dumps({"profile": profile, "orientation": "portrait"}))
    failures, rows = [], []
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as work:
        app = build_system_sample("TurnScene", "turn_scene.m", "-framework", "UIKit", "-framework", "CoreGraphics",
                                  "-fobjc-arc", output_dir=Path(work))
        info = plistlib.loads((app / "Info.plist").read_bytes())
        info["UILaunchScreen"] = {}
        info["UISupportedInterfaceOrientations"] = ["UIInterfaceOrientation" + name for name in
                                                    ("Portrait", "LandscapeLeft", "LandscapeRight")]
        (app / "Info.plist").write_bytes(plistlib.dumps(info))
        log = out / "run.log"
        with log.open("wb") as stream:
            process = subprocess.Popen(
                [str(a) for a in (runner, scene, "--client-app", app, "--dyld-cache", cache, "--dyld-start",
                                  "--launchd-service", "com.apple.frontboard.systemappservices", "--shim", shim,
                                  "--hidden-window", "--mute-audio", "--device-state", Path(work) / "state",
                                  "--display-settings", out / "display.json", "--exec-timeout-ms", timeout * 1000,
                                  "--capture-frame", out / "frame.bmp", "--capture-frame-count", 100000,
                                  "--capture-frame-interval-ms", 50, "--", APP)],
                stdout=stream, stderr=subprocess.STDOUT, creationflags=0x08000000)
        try:
            deadline = time.monotonic() + timeout
            window = Window(process, log, deadline)

            def check(step, turned):
                found = window.wait(STATE.pattern, 60)
                what, orientation, *numbers = found.groups()
                screen, app_window, view = [tuple(map(int, numbers[i:i + 2])) for i in (0, 2, 4)]
                x, y = map(float, numbers[10:])
                expected = size[::-1] if turned else size
                time.sleep(1.5)
                area = client_size(window, window.picture)
                rows.append({"step": step, "said": what, "orientation": int(orientation), "screen": screen, "view": view,
                             "safe": numbers[6:10], "picture": area})
                if (screen, app_window, view) != (expected,) * 3 or (int(orientation) > 2) != turned:
                    failures.append(f"{step}: {found.group(0)}")
                if abs(area[0] / area[1] - expected[0] / expected[1]) > 0.01:
                    failures.append(f"{step}: the picture in the window is {area[0]}x{area[1]}")
                newest = sorted(out.glob("frame*.bmp"), key=lambda f: int(f.stem.partition("-")[2] or 1))
                for file in reversed(newest):
                    picture = QImage(str(file))
                    if not picture.isNull():
                        break
                if (picture.width() > picture.height()) != turned or not white(picture, x, y, expected[0]):
                    failures.append(f"{step}: the buttons are not in the picture, {picture.width()}x{picture.height()}")
                picture.save(str(out / f"{len(rows)}-{step.replace(' ', '-')}.png"))
                for file in newest[:-2]:
                    file.unlink(missing_ok=True)
                return x, y, expected, area

            def press(button, place):
                x, y, points, area = place
                at = round((y + 60 * button) * area[1] / points[1]) << 16 | round(x * area[0] / points[0])
                for message, held in ((0x201, 1), (0x202, 0)):
                    window.post(window.picture, message, held, at)
                    time.sleep(0.05)

            place = check("start", False)
            for button, name, turned in ((0, "supported: landscape", True), (1, "supported: portrait", False),
                                         (2, "request: landscape", True), (3, "request: portrait", False)):
                press(button, place)
                window.wait(rf"TURN {name} orientation", 10)
                place = check(name.replace(":", ""), turned)
            if "TURN refused" in window.text():
                failures.append(re.search("TURN refused.*", window.text()).group(0))
        except RuntimeError as error:
            failures.append(str(error))
        finally:
            process.kill()
            process.wait()
    for file in out.glob("frame*.bmp"):
        file.unlink(missing_ok=True)
    (out / "result.json").write_text(json.dumps({"passed": not failures, "steps": rows, "failures": failures},
                                                ensure_ascii=False, indent=1), "utf8")
    return failures, rows


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--shim", type=Path, required=True)
    parser.add_argument("--scene", type=Path, required=True)
    parser.add_argument("--cache", type=Path, default=ROOT / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e")
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--profile", default="iphone13")
    args = parser.parse_args()
    failed, steps = verify(args.runner.resolve(), args.shim.resolve(), args.scene.resolve(), args.cache, args.out, args.profile)
    for row in steps:
        print(row)
    print("\n".join(failed) or "passed")
    sys.exit(bool(failed))
