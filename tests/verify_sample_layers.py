"""Pictures that an App puts into AVSampleBufferDisplayLayer: BGRA and 420v buffers and the samples of a movie.
samples/native/sample_buffer_layer.m shows three layers, then shrinks the first one, flushes the second one with its
picture, and takes the first one out and puts it back. The timebase of one more layer stands
still, and it shows its pictures immediately, and another gets its size a second after its first picture. A second run plays red, green and blue for two seconds each: the
pictures of the samples have to come at their times, not as fast as they are decoded."""
import argparse
import csv
import json
import re
import subprocess
import sys
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / "scripts"), str(ROOT / "tests")]
from build_native_dyld_sample import build_system_sample
from fixture_hevc10 import CLIPS
from timing_check import TimingMiss

APP = "dev.ipaworkbench.native.samplebufferlayer"
# A short H.264 movie of the system volume.
MOVIE = "/System/Library/CoreServices/BluetoothUIService.app/Banner-PID-8201-mov/Banner-PID-8201-Loop.mov"
FRAMEWORKS = "UIKit Foundation AVFoundation CoreMedia CoreVideo CoreGraphics QuartzCore CoreFoundation"


def build(output=None):
    app = build_system_sample("SampleBufferLayer", "sample_buffer_layer.m",
                              *[word for name in FRAMEWORKS.split() for word in ("-framework", name)], "-fobjc-arc",
                              **({"output_dir": Path(output)} if output else {}))
    (Path(app) / "colors.mp4").write_bytes(CLIPS["sdr"])
    return app


def frame_number(path):
    return int(path.stem.partition("-")[2] or 1)


def pictures_before_steps(folder, before):
    """Decode only after the writer has closed all BMPs."""
    from PySide6.QtGui import QImage
    pictures = {}
    for second, path in before.items():
        if path is None:
            raise AssertionError(f"no capture before the {second} s change")
        image = QImage(str(path))
        if image.isNull():
            raise AssertionError(f"unreadable {path.name} before the {second} s change")
        pictures[second] = image
    return pictures


def kind(image, x, y):
    """The colour at a point of the 390 point wide screen."""
    scale = image.width() / 390
    colour = image.pixelColor(round(x * scale), round(y * scale))
    r, g, b = colour.red(), colour.green(), colour.blue()
    if max(r, g, b) < 12:
        return "black"
    if min(r, g, b) > 230:
        return "white"
    if abs(r - g) < 12 and abs(g - b) < 12:
        return "gray"
    return "red" if r > 2 * max(g, b) else "blue" if b > 2 * max(r, g) else f"{r},{g},{b}"


def row(image, x, y, width):
    return [kind(image, x + width * i / 10, y) for i in range(1, 10)]


def color_times(folder):
    """The main colour in the middle of the movie and how long it stayed, picture after picture."""
    from PySide6.QtGui import QImage
    runs = []
    # The last BMP can be an extra dump on exit. Pair each earlier
    # captured frame with its presentation, independent of disk writeback.
    with (folder / "times.csv").open(encoding="ascii") as stream:
        times = {int(r["frame"]): int(r["dxgi_present_us"]) for r in csv.DictReader(stream) if r["captured"] == "1"}
    for path in sorted(folder.glob("frame*.bmp"), key=frame_number)[:-1]:
        image = QImage(str(path))
        if image.isNull():
            continue
        scale = image.width() / 390
        colour = image.pixelColor(round(195 * scale), round(650 * scale))
        parts = colour.red(), colour.green(), colour.blue()
        if max(parts) < 100:
            continue
        name = "RGB"[parts.index(max(parts))]
        if frame_number(path) not in times:
            raise AssertionError(f"No presentation time for {path.name}")
        now = times[frame_number(path)] / 1e6
        if not runs or runs[-1][0] != name:
            runs.append([name, now, now])
        runs[-1][2] = now
    return [(name, round(following[1] - start, 1)) for (name, start, _), following in zip(runs, runs[1:])]


def run(runner, scene_host, app, cache, shim, log, timeout, movie, seen):
    """One run of the App. Fills `seen` with its pictures by their second (dict) or with the colour times (list)."""
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as work:
        work = Path(work)
        (work / "display.json").write_text(json.dumps({"profile": "iphone13", "orientation": "portrait"}))
        with log.open("wb") as stream:
            process = subprocess.Popen(
                [str(a) for a in (runner, scene_host, "--client-app", app, "--dyld-cache", cache, "--dyld-start",
                                  "--launchd-service", "com.apple.frontboard.systemappservices", "--shim", shim,
                                  "--hidden-window", "--mute-audio", "--device-state", work / "state",
                                  "--display-settings", work / "display.json", "--exec-timeout-ms", timeout * 1000,
                                  "--frame-timings", work / "times.csv", "--diag-env", f"MOVIE_PATH={movie}", "--capture-frame", work / "frame.bmp",
                                  "--capture-frame-count", 100000, "--capture-frame-interval-ms", 200, "--", APP)],
                stdout=stream, stderr=subprocess.STDOUT, creationflags=0x08000000 | subprocess.ABOVE_NORMAL_PRIORITY_CLASS)
        try:
            deadline = time.monotonic() + timeout
            before = {}
            for second in (4, 8, 11):
                # step: logs layer 0 through 2 before resizing or flushing.
                # Observe the capture *before* checking the log. If we were
                # descheduled across the change, keep the earlier capture.
                before[second] = None
                while True:
                    if isinstance(seen, dict):
                        latest = max(work.glob("frame*.bmp"), key=frame_number, default=None)
                    exited = process.poll()
                    text = log.read_bytes()
                    if f"LAYER {second} s 2 ".encode() in text:
                        break
                    if isinstance(seen, dict) and f"LAYER {second} s 0 ".encode() not in text:
                        before[second] = latest
                    if exited is not None or time.monotonic() > deadline:
                        raise AssertionError(f"the App did not reach {second} s, exit {exited}")
                    time.sleep(.05)
            process.wait(60)
            if isinstance(seen, list):
                seen += color_times(work)
            else:
                seen.update(pictures_before_steps(work, before))
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()
    return process.returncode


def verify(runner, scene_host, app, cache, shim, log, timeout=100):
    log = Path(log)
    failures, seen, colours = [], {}, []
    returncode = run(runner, scene_host, app, cache, shim, log, timeout, MOVIE, seen)
    text = log.read_text("utf-8", "replace")
    second = run(runner, scene_host, app, cache, shim, log.with_name(log.stem + "-times.log"), timeout, "colors.mp4", colours)
    # The first colour starts with the App, the last one ends with it.
    if [name for name, _ in colours][:4] != list("RGBR"):
        failures.append(f"two seconds of each colour: {colours}")
    if second:
        failures.append(f"exit {second} of the second run")
    counts = []
    for layer, second in ((0, 4), (0, 8), (0, 11), (1, 4), (2, 4), (2, 8)):
        found = re.search(rf"LAYER {second} s {layer} frames=(\d+) status=1 error=\(null\)", text)
        if found and int(found[1]):
            counts.append(int(found[1]))
        else:
            failures.append(f"layer {layer} at {second} s: {found and found[0]}")
    def expect(what, colours, main):
        # The white bar moves: it covers one or two points, and one more can be on its edge.
        if colours.count(main) < 7 or len([c for c in colours if c not in (main, "white")]) > 1:
            failures.append(f"{what}: {' '.join(colours)}")
    movie = lambda image: sum(kind(image, x, y) != "black" for x in range(45, 350, 10) for y in range(565, 735, 10))
    expect("BGRA", row(seen[4], 35, 170, 320), "red")
    expect("420v", row(seen[4], 35, 410, 320), "blue")
    for second in (4, 8, 11):
        expect(f"shown immediately at {second} s", row(seen[second], 35, 290, 320), "red")
        expect(f"sized after its first picture at {second} s", row(seen[second], 35, 530, 320), "red")
    expect("BGRA in a quarter", row(seen[8], 35, 125, 160), "red")
    expect("beside the quarter", row(seen[8], 200, 125, 150), "gray")
    expect("below the quarter", row(seen[8], 35, 215, 320), "gray")
    expect("flushed", row(seen[8], 35, 410, 320), "black")
    expect("put back", row(seen[11], 35, 125, 160), "red")
    for second in (4, 8, 11):
        if movie(seen[second]) < 30:
            failures.append(f"the movie at {second} s: {movie(seen[second])} points are not black")
    if returncode:
        failures.append(f"exit {returncode}")
    assert not failures, "; ".join(failures)
    return check_delivery(counts, colours)


def check_delivery(counts, colours):
    detail = {"colours": colours, "layer_frames": counts}
    if min(counts) < 20 or any(not 1.4 <= length <= 2.6 for _, length in colours[1:4]):
        raise TimingMiss(detail)
    return detail


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    for name in ("runner", "shim", "scene", "log"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--cache", type=Path, default=ROOT / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e")
    options = parser.parse_args()
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as folder:
        print(verify(options.runner, options.scene, build(folder), options.cache, options.shim, options.log))
