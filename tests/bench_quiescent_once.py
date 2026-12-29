"""Alternate a pre-counter build and a candidate using the same signed guest.

Time only the second 1,024,000-call pass. Validate both implementations
separately, without imposing a host-specific timing threshold.
"""
import argparse
import hashlib
import json
import re
import statistics
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))
from build_native_dyld_sample import build_system_sample


def measure(runner, app, cache, device, baseline):
    cmd = [runner, app, "--dyld-cache", cache, "--dyld-start", "--device-state", device,
           "--exec-timeout-ms", "8000"]
    if baseline:
        cmd.extend(["--", "baseline"])
    try:
        proc = subprocess.run(cmd, timeout=18, capture_output=True, text=True, encoding="utf8", errors="replace")
    except subprocess.TimeoutExpired:
        return dict(passed=False, error="host timeout")
    match = re.search(r"once generation=(\d+)\.\.(\d+) marker=([0-9a-f]+)\.\.([0-9a-f]+) "
                      r"initialized=(\d+) calls=(\d+) ticks=(\d+)", proc.stdout)
    row = dict(passed=False, exit=proc.returncode, output=proc.stdout[-512:])
    if proc.returncode != 0 or not match:
        return dict(row, error=proc.stderr[-512:])
    before, after, original, final, initialized, calls, ticks = (
        int(value, 16 if i in (2, 3) else 10) for i, value in enumerate(match.groups()))
    ok = initialized == 257 and calls == 1024000 and original & 3 == 2 and ticks > 0
    if baseline:
        ok = ok and before == after == 0 and final == original
    else:
        ok = (ok and after - before >= 5 and final == 2**64 - 1 and
              "checkin interval=5000 kind=c0e00002 short=ENOMEM write=EPERM" in proc.stdout)
    return dict(row, passed=ok, ms=ticks / 24000)  # 21D61 ARM timebase, 24 MHz


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("baseline", "runner", "cache", "out"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--pairs", type=int, default=16)
    args = parser.parse_args()
    if args.pairs < 1:
        parser.error("--pairs must be positive")
    args.out.mkdir(exist_ok=False, parents=True)
    app = build_system_sample("NativeOnce", "quiescent_once.c", "-fblocks", output_dir=args.out)
    runners = {"baseline": args.baseline, "candidate": args.runner}
    paths = [*runners.values(), app / "NativeOnce"]
    rows = []
    report = dict(cache=str(args.cache.resolve()), pairs=args.pairs, calls_per_run=1024000,
                  sha256={str(p.resolve()): hashlib.sha256(p.read_bytes()).hexdigest() for p in paths},
                  rows=rows, timing_ms={})
    output = args.out / "result.json"
    with tempfile.TemporaryDirectory(dir=args.out) as work:
        for i in range(args.pairs):
            order = list(runners) if i % 2 == 0 else list(reversed(runners))
            for name in order:
                row = measure(runners[name], app, args.cache, Path(work) / name, name == "baseline")
                rows.append(dict(pair=i, version=name, **row))
                output.write_text(json.dumps(report, indent=2), encoding="utf8")
    for name in runners:
        v = [row["ms"] for row in rows if row["version"] == name and row["passed"]]
        if v:
            report["timing_ms"][name] = dict(count=len(v), min=min(v), median=statistics.median(v), max=max(v))
    report["passed"] = all(row["passed"] for row in rows)
    output.write_text(json.dumps(report, indent=2), encoding="utf8")
    print(report["timing_ms"], "passed" if report["passed"] else "failed", output)
    return int(not report["passed"])


if __name__ == "__main__":
    raise SystemExit(main())
