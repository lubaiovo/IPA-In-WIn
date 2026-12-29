"""An animation that was committed keeps moving on the screen while the main thread of the App is busy, also where the
window thread has no refresh of its own to follow: at 240 Hz, where a refresh is shorter than a picture takes, and with
the frame rate unlocked."""
import csv
import json
import re
import subprocess
import sys
import tempfile
from pathlib import Path

from timing_check import TimingMiss

BUNDLE = "dev.ipaworkbench.native.nativebusywindows"


def run(runner, scene, app, cache, shim, log, unlocked, seconds):
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp:
        settings, times = Path(tmp) / "display.json", Path(tmp) / "times.csv"
        settings.write_text(json.dumps({"profile": "ipad", "orientation": "landscape", "refresh_hz": 240,
                                        "unlock_frame_rate": unlocked}), encoding="utf8")
        with Path(log).open("wb") as file:
            done = subprocess.run([str(v) for v in (
                runner, scene, "--client-app", app, "--dyld-cache", cache, "--dyld-start", "--launchd-service",
                "com.apple.frontboard.systemappservices", "--shim", shim, "--hidden-window", "--mute-audio",
                "--device-state", Path(tmp) / "device", "--display-settings", settings, "--frame-timings", times,
                "--frame-changes", "--exec-timeout-ms", seconds * 1000, "--", BUNDLE)],
                stdout=file, stderr=subprocess.STDOUT, creationflags=0x08000000 | subprocess.ABOVE_NORMAL_PRIORITY_CLASS,
                timeout=seconds + 30)
        text = Path(log).read_text("utf8", errors="replace")
        assert done.returncode == 0, f"the sample left with {done.returncode}: {text[-600:]}"
        rows = [(int(row["dxgi_present_us"]) / 1e6, float(row["changed"])) for row in csv.DictReader(times.open())]
    # The sample prints CACurrentMediaTime, which is the clock of the presentation times.
    begin, end = map(float, re.search(r"busy begin=([\d.]+) end=([\d.]+)", text).groups())
    moved = [at for at, changed in rows if begin <= at < end and changed > 0]
    around = [max(at for at, _ in rows if at < begin), *moved, min(at for at, _ in rows if at >= end)]
    gap = max(b - a for a, b in zip(around, around[1:]))
    return {"pictures_that_moved": len(moved), "longest_still_ms": round(gap * 1000, 1)}


def verify(runner, scene, app, cache, shim, log, *, seconds=45):
    result = {}
    for name, unlocked in (("240hz", False), ("unlocked", True)):
        path = Path(log).with_suffix(f".{name}.log")
        result[name] = run(runner, scene, app, cache, shim, path, unlocked, seconds)
    if not all(row["pictures_that_moved"] >= 30 and row["longest_still_ms"] < 200 for row in result.values()):
        raise TimingMiss(result)
    return result


def build(output_dir=None):
    root = Path(__file__).resolve().parents[1]
    sys.path[:0] = [str(root / "scripts")]
    from build_native_dyld_sample import build_system_sample, entitle
    return entitle(build_system_sample("NativeBusyWindows", "busy_windows.m", *"-framework UIKit -framework QuartzCore -framework "
                                       "CoreGraphics -framework Foundation -lobjc -fobjc-arc".split(),
                                       **({"output_dir": output_dir} if output_dir else {})), BUNDLE)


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
    print(json.dumps(verify(args.runner, args.scene, build(args.out.resolve()), root / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e",
                            args.shim, args.out / "run.log"), ensure_ascii=False, indent=1))
