"""Rounded views of an App have the same outline whether or not they clip what is in them.
samples/native/rounded_clips.m draws pills of seven sizes, each with and without clipping."""
import argparse
import json
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / "scripts"), str(ROOT / "tests")]
from build_native_dyld_sample import build_system_sample

APP = "dev.ipaworkbench.native.roundedclips"
FRAMEWORKS = "UIKit Foundation CoreGraphics QuartzCore"


def build(output=None):
    return build_system_sample("RoundedClips", "rounded_clips.m",
                               *[word for name in FRAMEWORKS.split() for word in ("-framework", name)], "-fobjc-arc",
                               **({"output_dir": Path(output)} if output else {}))


def compare(image):
    """The pixels of each clipping pill that differ from its neighbour of the same size that does not clip."""
    scale = image.width() / 390
    pairs, y = [], 60
    for height in (50, 40, 33, 60, 76, 90):
        pairs += [(f"{height} points high", 6, y, 198, y, 90, height)]
        y += height + 12
    pairs += [("326 points wide", 32, y, 32, y + 62, 326, 50)]
    wrong = []
    for name, plain_x, plain_y, clip_x, clip_y, width, height in pairs:
        different = page = 0
        for row in range(-6, round(height * scale) + 6):
            for column in range(-6, round(width * scale) + 6):
                if abs(column / scale - width / 2) < 22 and abs(row / scale - height / 2) < 14:
                    continue  # the text
                a, b = (image.pixelColor(round(x * scale) + column, round(top * scale) + row)
                        for x, top in ((plain_x, plain_y), (clip_x, clip_y)))
                different += max(abs(a.red() - b.red()), abs(a.green() - b.green()), abs(a.blue() - b.blue())) > 60
                page += a.red() > 240
        assert page > 200, f"{name}: no page around the pill"
        if different > 12:
            wrong.append(f"{name}: {different} pixels")
    return wrong


def verify(runner, scene_host, app, cache, shim, log, timeout=60):
    from PySide6.QtGui import QImage
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as work:
        work = Path(work)
        (work / "display.json").write_text(json.dumps({"profile": "iphone13", "orientation": "portrait"}))
        with Path(log).open("wb") as stream:
            process = subprocess.run(
                [str(a) for a in (runner, scene_host, "--client-app", app, "--dyld-cache", cache, "--dyld-start",
                                  "--launchd-service", "com.apple.frontboard.systemappservices", "--shim", shim,
                                  "--hidden-window", "--mute-audio", "--device-state", work / "state",
                                  "--display-settings", work / "display.json", "--exec-timeout-ms", 9000,
                                  "--capture-frame", work / "frame.bmp", "--capture-frame-count", 9, "--", APP)],
                stdout=stream, stderr=subprocess.STDOUT, timeout=timeout, creationflags=0x08000000)
        images = [image for image in (QImage(str(path)) for path in sorted(work.glob("frame*.bmp"), key=lambda p: p.stat().st_mtime_ns))
                  if not image.isNull()]
        assert images, f"no picture of the App, exit {process.returncode}"
        results = [compare(image) for image in images]
    # The App opens with an animation: the picture with the fewest differences is one after it.
    wrong = min(results, key=len)
    assert not wrong, "; ".join(wrong)
    assert process.returncode == 124, f"exit {process.returncode}"  # it runs until its time is over
    return "clipping pills of seven sizes have the outline of plain ones"


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    for name in ("runner", "shim", "scene", "log"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--cache", type=Path, default=ROOT / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e")
    options = parser.parse_args()
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as folder:
        print(verify(options.runner, options.scene, build(folder), options.cache, options.shim, options.log))
