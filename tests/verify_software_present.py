"""Compare packed UIWindows with readback, then optionally time the same bitmap bridge."""
import argparse
import csv
import hashlib
import json
import os
from pathlib import Path
import re
import statistics
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from build_native_dyld_sample import build_system_sample


def build_producer():
    return build_system_sample("NativeSoftwarePresent", "software_present.m", "-framework", "Metal",
                               "-framework", "QuartzCore", "-framework", "Foundation", "-fobjc-arc")


def expected(case):
    # Source is RGBA, BMP is BGRA. Check the entire readback, including alpha.
    empty = bytes(13*7*4)
    a = (13, 7, empty)
    if case == "switch":
        return [a, a, (13, 7, bytes.fromhex("ff00ffff") * 91), a, a]
    if case == "unreadable":
        return [a, a]
    b = empty[:-1] + b"\x7d"
    c = b[:180] + b"\x51" + b[181:]
    d = c[:2] + b"\xde" + c[3:]
    return [a, a, (13,7,b), (13,7,b), (13,7,c), (7,13,c), (7,13,c), (7,13,d), a, a]


def verify_frames(check, execute, params, out, *, baseline=False):
    for case in ("pixels", "switch", "unreadable"):
        folder = out / case
        folder.mkdir()
        capture, report, times = (folder / name for name in ("f.bmp", "run.json", "frames.csv"))
        proc = execute("software-" + case, *params, "--report", report, "--frame-timings", times,
                       "--capture-frame", capture, "--capture-frame-count", "12", "--", case)
        result = json.loads(report.read_text(encoding="utf8"))["result"] if report.exists() else {}
        requested = expected(case)
        frames = [x for i, x in enumerate(requested) if baseline or not i or x != requested[i-1]]
        duplicates = len(requested) - len(frames)
        rows = list(csv.DictReader(times.read_text(encoding="ascii").splitlines())) if times.exists() else []
        ok = (len(list(folder.glob("*.bmp"))) == len(frames) == result.get("presented_frames") == len(rows)
              and result.get("software_duplicates", 0) == duplicates
              and result.get("first_present_after_start_us", -1) is not None
              and result.get("first_present_after_start_us", -1) >= 0)
        if case == "unreadable":
            ok &= proc.returncode == 134 and result.get("fault") == "UIKit compositor: unreadable Core Graphics bitmap"
        else:
            ok &= proc.returncode == 0 and "PASS " in proc.stdout and not result.get("fault")
        for i, (w, h, bgra) in enumerate(frames, start=1):
            path = capture if i == 1 else folder / f"f-{i}.bmp"
            data = path.read_bytes() if path.exists() else b""
            source = "CAMetalLayer" if case == "switch" and bgra[0] else "UIWindow"
            ok &= (data[:2] == b"BM" and len(data) == 54+len(bgra) and data[54:] == bgra
                   and struct.unpack_from("<ii", data, 18) == (w, -h) and len(rows) >= i
                   and (rows[i-1]["source"], rows[i-1]["frame"], rows[i-1]["captured"]) == (source, str(i), "1"))
        check("software-bitmap-" + case, ok, {"exit": proc.returncode, "frames": result.get("presented_frames"),
              "duplicates": result.get("software_duplicates"), "fault": result.get("fault"), "log": proc.stderr[-400:]})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", type=Path, required=True)
    parser.add_argument("--baseline", type=Path)
    parser.add_argument("--shim", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--rounds", type=int, default=0)
    args = parser.parse_args()
    if args.rounds < 0:
        parser.error("rounds must be nonnegative")
    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=False)
    app = build_producer()
    params = [app, "--dyld-cache", ROOT / ".build/dyld-cache/iPhone16,2-21D61/dyld_shared_cache_arm64e",
              "--dyld-start", "--shim", args.shim.resolve(), "--hidden-window", "--mute-audio", "--fast-faults",
              "--exec-timeout-ms", "25000"]
    builds = {"candidate": args.runner.resolve()}
    if args.baseline:
        builds["baseline"] = args.baseline.resolve()
    files = dict(builds, shim=args.shim, sample=app / app.stem)
    checks, samples, medians = [], [], {}
    report = {"hashes": {k: hashlib.sha256(p.read_bytes()).hexdigest() for k,p in files.items()},
              "renderer": "WARP", "width": 1170, "height": 2532, "warmup": 6, "submissions": 96,
              "rounds": args.rounds, "checks": checks, "samples": samples, "median_us_per_submission": medians}

    def save():
        (out / "result.json").write_text(json.dumps(report, indent=2), encoding="utf8")

    def execute(name, *argv):
        proc = subprocess.run([builds[label], *argv], capture_output=True, encoding="utf8", errors="replace",
                              timeout=60, cwd=ROOT, creationflags=subprocess.CREATE_NO_WINDOW,
                              env=dict(os.environ, IPA_D3D12_WARP="1"))
        (out / label / (name + ".log")).write_text(proc.stdout + proc.stderr, encoding="utf8")
        return proc

    def check(name, passed, detail):
        checks.append(dict(build=label, name=name, passed=passed, detail=detail))
        save()
        print("PASS" if passed else "FAIL", label, name, flush=True)

    for label in builds:
        (out / label).mkdir()
        verify_frames(check, execute, params, out / label, baseline=label == "baseline")
    if not all(c["passed"] for c in checks):
        return 1
    for index in range(args.rounds):
        for case in ("still", "first", "middle", "tail"):
            for label in (list(builds) if index % 2 == 0 else list(reversed(builds))):
                name = f"{index+1}-{case}"
                path = out / label / (name + ".json")
                proc = execute(name, *params, "--report", path, "--", case)
                result = json.loads(path.read_text(encoding="utf8"))["result"] if path.exists() else {}
                match = re.search(rf"PASS {case} 96 submissions (\d+) us", proc.stdout)
                dup = 96 if label == "candidate" and case == "still" else 0
                if (proc.returncode or not match or result.get("presented_frames") != 102-dup
                        or result.get("software_duplicates", 0) != dup):
                    raise RuntimeError(f"unexpected result in {label}/{name}")
                us = int(match[1]) / 96
                samples.append(dict(build=label, case=case, round=index+1, us=us))
                medians.setdefault(label, {})[case] = statistics.median(
                    r["us"] for r in samples if r["build"] == label and r["case"] == case)
                save()
                print(label, name, round(us, 1), "us", flush=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
