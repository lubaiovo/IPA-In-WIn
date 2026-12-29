"""Time a fresh UIKit process per trial, always from the same first launch."""
import argparse
import json
from pathlib import Path
import plistlib
import re
import shutil
import statistics
import subprocess
import tempfile
import time


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("baseline", "candidate", "scene", "shim", "app", "dyld-cache", "out"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--pause-file", type=Path)
    parser.add_argument("--launch-services", type=Path)
    parser.add_argument("--seed", type=Path, help="copy a prior first launch for a separate comparison")
    args = parser.parse_args()
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    bundle = plistlib.loads((args.app / "Info.plist").read_bytes())["CFBundleIdentifier"]
    seed = args.seed or out / "seed"

    def launch(runner, name, cache):
        log = out / (name + ".log")
        report = out / (name + ".json")
        command = [runner, args.scene, "--client-app", args.app, "--dyld-cache", args.dyld_cache,
                   "--dyld-start", "--launchd-service", "com.apple.frontboard.systemappservices",
                   "--shim", args.shim, "--hidden-window", "--mute-audio", "--fast-faults",
                   "--device-state", out / (name + "-device"), "--host-cache", cache,
                   "--exec-timeout-ms", "120000", "--report", report, "--", bundle]
        if args.launch_services:
            command[2:2] = ["--launch-services", args.launch_services]
        while args.pause_file and args.pause_file.exists():
            time.sleep(120)
        with log.open("xb") as stream:
            result = subprocess.run(command, stdout=stream, stderr=subprocess.STDOUT,
                                    creationflags=subprocess.CREATE_NO_WINDOW, timeout=160)
        data = json.loads(report.read_bytes()) if report.exists() else {}
        client = data.get("client", {})
        first = client.get("first_present_after_start_us")
        if (result.returncode or not first or client.get("exit_code") != 0 or client.get("fault")
                or data["server"]["fault"] or not client.get("presented_frames")):
            raise RuntimeError(f"failed launch, see {log}")
        lines = log.read_text(encoding="utf8", errors="replace").splitlines()
        stats = next(s for s in lines if " stored blocks used" in s and s.endswith(f"({bundle})"))
        if cache != seed and not re.search(r", [1-9]\d* of [1-9]\d* stored blocks used", stats):
            raise RuntimeError(f"no reuse, see {log}")
        print(name, first / 1000, stats, flush=True)
        return first / 1000

    if not args.seed:
        launch(args.baseline, "first", seed)
    times = {"base": [], "new": []}
    for trial in range(4):
        for label, runner in (("base", args.baseline), ("new", args.candidate)):
            with tempfile.TemporaryDirectory(dir=out) as directory:
                cache = shutil.copytree(seed, Path(directory) / "cache")
                times[label].append(launch(runner, label + str(trial), cache))
    for label, values in times.items():
        print(label, "first present (ms)", values, "median", statistics.median(values))


if __name__ == "__main__":
    main()
