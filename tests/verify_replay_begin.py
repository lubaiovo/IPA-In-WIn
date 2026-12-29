"""Check replay samples for a short delayed first animation."""
import argparse
import json
from pathlib import Path
import re
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
BUNDLE = "dev.ipaworkbench.native.nativereplaybegin"


def build(output_dir):
    sys.path.insert(0, str(ROOT / "scripts"))
    from build_native_dyld_sample import build_system_sample, entitle
    return entitle(build_system_sample("NativeReplayBegin", "replay_begin.m",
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
            "--device-state", out / "device", "--display-settings", settings, "--frame-timings", times, "--diag-env", "IPA_TRACE_GPU_WINDOWS=1",
            "--exec-timeout-ms", 60000, "--", BUNDLE)], stdout=output, stderr=subprocess.STDOUT,
            creationflags=0x08000000, timeout=90)
    text = log.read_text("utf8", errors="replace")
    assert result.returncode == 0, text[-1000:]
    begin, duration = map(float, re.search(r"begin ([\d.]+) duration ([\d.]+)", text).groups())
    block = float(re.search(r"block ([\d.]+)", text)[1])
    assert block < begin - .3
    samples = [float(t) - begin for t in re.findall(r"^\[gpu-windows\] step=0\.000000 composed=[\d.]+ due=([\d.]+)", text, re.M)
               if float(t) >= block]
    print("replay targets relative to beginTime (ms)", [round(v*1000, 2) for v in samples])
    assert any(0 <= t < duration for t in samples), samples


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("runner", "scene", "app", "cache", "shim", "out", "host-cache"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--unlocked", action="store_true")
    verify(parser.parse_args())
