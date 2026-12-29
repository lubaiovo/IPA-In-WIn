"""Closing the window of an App: it goes to the background, finishes its background task, is told that it ends, and leaves."""
import json
import re
import subprocess
import sys
import tempfile
import time
from pathlib import Path

from timing_check import TimingMiss

from verify_window_keyboard import Window

CLOSE, LIMIT = 0x10, 9  # the seconds an App has to leave: native/src/main.cpp
LEAVING = ["resigns, state 0", "background, state 2", "saved, state 2", "ends, state 2"]


def verify(runner, scene, app, cache, shim, log, *, seconds=40):
    result = {}
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as tmp, Path(log).open("wb") as every:
        settings = Path(tmp) / "display.json"
        settings.write_text(json.dumps({"profile": "iphone13", "orientation": "portrait", "languages": ["en"], "region": "US"}), encoding="utf8")
        for run in range(1, 6):
            report, output = Path(tmp) / f"{run}.json", Path(tmp) / f"{run}.log"
            with output.open("wb") as file:
                process = subprocess.Popen([str(v) for v in (
                    runner, scene, "--client-app", app, "--dyld-cache", cache, "--dyld-start", "--launchd-service",
                    "com.apple.frontboard.systemappservices", "--shim", shim, "--hidden-window", "--mute-audio", "--device-state", Path(tmp) / "device",
                    "--display-settings", settings, "--report", report, "--exec-timeout-ms", seconds * 1000,
                    "--", "dev.ipaworkbench.native.nativeleaving")], stdout=file, stderr=subprocess.STDOUT, creationflags=0x08000000)
            try:
                w = Window(process, output, time.monotonic() + seconds)
                w.wait(r"^active, state 0")
                time.sleep(0.5)
                began = time.monotonic()
                w.post(w.frame, CLOSE, 0, 0)
                process.wait(LIMIT + 6)
                took = round(time.monotonic() - began, 2)
            finally:
                process.kill()
                process.wait()
                every.write(b"== run %d\n" % run + output.read_bytes())
            text = w.text()
            kept = [int(n) if n != "none" else 0 for n in re.search(rf"^run {run}, kept by the last one: file (\w+), told (\d+)", text, re.M).groups()]
            said = re.findall(r"^(?:resigns|background|saved|expired|ends), state \d", text, re.M)
            result[run] = {"seconds": took, "exit": process.returncode, "kept": kept, "said": said,
                           "reported": json.loads(report.read_text(encoding="utf8"))["client"]["exit_code"]}
            assert process.returncode == 0 and said == LEAVING, result
            assert kept == [run - 1, run - 1], result
            assert took >= (LIMIT if run == 3 else 1) and ("did not leave" in text) == (run == 3), result
            assert ("ended with signal 6" in text) == (run == 4), result
    if any(row["seconds"] >= LIMIT - 2 for run, row in result.items() if run != 3):
        raise TimingMiss(result)
    return result


def build(output_dir=None):
    root = Path(__file__).resolve().parents[1]
    sys.path[:0] = [str(root / "scripts")]
    from build_native_dyld_sample import build_system_sample, entitle
    return entitle(build_system_sample("NativeLeaving", "leaving.m", *"-framework UIKit -framework Foundation -lobjc -fobjc-arc".split(),
                                       **({"output_dir": output_dir} if output_dir else {})), "dev.ipaworkbench.native.nativeleaving")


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
