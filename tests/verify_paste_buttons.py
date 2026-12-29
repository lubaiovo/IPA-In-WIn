"""The paste button of the system and the keyboard on the screen, upright and usable on an iPhone and an iPad, held either way."""
import json
import os
import plistlib
import re
import struct
import subprocess
import sys
import tempfile
import time
from pathlib import Path

from verify_window_keyboard import Window

IDENTIFIER = "dev.ipaworkbench.native.nativepastebuttons"
SCREENS = {"iphone13": (390, 844), "ipad": (834, 1194)}
# name, device, orientation, the one side the App allows, more arguments
CASES = [("iphone", "iphone13", "portrait", None, ()),
         ("iphone-sideways", "iphone13", "landscape", "LandscapeRight", ()),
         ("iphone-other-side", "iphone13", "landscape", "LandscapeLeft", ()),
         ("iphone-sideways-over-metal", "iphone13", "landscape", None, ("--diag-env", "PASTE_METAL=1")),
         ("iphone-sideways-without-gpu", "iphone13", "landscape", None, ("--diag-env", "IPA_GPU_WINDOWS=0")),
         ("ipad", "ipad", "portrait", None, ()),
         ("ipad-sideways", "ipad", "landscape", None, ())]
# The most that a picture may take. The button is the work of another process: UIKit starts SecureControlService when the
# control enters its window, the service draws the button into a slot of the render server and names the slot to the App,
# and the App's next frame shows it (RenderSlots.m). From the start of the service that is 0.9 s on an idle PC, 3.4 s with
# every processor busy, and the "ready" of the sample is a timer of the App that knows nothing of it.
PICTURE_SECONDS = 20


class Picture:
    """The last frame of the folder, read by points of the screen."""
    def __init__(self, folder, size):
        for path in sorted(folder.glob("frame*.bmp"), key=lambda p: p.stat().st_mtime_ns, reverse=True):
            try:
                self.data = path.read_bytes()
            except OSError:
                continue
            except MemoryError:  # of the PC, by whatever runs there: a failure of this case, not the end of the whole run
                raise RuntimeError("Windows had no memory left to read a picture") from None
            if len(self.data) > 54 and len(self.data) >= struct.unpack_from("<I", self.data, 2)[0]:
                break  # complete, not one that is being written
        else:
            raise AssertionError("no picture of the window yet")
        self.name, self.age = path.name, time.time() - path.stat().st_mtime
        self.start, = struct.unpack_from("<I", self.data, 10)
        self.width, self.height, _, bits = struct.unpack_from("<iiHH", self.data, 18)
        self.bytes, self.size = bits // 8, size
        self.stride = (self.width * self.bytes + 3) & ~3

    def at(self, x, y):
        column, row = int(x * self.width / self.size[0]), int(y * abs(self.height) / self.size[1])
        if self.height > 0:
            row = self.height - 1 - row
        first = self.start + row * self.stride + column * self.bytes
        blue, green, red = self.data[first:first + 3]
        return red, green, blue

    def white_run(self, y):
        """The widest white part of a line inside the keyboard: from, to."""
        best, begin = (0, 0), None
        for x in range(self.size[0]):
            white = min(self.at(x, y)) > 250
            if white and begin is None:
                begin = x
            if not white and begin is not None:
                if begin and x - begin > best[1] - best[0]:  # not the part beside a floating keyboard
                    best = begin, x
                begin = None
        return best


def gray(color):
    return max(color) - min(color) < 16 and 195 <= min(color) <= 225


def keyboard_of(picture):
    """left, top, right, bottom of the keyboard's own color."""
    width, height = picture.size
    points = [(x, y) for y in range(160, height - 4, 2) for x in range(0, width - 4, 2)
              if gray(picture.at(x, y)) and gray(picture.at(x + 3, y + 3))]  # not the thin border of the text field
    assert len(points) > 500, f"no keyboard: {len(points)} points of its color"
    columns, rows = [x for x, _ in points], [y for _, y in points]
    return min(columns), min(rows), max(columns), max(rows)


def button_of(picture):
    """The color of the paste button, and how many points of the lettering on it."""
    color = picture.at(60, 125)
    lettering = sum(min(picture.at(x, y)) > 200 for x in range(50, 230) for y in range(105, 145))
    assert color[2] > 200 and max(color[:2]) < 60, f"no paste button, its place has the color {color}"
    assert lettering > 100, f"nothing is written on the paste button {color}: {lettering} points"
    return color


def upright_keyboard(picture, profile):
    """The keyboard and its space bar: it ends at the lower edge, or floats on an iPad, and its lowest row has the space bar."""
    left, top, right, bottom = keyboard = keyboard_of(picture)
    wide, size = right - left, picture.size
    if profile == "ipad":
        assert 250 < wide < 400 and wide > bottom - top, f"the keyboard is not upright: {keyboard}"
    else:
        assert wide > size[0] - 8 and bottom > size[1] - 8 and bottom - top < size[1] * 0.6, f"the keyboard is not upright: {keyboard}"
    runs = {y: picture.white_run(y) for y in range(top, bottom, 4)}
    lowest, (begin, end) = max(runs.items(), key=lambda item: item[1][1] - item[1][0])
    assert end - begin > wide * 0.35 and lowest > (top + bottom) / 2, f"no space bar where one belongs: {begin, end, lowest} in {keyboard}"
    return keyboard, (begin, end, lowest)


def until(look, folder, size, process, *, same=1, every=0.1):
    """What look finds in the window, `same` times in a row, and the seconds until then. When PICTURE_SECONDS pass without
    it, the failure says what the last picture showed."""
    begin, found = time.monotonic(), []
    while True:
        waited, picture = time.monotonic() - begin, None
        try:
            picture = Picture(folder, size)
            found.append(look(picture))
            if found[-same:] == found[-1:] * same:
                return found[-1], round(waited, 2)
            refusal = f"it still moves: {found[-1]}"
        except AssertionError as error:
            refusal, found = error, []
        if waited > PICTURE_SECONDS or process.poll() is not None:
            shown = f"{picture.name} is {picture.age:.1f} s old, {len(list(folder.glob('frame*.bmp')))} pictures" if picture else "none"
            raise AssertionError(f"{refusal}; waited {waited:.1f} s, last picture: {shown}, runner exit={process.poll()}")
        time.sleep(every)


def one(runner, scene, app, cache, shim, log, folder, case, seconds):
    name, profile, orientation, _, extra = case
    size = SCREENS[profile] if orientation == "portrait" else SCREENS[profile][::-1]
    folder.mkdir()
    settings = folder / "display.json"
    settings.write_text(json.dumps({"profile": profile, "orientation": orientation, "languages": ["en"], "region": "US"}), encoding="utf8")
    result = {}
    with Path(log).open("wb") as file:
        process = subprocess.Popen([str(v) for v in (
            runner, scene, "--client-app", app, "--dyld-cache", cache, "--dyld-start", "--launchd-service",
            "com.apple.frontboard.systemappservices", "--shim", shim, "--hidden-window", "--mute-audio", "--device-state", folder / "device",
            "--display-settings", settings, "--capture-frame", folder / "frame.bmp", "--capture-frame-count", 600,
            "--capture-frame-interval-ms", 100, *extra, "--diag-env", "IPA_TRACE_RENDER_SLOTS=1", "--exec-timeout-ms", seconds * 1000,
            "--", IDENTIFIER)], stdout=file, stderr=subprocess.STDOUT, creationflags=0x08000000,
            env=os.environ | {"IPA_CAPTURE_SETTLED": "1"})  # the picture that stays, also when it follows another within 100 ms
    try:
        w = Window(process, log, time.monotonic() + seconds, points=size)
        w.wait(r"^paste sample ready$", seconds)
        try:
            result["button"], result["button seconds"] = until(button_of, folder, size, process)
        except AssertionError as error:
            text = w.text()
            raise AssertionError(f"{name}: {error}; SecureControlService {'started' if '/SecureControlService mh=' in text else 'did not start'}, "
                                 f"{text.count('[render-slot] import')} slots reached the App") from None
        w.click(140, 125)
        w.wait(r"^pasted 1 item: Hello from the App error none$")
        w.click(150, 222)
        w.wait(r"^field began$")
        try:  # three times the same, half a second apart: it has come to rest
            found, result["keyboard seconds"] = until(lambda picture: upright_keyboard(picture, profile), folder, size, process, same=3, every=0.5)
        except AssertionError as error:
            raise AssertionError(f"{name}: {error}, {result}") from None
        (left, top, right, bottom), (begin, end, lowest) = result["keyboard"], result["space bar"] = found
        # The second key of the row above it, left of the middle of the space bar: a letter arrives.
        w.click((begin + end) / 2, lowest - (bottom - top) * 0.17)
        # SceneHost shares the log: the prefix of an NSLog of its own can stand before the App's line.
        result["letter"] = w.wait(r"^(?:.*SceneHost\[[\d:]+\] )?field text (\w)$")[1]
        # UITextAutocapitalizationTypeSentences, the default: the first letter of an empty field is a capital one.
        assert result["letter"] in "CVBN", f"{name}: {result}"
        w.post(w.frame, 0x10, 0, 0)
        process.wait(20)
    finally:
        process.kill()
        process.wait()
    assert process.returncode == 0, f"{name}: exit {process.returncode}"
    assert not re.search(r"_slotID|crashed", w.text()), f"{name}: a service of the system crashed"
    return result


def verify(runner, scene, app, cache, shim, log, *, seconds=90, only=()):
    log, results = Path(log), {}
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
        for case in CASES:
            if only and case[0] not in only:
                continue
            results[case[0]] = one(runner, scene, app[case[3]], cache, shim, log.with_name(f"{log.stem}-{case[0]}.log"),
                                   Path(tmp) / case[0], case, seconds)
    return results


def build(output_dir=None):
    """The sample once for each set of sides that it allows."""
    root = Path(__file__).resolve().parents[1]
    sys.path[:0] = [str(root / "scripts")]
    from build_native_dyld_sample import build_system_sample, entitle
    apps = {}
    for side in dict.fromkeys(case[3] for case in CASES):
        name = "NativePasteButtons" + (side or "")
        app = build_system_sample(name, "paste_buttons.m", *("-framework UIKit -framework Foundation -framework CoreGraphics -framework Metal "
                                  "-framework QuartzCore -lobjc -fobjc-arc -Wno-unguarded-availability-new").split(),
                                  **({"output_dir": Path(output_dir) / name} if output_dir else {}))
        info = app / "Info.plist"
        sides = [side] if side else ["Portrait", "PortraitUpsideDown", "LandscapeLeft", "LandscapeRight"]
        info.write_bytes(plistlib.dumps(plistlib.loads(info.read_bytes()) | {
            "CFBundleIdentifier": IDENTIFIER, "UIDeviceFamily": [1, 2], "UILaunchScreen": {},
            "UISupportedInterfaceOrientations": ["UIInterfaceOrientation" + each for each in sides]}))
        apps[side] = entitle(app, IDENTIFIER)
    return apps


if __name__ == "__main__":
    import argparse
    root = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--shim", type=Path, required=True)
    parser.add_argument("--scene", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True, help="a new folder")
    parser.add_argument("--only", nargs="*", default=(), choices=[case[0] for case in CASES])
    args = parser.parse_args()
    args.out.mkdir(parents=True)
    print(json.dumps(verify(args.runner, args.scene, build(args.out.resolve()), root / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e",
                            args.shim, args.out / "run.log", only=args.only), ensure_ascii=False, indent=1))
