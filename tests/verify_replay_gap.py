"""Measure idle replay wakes between real animations using a test-only shim."""
import argparse
import csv
import json
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
BUNDLE = "dev.ipaworkbench.native.nativereplaygap"


def build(output_dir):
    sys.path.insert(0, str(ROOT / "scripts"))
    from build_native_dyld_sample import build_system_sample, entitle
    return entitle(build_system_sample("NativeReplayGap", "replay_gap.m",
                                       *"-framework UIKit -framework QuartzCore -framework Metal -framework Foundation -lobjc -fobjc-arc".split(),
                                       output_dir=output_dir), BUNDLE)


def instrument(source, output_dir):
    """Build an instrumented copy without changing production sources."""
    import shutil
    sys.path.insert(0, str(ROOT / "scripts"))
    import build_guest_shim as shim
    folder = output_dir / "shim"
    shutil.copytree(source, folder)
    path = folder / "WindowRenderer.m"
    text = path.read_text(encoding="utf8")
    wait = "else [frameLock wait];"
    worker = "static void *drawFrames(void *unused) {"
    assert text.count(wait) == text.count(worker) == 1
    text = text.replace(worker, """static _Atomic unsigned testWakes;
unsigned ipa_replay_test_wakes(void) { return atomic_load(&testWakes); }
""" + worker).replace(wait, wait + "\n            atomic_fetch_add(&testWakes,1);")
    path.write_text(text, encoding="utf8")
    previous = shim.SOURCES, shim.OUT
    try:
        shim.SOURCES, shim.OUT = folder.resolve(), output_dir.resolve() / "test.dylib"
        return shim.build()
    finally:
        shim.SOURCES, shim.OUT = previous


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
    for phase, lo, hi, wakes in re.findall(r"gap (\w+) ([\d.]+) ([\d.]+) (\d+)", text):
        lo, hi = float(lo), float(hi)
        counts[phase] = (int(wakes), sum(lo <= t < hi for t in frames))
    counts["resume"] = sum(t >= hi for t in frames)
    print("phase: (wait returns, DXGI presents)", counts)
    assert counts["busy"][0] > 5 and counts["busy"][1] > 5
    assert counts["later"][1] > 5 and counts["resume"] > 5
    for phase in ("future", "idle"):
        assert counts[phase][0] <= 3 and counts[phase][1] == 0, counts


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("runner", "scene", "app", "cache", "shim", "out", "host-cache"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--unlocked", action="store_true")
    verify(parser.parse_args())
