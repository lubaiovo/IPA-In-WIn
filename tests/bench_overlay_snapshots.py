"""Compare ordered D3D12 texture captures on a single adapter, outside app timing."""
import argparse
import hashlib
import json
import math
import os
import re
import statistics
import subprocess
from pathlib import Path


def measure(probe, env):
    run = subprocess.run([probe, "--benchmark-snapshots"], env=env, capture_output=True,
                         text=True, encoding="utf8", errors="replace", timeout=60)
    lines = run.stdout.splitlines()
    if run.returncode or len(lines) != 5 or not re.fullmatch(r"adapter=.+", lines[0]):
        raise ValueError((run.returncode, run.stdout, run.stderr))
    times = {}
    for count, line, name in zip((1, 4, 16, 1), lines[1:], ("1", "4", "16", "1-after-resize")):
        header, unit, *raw = line.split()
        us = [float(x) for x in raw]
        if (header != f"snapshots={count}" or unit != "us" or len(us) != 30
                or not all(math.isfinite(x) and x > 0 for x in us)):
            raise ValueError(line)
        times[name] = us
    return lines[0][8:], times


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for field in ("baseline", "candidate", "out"):
        parser.add_argument("--" + field, type=Path, required=True)
    parser.add_argument("--warp", action="store_true")
    parser.add_argument("--pairs", type=int, default=6)
    args = parser.parse_args()
    if args.pairs < 1:
        parser.error("provide at least one pair")
    probes = {k: getattr(args, k).resolve() for k in ("baseline", "candidate")}
    env = os.environ.copy()
    for key in ("IPA_D3D12_WARP", "IPA_D3D12_DEBUG", "IPA_TRACE_OVERLAY"):
        env.pop(key, None)
    if args.warp:
        env["IPA_D3D12_WARP"] = "1"
    args.out.mkdir(exist_ok=False, parents=True)
    out = args.out / "result.json"
    report = dict(warp=args.warp, pairs=args.pairs, texture_side=256, warmup=5, samples=30,
                  sha256={k: hashlib.sha256(v.read_bytes()).hexdigest() for k, v in probes.items()},
                  probes={k: str(v) for k, v in probes.items()}, rows=[], summary_us={}, passed=False)
    for pair in range(args.pairs):
        for version in (reversed(probes) if pair % 2 else probes):
            try:
                adapter, times = measure(probes[version], env)
                report["rows"].append(dict(pair=pair, version=version, adapter=adapter, us=times))
                if report.setdefault("adapter", adapter) != adapter:
                    raise ValueError("adapter changed")
                if args.warp != (adapter == "Microsoft Basic Render Driver"):
                    raise ValueError("unexpected adapter type")
            except (ValueError, subprocess.TimeoutExpired, OSError) as exc:
                report["error"] = dict(pair=pair, version=version, detail=str(exc))
                raise
            finally:
                out.write_text(json.dumps(report, indent=2), encoding="utf8")
    for version in probes:
        stats = report["summary_us"][version] = {}
        for name in report["rows"][0]["us"]:
            values = [x for r in report["rows"] if r["version"] == version for x in r["us"][name]]
            stats[name] = dict(n=len(values), median=statistics.median(values),
                               p95=statistics.quantiles(values, n=20, method="inclusive")[18], max=max(values))
    report["passed"] = True
    out.write_text(json.dumps(report, indent=2), encoding="utf8")
    print(report["adapter"], report["summary_us"])


if __name__ == "__main__":
    main()
