"""A busy main thread must not keep replaying the previous window after it disappears."""
import argparse
import csv
import json
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
BUNDLE = "dev.ipaworkbench.native.nativereplayvisibility"


def build(output_dir):
    sys.path.insert(0, str(ROOT / "scripts"))
    from build_native_dyld_sample import build_system_sample, entitle
    return entitle(build_system_sample("NativeReplayVisibility", "replay_visibility.m",
                                       *"-framework UIKit -framework QuartzCore -framework Metal -framework Foundation -lobjc -fobjc-arc".split(),
                                       output_dir=output_dir), BUNDLE)


def verify(args):
    out = args.out.resolve()
    out.mkdir(parents=True)
    settings, times, log = out / "display.json", out / "frames.csv", out / "run.log"
    settings.write_text(json.dumps(dict(profile="iphone13", orientation="portrait", refresh_hz=240,
                                        unlock_frame_rate=args.unlocked)), encoding="utf8")
    with log.open("wb") as output:
        result = subprocess.run([str(v) for v in (
            args.runner, args.scene, "--client-app", args.app, "--dyld-cache", args.cache, "--dyld-start",
            "--launchd-service", "com.apple.frontboard.systemappservices", "--shim", args.shim,
            "--hidden-window", "--mute-audio", "--fast-faults", "--host-cache", args.host_cache,
            "--device-state", out / "device", "--display-settings", settings, "--frame-timings", times,
            "--exec-timeout-ms", 60000, "--", BUNDLE)], stdout=output, stderr=subprocess.STDOUT,
            creationflags=0x08000000, timeout=90)
    text = log.read_text("utf8", errors="replace")
    assert result.returncode == 0, text[-1000:]
    with times.open() as data:
        frames = [int(row["dxgi_present_us"]) / 1e6 for row in csv.DictReader(data)]
    counts = {}
    for phase, lo, hi in re.findall(r"replay (\w+) ([\d.]+) ([\d.]+)", text):
        # Leave the first 100 ms to frames already in flight.
        counts[phase] = sum(float(lo) + .1 <= t < float(hi) for t in frames)
    assert counts["visible"] >= 5 and counts["restored"] >= 5, counts
    assert counts["full"] == 0 and counts["released"] >= 5, counts
    assert counts["hidden"] == 0, counts
    return counts


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("runner", "scene", "app", "cache", "shim", "out", "host-cache"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--unlocked", action="store_true")
    print(verify(parser.parse_args()))
